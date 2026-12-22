#include "systems.hpp"

#include "anim.hpp"
#include "assets.hpp"
#include "ecs_ops.hpp"
#include "ui.hpp"
#include "url.hpp"
#include "vk/vkapp.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

entt::entity findActiveCamera(const entt::registry& reg) {
    entt::entity cam = entt::null;
    reg.view<Camera>().each([&](entt::entity e, const Camera& c) {
        if (c.active && cam == entt::null)
            cam = e;
    });
    return cam;
}

static V3 walkPos(const entt::registry& reg) {
    const entt::entity root = findMarker<VrRoot>(reg);
    return root != entt::null ? reg.get<Transform>(root).pos : V3{0, 0, 0};
}

CameraView cameraView(const entt::registry& reg, entt::entity cam, float aspect) {
    const Transform wt = worldTransform(reg, cam);
    const Camera& c = reg.get<Camera>(cam);
    const Mat4 view = poseView(wt.pos, wt.quat);
    const float tanU = std::tan(c.fovDeg * 0.5f * kPi / 180.0f);
    const float tanR = tanU * aspect;
    return {glm::perspective(glm::radians(c.fovDeg), aspect, c.nearP, c.farP) * view,
            view,
            wt.pos,
            -tanR,
            tanR,
            tanU,
            -tanU,
            c.nearP,
            c.farP};
}

void stepXr(entt::registry& reg, const XrFrame& fr) {
    const bool havePose = fr.havePose && fr.nEyes > 0;
    const entt::entity vrCam = findMarker<VrCamera>(reg);
    if (vrCam != entt::null)
        reg.get<Camera>(vrCam).active = havePose;
    bool anySceneActive = false;
    entt::entity firstInactive = entt::null;
    reg.view<Camera>().each([&](entt::entity e, Camera& c) {
        if (e == vrCam)
            return;
        if (havePose)
            c.active = false;
        else {
            if (c.active)
                anySceneActive = true;
            else if (firstInactive == entt::null)
                firstInactive = e;
        }
    });
    if (!havePose && !anySceneActive && firstInactive != entt::null)
        reg.get<Camera>(firstInactive).active = true;
    const entt::entity active = findActiveCamera(reg);
    if (active == entt::null)
        return;
    Camera& c = reg.get<Camera>(active);
    if (havePose) {
        const V3 mid = (fr.eye[0].pos + fr.eye[fr.nEyes - 1].pos) * 0.5f;
        Transform& t = reg.get<Transform>(active);
        t.pos = mid;
        t.quat = fr.eye[0].quat;
        const V3 walk = walkPos(reg);
        c.nViews = fr.nEyes;
        for (int i = 0; i < c.nViews; ++i) {
            c.views[i] = fr.eye[i];
            c.views[i].pos += walk;
        }
    } else {
        const Transform wt = worldTransform(reg, active);
        const V3 head = wt.pos;
        const Quat q = wt.quat;
        const V3 right = q * V3{1, 0, 0};
        c.nViews = 2;
        for (int i = 0; i < 2; ++i)
            c.views[i] = View{head + right * (i == 0 ? -0.032f : 0.032f),
                              q,
                              -std::tan(54.0f * kPi / 180.0f),
                              std::tan(40.0f * kPi / 180.0f),
                              std::tan(44.0f * kPi / 180.0f),
                              -std::tan(55.0f * kPi / 180.0f)};
    }
}

static V3 restPose(int hand) {
    return hand == 0 ? V3{-0.30f, -0.40f, 0.40f} : V3{0.30f, -0.40f, 0.40f};
}

entt::entity spawnVrRoot(entt::registry& reg) {
    entt::entity root = reg.create();
    reg.emplace<Transform>(root, V3{0, 0, 0}, Quat{1, 0, 0, 0});
    reg.emplace<VrRoot>(root);
    setName(reg, root, "vr root");
    entt::entity head = reg.create();
    reg.emplace<Transform>(head, V3{0, 0, 0}, Quat{1, 0, 0, 0});
    reg.emplace<Camera>(head, Camera{90.0f, 0.01f, 300.0f, false});
    reg.emplace<VrCamera>(head);
    reg.emplace<Parent>(head, root);
    setName(reg, head, "vr cam");
    return root;
}

void spawnControllers(Engine& w) {
    for (int h = 0; h < 2; ++h) {
        entt::entity e = w.reg.create();
        w.reg.emplace<Transform>(e, V3{0, 0, 0}, Quat{1, 0, 0, 0});
        if (const entt::entity root = findMarker<VrRoot>(w.reg); root != entt::null)
            w.reg.emplace<Parent>(e, root);
        w.reg.emplace<ControllerInput>(e, ControllerInput{h});
        setName(w.reg, e, h == 0 ? "controller L" : "controller R");
    }
}

void stepControllers(entt::registry& reg, const XrFrame& fr) {
    const entt::entity cam = findActiveCamera(reg);
    Transform headLocal{};
    if (cam != entt::null) {
        if (fr.havePose && fr.nEyes > 0)
            headLocal = reg.get<Transform>(cam);
        else {
            const Transform wt = worldTransform(reg, cam);
            headLocal = Transform{wt.pos - walkPos(reg), wt.quat};
        }
    }
    reg.view<ControllerInput, Transform>().each([&](auto e, ControllerInput& ci, Transform& t) {
        if (ci.hand < 0 || ci.hand >= 2)
            return;
        const XrController& c = fr.controller[ci.hand];
        const bool on = fr.running && c.active;
        ci.active = on;
        ci.triggers[0] = c.triggers[0];
        ci.triggers[1] = c.triggers[1];
        ci.axis[0] = c.axis[0];
        ci.axis[1] = c.axis[1];
        ci.buttons[0] = c.buttons[0];
        ci.buttons[1] = c.buttons[1];
        ci.aimPos = c.aimPos;
        ci.aimQuat = c.aimQuat;
        if (on)
            t = Transform{c.pos, c.quat};
        else if (cam != entt::null)
            t = transformCompose(headLocal, Transform{restPose(ci.hand), Quat{1, 0, 0, 0}});
    });
}

void spawnInputEntities(Engine& w) {
    entt::entity m = w.reg.create();
    w.reg.emplace<MouseInput>(m);
    setName(w.reg, m, "mouse");
    entt::entity k = w.reg.create();
    w.reg.emplace<KeyboardInput>(k);
    setName(w.reg, k, "keyboard");
}

void stepMouse(Engine& w) {
    auto* app = w.app;
    if (!app)
        return;
    auto& reg = w.reg;
    // scroll arrives only via callback (GLFW has no poll); accumulate and consume per frame. No ImGui
    // GLFW backend is installed here, so this callback conflicts with nothing.
    static double s_scrollY = 0.0;
    static bool s_scrollHooked = false;
    if (!s_scrollHooked) {
        glfwSetScrollCallback(app->glfwWindow(),
                              +[](GLFWwindow*, double, double yoffset) { s_scrollY += yoffset; });
        s_scrollHooked = true;
    }
    double cx, cy;
    glfwGetCursorPos(app->glfwWindow(), &cx, &cy);
    // Deltas are measured off the raw stream rather than off last frame's reported x/y: a captured cursor cannot be
    // warped on every platform, and while it is captured x/y reports the centre of the window (the crosshair), which is
    // what screen-space picking wants.
    const bool captured = glfwGetInputMode(app->glfwWindow(), GLFW_CURSOR) == GLFW_CURSOR_DISABLED;
    static double sRawX = cx;
    static double sRawY = cy;
    const double dx = cx - sRawX;
    const double dy = cy - sRawY;
    sRawX = cx;
    sRawY = cy;
    // a widget press consumes the click: while any UI context has an active item, scene scripts see no
    // button edges (checked across all contexts - GetCurrentContext only reflects the last-drawn canvas)
    const bool wantCap = uiMouseItemActive();
    const int btns[4] = {GLFW_MOUSE_BUTTON_LEFT, GLFW_MOUSE_BUTTON_RIGHT, GLFW_MOUSE_BUTTON_MIDDLE,
                         GLFW_MOUSE_BUTTON_4};
    reg.view<MouseInput>().each([&](auto, MouseInput& mi) {
        mi.dx = (float)dx;
        mi.dy = (float)dy;
        if (captured) {
            const auto windowExtent = app->windowExtent();
            mi.x = 0.5f * windowExtent.width;
            mi.y = 0.5f * windowExtent.height;
        } else {
            mi.x = (float)cx;
            mi.y = (float)cy;
        }
        mi.wheel = (float)s_scrollY;
        s_scrollY = 0.0;
        for (int i = 0; i < 4; ++i)
            mi.buttons[i] = glfwGetMouseButton(app->glfwWindow(), btns[i]) == GLFW_PRESS && !wantCap;
    });
}

void stepKeyboard(Engine& w) {
    auto* app = w.app;
    if (!app)
        return;
    const bool wantCap = ImGui::GetCurrentContext() != nullptr && ImGui::GetIO().WantCaptureKeyboard;
    if (wantCap)
        return;
    auto& reg = w.reg;
    reg.view<KeyboardInput>().each([&](auto, KeyboardInput& ki) {
        for (int k = 0; k < KeyboardInput::kMaxKeys; ++k)
            ki.keys[k] = glfwGetKey(app->glfwWindow(), k) == GLFW_PRESS;
    });
}

void resolveWorldTransforms(entt::registry& reg) {
    struct Node {
        entt::entity e;
        Transform local;
        entt::entity parent;
    };
    std::vector<Node> nodes;
    for (auto [e, t] : reg.view<Transform>().each()) {
        // Soft-body entities are included too: their vertices are simulated in world space (the renderer draws
        // them with an identity model), but the node's transform is a live pin anchor — pinned vertices track
        // restPose x WorldTransform on the GPU, so moving the cloth (or any ancestor) drags the pins with it.
        entt::entity parent = entt::null;
        if (const auto* p = reg.try_get<Parent>(e))
            parent = p->e;
        nodes.push_back({e, t, parent});
    }
    const int n = (int)nodes.size();
    if (n == 0)
        return;
    std::unordered_map<entt::entity, int> idx;
    idx.reserve(n);
    for (int i = 0; i < n; ++i)
        idx[nodes[i].e] = i;
    std::vector<Transform> world(n);
    std::vector<char> done(n, 0);
    for (int i = 0; i < n; ++i)
        if (nodes[i].parent == entt::null) {
            world[i] = nodes[i].local;
            done[i] = 1;
        }
    for (int pass = 0; pass < n; ++pass) {
        bool any = false;
        for (int i = 0; i < n; ++i) {
            if (done[i])
                continue;
            auto it = idx.find(nodes[i].parent);
            if (it != idx.end() && done[it->second]) {
                world[i] = transformCompose(world[it->second], nodes[i].local);
                done[i] = 1;
                any = true;
            }
        }
        if (!any)
            break;
    }
    bool all = true;
    for (int i = 0; i < n; ++i) {
        if (!done[i])
            all = false;
        else
            reg.emplace_or_replace<WorldTransform>(nodes[i].e, world[i]);
    }
    if (!all) {
        static bool s_cycleLogged = false;
        if (!s_cycleLogged) {
            std::fprintf(stderr, "3dsim: parent cycle detected; entities in the cycle have no WorldTransform\n");
            s_cycleLogged = true;
        }
    }
}

bool uiPanelUv(const entt::registry& reg, entt::entity canvas, const V3& hitPos, V2& uv) {
    if (canvas == entt::null)
        return false;
    const Transform& t = reg.get<Transform>(canvas);
    const V2 ws = reg.get<UICanvas>(canvas).worldSize;
    const V3 xh = t.quat * V3{1, 0, 0};
    const V3 yh = t.quat * V3{0, 1, 0};
    const float u = 0.5f + glm::dot(hitPos - t.pos, xh) / ws.x;
    const float v = 0.5f + glm::dot(hitPos - t.pos, yh) / ws.y;
    if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f)
        return false;
    uv = {u, v};
    return true;
}

namespace {
// One playing player with a valid clip this tick (wrapped time + weight captured up front).
struct AnimActive {
    AnimationClip* c;
    float t;        // wrapped playback time after this tick's advance
    float strength; // contribution weight
};

// Pull the current value at base toward smp by s (0 = keep, 1 = take). Quats slerp the short way;
// everything else lerps per component. In-place safe: each output component reads its own input first.
void applyAnimBlend(void* base, FieldKind kind, int width, const float* smp, float s) {
    if (s >= 1.0f) {
        std::memcpy(base, smp, (size_t)width * 4);
        return;
    }
    float* cur = (float*)base;
    if (kind == FieldKind::Quat) {
        animQuatSlerp(cur, smp, s, cur);
        return;
    }
    for (int k = 0; k < width; ++k)
        cur[k] += s * (smp[k] - cur[k]);
}
} // namespace

// advance all players and sample their clips into the target fields (before world flattening, so
// animated joints feed this frame's resolveWorldTransforms).
//
// Blending: when several playing players drive the same target field, their samples are combined by
// relative strength and the result is pulled toward the current value by the total weight (clamped to
// 1) - a crossfade that degrades to a plain fade for a lone player. A single full-strength player takes
// the legacy direct-write path (bit-identical output, no extra work). See ANIMATION_BLEND_PLAN.md.
void stepAnimations(entt::registry& reg, float dt) {
    std::vector<AnimActive> actives;
    for (auto [e, p] : reg.view<AnimationPlayer>().each()) {
        if (!p.playing)
            continue;
        AnimationClip* c = reg.try_get<AnimationClip>(p.clip);
        if (!c)
            continue;
        if (c->duration <= 0.0f)
            c->duration = animDuration(c->trackStart, c->times);
        if (c->duration <= 0.0f || c->targets.empty())
            continue;
        p.time += dt * p.speed;
        actives.push_back({c, animWrap(p.time, c->duration, p.loop), p.strength});
    }
    if (actives.empty())
        return;

    // Fast path: one full-strength player -> direct writes, exactly the legacy behavior.
    if (actives.size() == 1 && actives[0].strength >= 1.0f) {
        animStepClip(reg, *actives[0].c, actives[0].t);
        return;
    }

    // Blend path, pass 1: sample every active player's tracks into contributions keyed by target pointer.
    struct Contrib {
        void* base;
        FieldKind kind;
        int width;
        float weight;
        float smp[4];
    };
    std::vector<Contrib> contribs;
    for (const auto& a : actives) {
        std::vector<AnimTrack> trks;
        animResolveTracks(reg, *a.c, trks);
        for (const auto& k : trks) {
            if (!k.ok)
                continue;
            Contrib cb{};
            cb.base = k.u.base;
            cb.kind = k.u.field->kind;
            cb.width = k.wf;
            cb.weight = a.strength;
            animSampleTrack(*a.c, k, a.t, cb.smp);
            contribs.push_back(std::move(cb));
        }
    }

    // Pass 2: resolve each target once - weighted mix of the samples, pulled toward current by sumW.
    struct Target {
        void* base;
        FieldKind kind;
        int width;
        float sumW = 0.0f;
        std::vector<size_t> idx; // indices into contribs
    };
    std::vector<Target> targets;
    for (size_t i = 0; i < contribs.size(); ++i) { // n is small (tracks of the active players); linear scan
        Target* tg = nullptr;
        for (auto& t : targets)
            if (t.base == contribs[i].base) {
                tg = &t;
                break;
            }
        if (!tg) {
            targets.push_back({contribs[i].base, contribs[i].kind, contribs[i].width, 0.0f, {}});
            tg = &targets.back();
        }
        tg->idx.push_back(i);
        tg->sumW += contribs[i].weight;
    }
    for (auto& tg : targets) {
        if (tg.sumW <= 0.0f)
            continue; // no effective contribution: hold the current value
        const float pull = std::min(tg.sumW, 1.0f);
        if (tg.idx.size() == 1) {
            applyAnimBlend(tg.base, tg.kind, tg.width, contribs[tg.idx[0]].smp, pull);
            continue;
        }
        float mix[4] = {};
        if (tg.kind == FieldKind::Quat) {
            // weighted slerp chain: fold lighter samples into the heavier result
            std::sort(tg.idx.begin(), tg.idx.end(),
                      [&](size_t a, size_t b) { return contribs[a].weight > contribs[b].weight; });
            std::memcpy(mix, contribs[tg.idx[0]].smp, 16);
            float accW = contribs[tg.idx[0]].weight;
            for (size_t j = 1; j < tg.idx.size(); ++j) {
                const Contrib& cb = contribs[tg.idx[j]];
                if (cb.weight <= 0.0f || accW <= 0.0f)
                    continue;
                animQuatSlerp(mix, cb.smp, cb.weight / (accW + cb.weight), mix);
                accW += cb.weight;
            }
        } else {
            for (int k = 0; k < tg.width; ++k) {
                float s = 0.0f;
                for (size_t j : tg.idx)
                    s += contribs[j].smp[k] * contribs[j].weight;
                mix[k] = s / tg.sumW;
            }
        }
        applyAnimBlend(tg.base, tg.kind, tg.width, mix, pull);
    }
}

namespace {
// Fixed-timestep bone interpolation state (see FRAME_PACING.md). Joints are owned by skeletons; the
// skelJoints copy exists because the Skeleton component is already gone when its destroy observer fires.
struct BonePair {
    V3 prevPos{}, currPos{};
    Quat prevQuat{1.0f, 0.0f, 0.0f, 0.0f}, currQuat{1.0f, 0.0f, 0.0f, 0.0f};
};
struct BoneState {
    std::unordered_map<entt::entity, BonePair> pairs; // joint -> last two tick poses
    std::unordered_map<entt::entity, std::vector<entt::entity>> skelJoints; // skeleton -> joints (cleanup)
};
BoneState& boneState() {
    static BoneState s;
    return s;
}
void onSkeletonDestroyed(entt::registry&, entt::entity sk) {
    auto& bs = boneState();
    if (auto jt = bs.skelJoints.find(sk); jt != bs.skelJoints.end()) {
        for (entt::entity j : jt->second)
            bs.pairs.erase(j);
        bs.skelJoints.erase(jt);
    }
}
} // namespace

void snapshotBones(const entt::registry& reg) {
    auto& bs = boneState();
    for (auto [sk, s] : reg.view<Skeleton>().each()) {
        bs.skelJoints[sk] = s.joints;
        for (entt::entity j : s.joints) {
            const Transform* t = reg.try_get<Transform>(j);
            if (!t)
                continue;
            auto it = bs.pairs.find(j);
            if (it == bs.pairs.end()) {
                BonePair p;
                p.prevPos = p.currPos = t->pos; // first tick: no interpolation (no pop)
                p.prevQuat = p.currQuat = t->quat;
                bs.pairs.emplace(j, std::move(p));
            } else {
                it->second.prevPos = it->second.currPos;
                it->second.prevQuat = it->second.currQuat;
                it->second.currPos = t->pos;
                it->second.currQuat = t->quat;
            }
        }
    }
}

void interpolateBones(entt::registry& reg, float alpha) {
    if (alpha <= 0.0f)
        return; // transforms already hold the exact latest-tick poses
    auto& bs = boneState();
    for (auto it = bs.pairs.begin(); it != bs.pairs.end();) {
        Transform* t = reg.try_get<Transform>(it->first);
        if (!t) {
            it = bs.pairs.erase(it); // joint gone without a skeleton destroy event
            continue;
        }
        const BonePair& p = it->second;
        t->pos = glm::mix(p.prevPos, p.currPos, alpha);
        Quat a = p.prevQuat, b = p.currQuat;
        if (a.x * b.x + a.y * b.y + a.z * b.z < 0.0f)
            b = -b; // slerp the short way around
        t->quat = glm::slerp(a, b, alpha);
        ++it;
    }
}

void watchSystems(entt::registry& reg) {
    // EnTT 4 signals take compile-time candidates only (no lambdas).
    reg.on_destroy<Skeleton>().connect<&onSkeletonDestroyed>();
}

void stepBinds(entt::registry& reg) {
    for (auto [e, b] : reg.view<Bind>().each()) {
        if (b.target.empty())
            continue;
        std::string err;
        UrlRef s, d;
        if (!resolveUrl(reg, b.url, s, err))
            continue;
        if (!resolveEntityField(reg, e, b.target, "", d, err))
            continue;
        const int n = fieldBytes(d.field->kind);
        if (n > 0)
            std::memcpy(d.base, s.base, (size_t)n);
    }
}
