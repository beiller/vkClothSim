#include "scene.hpp"

#include "assets.hpp"
#include "components.hpp"
#include "gltf.hpp"
#include "json.hpp"
#include "systems.hpp"
#include "ui.hpp"
#include "url.hpp"
#include "vk/vkapp.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <stdexcept>
#include <unordered_set>
#include <vector>

namespace {

using nlohmann::json;

[[noreturn]] void fail(const std::string& path, const std::string& msg) {
    throw SceneError("scene " + path + ": " + msg);
}

std::string resolveFile(const std::string& p) {
    return std::filesystem::exists(p) ? p : exeDir() + "/../" + p;
}

entt::entity jsonEntityId(const json& value, const std::string& p, const std::string& what) {
    if (!value.is_number_integer())
        fail(p, what + ": entity ids must be integers");
    const int64_t id = value.get<int64_t>();
    if (id < 0 || static_cast<uint64_t>(id) > std::numeric_limits<uint32_t>::max())
        fail(p, what + ": entity id is outside the unsigned 32-bit range");
    return static_cast<entt::entity>(static_cast<uint32_t>(id));
}

void addComponents(entt::registry& reg, entt::entity e, const json& cj, const std::string& p, const std::string& what) {
    for (const auto& [tn, fj] : cj.items()) {
        const CompReg* comp = compFor(tn);
        const TypeDesc* type = comp ? comp->desc : nullptr;
        CompFields fields;
        for (const auto& [fn, fv] : fj.items()) {
            const FieldDesc* desc = type ? findField(type, fn) : nullptr;
            CompField f;
            f.name = fn;
            f.n = static_cast<int>(fv.is_array() ? fv.size() : 1);
            if (fv.is_number() || fv.is_boolean()) {
                f.v[0] = fv.is_boolean() ? (fv.get<bool>() ? 1.0f : 0.0f) : fv.get<float>();
                f.n = 1;
                if (fv.is_number_integer() && desc && desc->kind == FieldKind::Ref) {
                    f.hasEnt = true;
                    f.ent = jsonEntityId(fv, p, what + " field '" + fn + "'");
                }
            } else if (fv.is_array()) {
                if (fv.empty()) {
                    f.isEmptyArr = true;
                    fields.push_back(std::move(f));
                    continue;
                }
                bool anyStr = false, anyNum = false;
                for (const auto& el : fv) {
                    if (el.is_string()) {
                        anyStr = true;
                        f.strArr.push_back(el.get<std::string>());
                    } else if (el.is_number()) {
                        anyNum = true;
                        if (desc && desc->kind == FieldKind::EntArr)
                            f.entArr.push_back(jsonEntityId(el, p, what + " field '" + fn + "'"));
                        else
                            f.arr.push_back(el.get<float>());
                    } else {
                        fail(p, what + " field '" + fn + "': values must be numbers or entity-name strings");
                    }
                }
                if (anyStr && anyNum)
                    fail(p, what + " field '" + fn + "': cannot mix numbers and entity-name strings");
                if (anyStr)
                    f.isStrArr = true;
                else if (desc && desc->kind == FieldKind::EntArr)
                    f.isEntArr = true;
                else
                    f.isArr = true;
            } else if (fv.is_string()) {
                f.isStr = true;
                f.str = fv.get<std::string>();
                f.n = 0;
            } else {
                fail(p, what + " field '" + fn + "': expected a number, boolean, string, or array");
            }
            fields.push_back(std::move(f));
        }
        std::string err;
        if (!compEmplace(reg, e, tn, fields, err))
            fail(p, what + " component '" + tn + "': " + err);
    }
}

entt::entity buildObject(Engine& w, const json& o, const std::string& p, bool allowMesh) {
    const auto name = o.at("name").get<std::string>();
    const std::string what = "object '" + name + "'";
    const entt::entity e = w.reg.create();
    setName(w.reg, e, name);

    if (o.contains("components"))
        addComponents(w.reg, e, o["components"], p, what + ":");

    if (o.contains("gltf")) {
        if (!allowMesh)
            fail(p, what + ": the camera object cannot have a gltf");
        const auto gpath = o["gltf"].get<std::string>();
        std::string gerr;
        if (loadGltf(w.reg, e, gpath, "", gerr) == entt::null)
            fail(p, what + ": gltf '" + gpath + "': " + gerr);
    }

    if (o.contains("script")) {
        auto& ls = w.reg.emplace<LuaScript>(e);
        ls.file = o["script"].get<std::string>();
    } else if (!o.contains("gltf") && !w.reg.try_get<Transform>(e)) {
        w.reg.emplace<Transform>(e);
    }
    return e;
}

} // namespace

void spawnSettingsEntity(entt::registry& reg) {
    entt::entity e = reg.create();
    setName(reg, e, "settings");
    reg.emplace<SettingsRoot>(e);
    reg.emplace<RenderSettings>(e);
    reg.emplace<PhysicsSettings>(e);
}

void initEngine(Engine& w) {
    w.physics.init();
    if (w.hasDevice)
        w.graphics.init(*w.app, w.hasWindow);
    w.script.init(w);
    std::string err;
    if (!w.script.loadMeshStdlib(err)) {
        std::fprintf(stderr, "3dsim: geometry stdlib: %s\n", err.c_str());
        std::exit(1);
    }
    w.script.loadTestStdlib();
    w.script.watch(w.reg);
    if (w.hasDevice)
        w.graphics.watch(w.reg);
    w.physics.watch(w.reg);
    watchSystems(w.reg);
}

void resetScene(Engine& w) {
    if (w.hasDevice)
        w.graphics.flushFrees();
    w.reg.clear();
    urlInvalidateAll(); // every cached URL target is gone with the registry
    spawnSettingsEntity(w.reg);
    w.physics.reset();
    if (w.hasDevice)
        w.graphics.reset();
    w.script.shutdown();
    w.script.init(w);
    std::string err;
    if (!w.script.loadMeshStdlib(err))
        std::fprintf(stderr, "3dsim: geometry stdlib: %s\n", err.c_str());
    w.script.loadTestStdlib();
    w.uiSeq = 0;
    w.showDemo = false;
    writePerfText(w);
    spawnInputEntities(w);
    if (w.xr && w.xrSession) {
        spawnVrRoot(w.reg);
        spawnControllers(w);
    }
}

bool createScene(Engine& w, const std::string& path, std::string& err) {
    const std::string p = resolveFile(path);
    std::ifstream in(p);
    if (!in) {
        err = "cannot open file";
        return false;
    }
    json j;
    try {
        in >> j;
    } catch (const std::exception& e) {
        err = e.what();
        return false;
    }

    try {
        const json& objects = j.value("objects", json::array());

        const json* camObj = nullptr;
        for (const auto& o : objects)
            if (o.contains("components") && o["components"].contains("Camera")) {
                if (camObj)
                    fail(p, "scene must declare at most one camera object (an object with a 'Camera' component)");
                camObj = &o;
            }

        entt::entity cam = entt::null;
        if (camObj) {
            cam = buildObject(w, *camObj, p, false);
            if (w.hasWindow) {
                const VkExtent2D ext = w.app->extent();
                w.graphics.setViewProj(cameraView(w.reg, cam, (float)ext.width / (float)ext.height));
            }
        }

        for (const auto& o : objects)
            if (&o != camObj)
                buildObject(w, o, p, true);

        w.script.activateScripts();

        if (j.contains("set")) {
            for (const auto& [k, v] : j["set"].items()) {
                float vals[4];
                int n = v.is_array() ? (int)v.size() : 1;
                if (n > 4)
                    fail(p, "set '" + k + "': too many values");
                if (v.is_array())
                    for (int i = 0; i < n; ++i)
                        vals[i] = v[(size_t)i].get<float>();
                else
                    vals[0] = v.get<float>();
                std::string err;
                if (!sceneSet(w.reg, k, vals, n, err))
                    fail(p, "set '" + k + "': " + err);
            }
        }

        if (w.hasDevice)
            w.graphics.build(w.reg);
        if (w.hasWindow)
            w.script.buildUi(j);
        return true;
    } catch (const SceneError& e) {
        err = e.what();
        return false;
    }
}

void publishTextures(Engine& w) {
    std::unordered_set<uint32_t> visibleTextureIds;
    for (auto [e, rend] : w.reg.view<Renderable>().each()) {
        if (!rend.visible)
            continue;
        const auto* ref = w.reg.try_get<MaterialRef>(e);
        const auto* mat = ref ? w.reg.try_get<Material>(ref->mat) : nullptr;
        if (!mat)
            continue;
        for (entt::entity t : {mat->tex, mat->texMR, mat->texNormal, mat->texEmissive, mat->texTransmission})
            if (t != entt::null && w.reg.try_get<Texture>(t))
                visibleTextureIds.insert(entt::to_integral(t));
    }
    std::vector<std::pair<entt::entity, entt::entity>> ups;
    const auto isEnvTex = [&w](entt::entity e) {
        for (auto [ee, env] : w.reg.view<Environment>().each())
            if (env.tex == e)
                return true;
        return false;
    };
    for (auto [e, t] : w.reg.view<Texture>().each()) {
        (void)t;
        if (isEnvTex(e) || !visibleTextureIds.contains(entt::to_integral(e)))
            continue;
        const entt::entity g = w.graphics.uploadTexture(w.reg, e);
        if (g != entt::null)
            ups.emplace_back(e, g);
    }
    for (auto [e, m] : w.reg.view<Material>().each()) {
        (void)e;
        for (entt::entity* f : {&m.tex, &m.texMR, &m.texNormal, &m.texEmissive, &m.texTransmission})
            for (auto& [t, g] : ups)
                if (*f == t)
                    *f = g;
    }
}

void publishEnvironments(Engine& w) {
    for (auto [e, env] : w.reg.view<Environment>().each()) {
        if (const Sky* s = w.reg.try_get<Sky>(e); s && s->mode == 2)
            continue; // a procedural sky has no authored source to publish; the renderer bakes it when it changes
        entt::entity eq = entt::null;
        if (env.tex != entt::null) {
            if (w.reg.try_get<GPUTexture>(env.tex))
                eq = env.tex;
            else {
                const entt::entity g = w.graphics.uploadTexture(w.reg, env.tex);
                if (g != entt::null) {
                    w.reg.get<Environment>(e).tex = g;
                    eq = g;
                }
            }
        }
        w.graphics.buildEnvironment(*w.app, e, eq);
    }
}

bool loadScene(Engine& w, const std::string& path) {
    resetScene(w);
    std::string err;
    if (!createScene(w, path, err)) {
        w.loadError = err;
        return false;
    }
    if (w.hasWindow) {
        publishTextures(w);
        publishEnvironments(w);
    }
    w.loadError = "";
    w.scenePath = path;
    std::printf("3dsim: scene %s\n", path.c_str());
    return true;
}
