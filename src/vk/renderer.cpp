#include "vk/renderer.hpp"

#include "assets.hpp"
#include "ecs.hpp"
#include "mesh_frag_spv.hpp"
#include "mesh_vert_spv.hpp"
#include "tonemap_frag_spv.hpp"
#include "tonemap_vert_spv.hpp"
#include "ui.hpp"
#include "util.hpp"
#include "vk/renderer_shared.hpp"
#include "vk/ubos.hpp"
#include "vk/vkapp.hpp"
#include "vk/vkutil.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

namespace {

std::vector<VkDescriptorSetLayoutBinding> tonemapBinds() {
    return {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT}, // volumetric fog
    };
}

} // namespace

void Renderer::init(VkApp& app, int nInstances, const Mat4& viewProj) {
    m_dev = app.device();
    m_pdev = app.pdev();
    m_rp = app.renderPass();
    m_app = &app;

    m_camView.viewProj = viewProj;
    // Per-frame UBOs are ring-buffered over the async slots (FRAME_PACING.md phase 6).
    for (int s = 0; s < kRing; ++s) {
        vkMakeBuffer(m_dev, m_pdev, m_vpUbuf[s], m_vpMem[s], sizeof(ViewUbo), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                     nullptr);
        vkMakeBuffer(m_dev, m_pdev, m_lightsUbuf[s], m_lightsMem[s], sizeof(LightsUbo),
                     VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, nullptr);
    }
    VkDescriptorPool pool;
    // 2 sets (set + setTrans) per instance per ring slot.
    vkMakeDslPool(m_dev, meshBinds(), (uint32_t)nInstances * 2 * kRing, m_dsl, pool);
    m_meshPools.push_back(pool);
    m_poolCap = nInstances * 2 * kRing; // tracked in sets
    m_poolUsed = 0;
    m_pl = vkMakePipelineLayoutPC(m_dev, m_dsl, VK_SHADER_STAGE_FRAGMENT_BIT, 4);
    m_pipe = makeGraphicsPipeline(m_dev, app.sceneRenderPass(), mesh_vert_spv, mesh_vert_spv_len / 4, mesh_frag_spv,
                                  mesh_frag_spv_len / 4, m_pl, true, false, false, 4);
    m_pipeBlend = makeGraphicsPipeline(m_dev, app.sceneNoClearRenderPass(), mesh_vert_spv, mesh_vert_spv_len / 4,
                                       mesh_frag_spv, mesh_frag_spv_len / 4, m_pl, true, false, true, 4);
    m_pipeBlendCull = makeGraphicsPipeline(m_dev, app.sceneNoClearRenderPass(), mesh_vert_spv, mesh_vert_spv_len / 4,
                                           mesh_frag_spv, mesh_frag_spv_len / 4, m_pl, true, true, true, 4);
    initSss(app);
    initSky(app); // needs m_vpUbuf (bound by the sky's vertex stage), so after the per-slot UBOs above

    const uint8_t white[4] = {255, 255, 255, 255};
    vkMakeImage2D(m_dev, m_pdev, 1, 1, white, m_white.img, m_white.mem, m_white.view);
    const uint8_t neutralNrm[4] = {128, 128, 255, 255};
    vkMakeImage2D(m_dev, m_pdev, 1, 1, neutralNrm, m_neutralNrm.img, m_neutralNrm.mem, m_neutralNrm.view);
    vkMakeSamplerEx(m_dev, m_pdev, VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_REPEAT, true,
                    VK_LOD_CLAMP_NONE, 16.0f, m_texSampler);

    for (int s = 0; s < kRing; ++s)
        vkMakeBuffer(m_dev, m_pdev, m_tmUbuf[s], m_tmMem[s], 32, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, nullptr);
    const auto tmBinds = tonemapBinds();
    // One set per ring slot (plus a second for the XR eye when ready).
    vkMakeDslPool(m_dev, tmBinds, 2 * kRing, m_tmDsl, m_tmPool);
    m_tmPl = vkMakePipelineLayout(m_dev, m_tmDsl);
    m_tmPipe = makeGraphicsPipeline(m_dev, app.renderPass(), tonemap_vert_spv, tonemap_vert_spv_len / 4,
                                    tonemap_frag_spv, tonemap_frag_spv_len / 4, m_tmPl, false);
    VkAttachmentDescription nca{};
    nca.format = app.swapchainFormat();
    nca.samples = VK_SAMPLE_COUNT_1_BIT;
    nca.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    nca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    nca.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    nca.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    nca.initialLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    nca.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    m_noClearRp = makeSimpleRenderPass(m_dev, nca);
    rebuildTonemapSet(app);
    initShadow(app);
    initSunShadow();
    initFog(app); // after the shadow passes: its sets bind their sample views
}

namespace {
// The IBL cube is half float, which tops out at 65504: a texel above that arrives as +inf, and one inf texel
// turns every prefilter mip whose sampling cone reaches it to inf too - the glittering fireflies on rocks and
// skin. So clamp only what does not fit, and nothing else. An earlier version capped at a percentile of the
// luminance (p99.99 x 4); measured on Golden Gate Hills that pivot is 19.6 - ordinary sky, because its sun is
// 16 texels out of two million - so it clamped a 97371 sun down to 78 and quietly deleted the highlight from
// every reflection in the scene. Returns 0 when nothing needs clamping, which is what tells env_cube.comp to
// skip the min() entirely.
} // namespace

entt::entity Renderer::resolveTex(entt::registry& reg, entt::entity e) {
    if (e == entt::null)
        return entt::null;
    if (reg.try_get<GPUTexture>(e))
        return e;
    if (!reg.try_get<Texture>(e))
        return entt::null;
    if (const auto it = m_texResolve.find(e);
        it != m_texResolve.end() && reg.valid(it->second) && reg.try_get<GPUTexture>(it->second))
        return it->second;
    for (auto [c, p] : reg.view<Parent>().each())
        if (p.e == e && reg.try_get<GPUTexture>(c))
            return m_texResolve[e] = c;
    const entt::entity g = uploadTexture(reg, e);
    if (g != entt::null)
        m_texResolve[e] = g;
    return g;
}

// Instance matrices for one draw item. An entity without an Instances component is a single instance holding its own
// world transform, so the vertex shader always reads instB.m[gl_InstanceIndex] and has no non-instanced path at all.
void Renderer::watch(entt::registry& reg) {
    reg.on_destroy<Renderable>().connect<&Renderer::onRenderableDestroyed>(this);
    reg.on_construct<Instances>().connect<&Renderer::invalidateInstances>(this);
    reg.on_destroy<Instances>().connect<&Renderer::invalidateInstances>(this);
    reg.on_destroy<Texture>().connect<&Renderer::onTextureDestroyed>(this);
    reg.on_destroy<GPUTexture>().connect<&Renderer::onGpuTextureDestroyed>(this);
    reg.on_destroy<Geometry>().connect<&Renderer::onGeometryDestroyed>(this);
    reg.on_destroy<UICanvas>().connect<&Renderer::onUiCanvasDestroyed>(this);
}

void Renderer::flushFrees() {
    if (!m_freeInst.empty() && m_app)
        m_app->waitAll(); // freed buffers are referenced by in-flight frames' sets until their fences signal
    for (const int inst : m_freeInst) {
        InstancedMesh& im = m_insts[(size_t)inst];
        for (int s = 0; s < kRing; ++s) {
            vkFreeBuffer(m_dev, im.modelUbuf[s], im.modelMem[s]);
            im.modelUbuf[s] = VK_NULL_HANDLE;
            im.modelMem[s] = VK_NULL_HANDLE;
            vkFreeBuffer(m_dev, im.instBuf[s], im.instMem[s]);
            im.instBuf[s] = VK_NULL_HANDLE;
            im.instMem[s] = VK_NULL_HANDLE;
        }
    }
    m_freeInst.clear();
    for (const int id : m_freeTex) {
        GpuTexture& t = m_texs[(size_t)id];
        vkFreeImage2D(m_dev, t.img, t.mem, t.view);
        t.img = VK_NULL_HANDLE;
        t.mem = VK_NULL_HANDLE;
        t.view = VK_NULL_HANDLE;
    }
    m_freeTex.clear();
    for (const entt::entity e : m_freeUiTargs)
        freeUiTarget(e);
    m_freeUiTargs.clear();
}

void Renderer::reset() {
    if (m_dev == VK_NULL_HANDLE)
        return;
    flushFrees();
    for (auto& inst : m_insts)
        for (int s = 0; s < kRing; ++s) {
            vkFreeBuffer(m_dev, inst.modelUbuf[s], inst.modelMem[s]);
            vkFreeBuffer(m_dev, inst.instBuf[s], inst.instMem[s]);
        }
    m_insts.clear();
    m_freeInst.clear();
    m_entInst.clear();
    for (auto& t : m_texs)
        vkFreeImage2D(m_dev, t.img, t.mem, t.view);
    m_texs.clear();
    m_freeTex.clear();
    m_entTex.clear();
    m_texResolve.clear();
    for (auto& g : m_geoms) {
        vkFreeBuffer(m_dev, g.pos, g.posMem);
        vkFreeBuffer(m_dev, g.nrm, g.nrmMem);
        vkFreeBuffer(m_dev, g.uv, g.uvMem);
        vkFreeBuffer(m_dev, g.ibuf, g.ibmem);
    }
    m_geoms.clear();
    m_entGeom.clear();
    m_geomWarned.clear();
    m_texWarned.clear();
    m_poolCap = 0;
    m_poolUsed = 0;
    releaseUi();
    m_uiTargs.clear();
    m_freeUiTargs.clear();
    releaseEnv();
}

void Renderer::setViewProj(const CameraView& cv) {
    m_camView = cv;
}

void Renderer::updateFrustum(const CameraView& cv) {
    const Mat4 invView = glm::inverse(cv.view);
    const V3 right = glm::normalize(V3(invView[0]));
    const V3 up = glm::normalize(V3(invView[1]));
    const V3 forward = -glm::normalize(V3(invView[2]));
    auto plane = [&](int i, const V3& normal, const V3& point) {
        m_frustumNormal[i] = normal;
        m_frustumDistance[i] = -glm::dot(normal, point);
    };
    plane(0, forward, cv.pos + forward * cv.zNear);
    plane(1, -forward, cv.pos + forward * cv.zFar);
    plane(2, -right + cv.tanR * forward, cv.pos);
    plane(3, right - cv.tanL * forward, cv.pos);
    plane(4, -up + cv.tanU * forward, cv.pos);
    plane(5, up - cv.tanD * forward, cv.pos);
}

InstanceCullResult Renderer::cullSphereFrustum(const V3& center, float radius) const {
    bool partial = false;
    for (int i = 0; i < 6; ++i) {
        const float distance = glm::dot(m_frustumNormal[i], center) + m_frustumDistance[i];
        const float scaledRadius = radius * glm::length(m_frustumNormal[i]);
        if (distance + scaledRadius < 0.0f)
            return InstanceCullResult::Outside;
        partial = partial || distance - scaledRadius < 0.0f;
    }
    return partial ? InstanceCullResult::Partial : InstanceCullResult::Inside;
}

void Renderer::writeViewUbo(const CameraView& cv, float envIntensity, VkExtent2D ext, float sssCurvScale) {
    ViewUbo u{};
    std::memcpy(u.viewProj, &cv.viewProj, 64);
    std::memcpy(u.view, &cv.view, 64);
    const Mat4 invV = glm::inverse(cv.view); // shaders that reconstruct world positions from view space need
    std::memcpy(u.invView, &invV, 64);       // the inverse; cv.view maps world -> view
    u.camPos[0] = cv.pos.x;
    u.camPos[1] = cv.pos.y;
    u.camPos[2] = cv.pos.z;
    u.envIntensity = envIntensity;
    u.shadowTexels = (float)m_shadowSize;
    u.sssCurvScale = sssCurvScale;
    u.frustum[0] = cv.tanL;
    u.frustum[1] = cv.tanR;
    u.frustum[2] = cv.tanU;
    u.frustum[3] = cv.tanD;
    u.zNear = cv.zNear;
    u.zFar = cv.zFar;
    u.screenSize[0] = (float)ext.width;
    u.screenSize[1] = (float)ext.height;
    vkWriteBuffer(m_dev, m_vpMem[m_slot], &u, sizeof(ViewUbo));
}

void Renderer::prepBuffers(entt::registry& reg) {
    writeLights(reg);
    m_hasSss = false;
    m_hasGlass = false;
    m_hasTrans = false;
    for (auto [e, rend] : reg.view<Renderable>().each()) {
        const int inst = instFor(e, rend.geom, reg);
        if (inst < 0)
            continue;
        InstancedMesh& im = m_insts[(size_t)inst];
        V3 base{1.0f, 1.0f, 1.0f}, emissive{0.0f, 0.0f, 0.0f};
        float metallic = 0.0f, roughness = 0.5f, baseAlpha = 1.0f, alphaCutoff = 0.5f;
        V3 ssssWeight{0.0f, 0.0f, 0.0f};
        float refraction = 0.0f, ior = 1.5f, normalScale = 1.0f, ssssScale = 0.15f, ssssSplit = 0.333f;
        V2 uvOffset{0.0f, 0.0f}, uvScale{1.0f, 1.0f};
        float uvRotation = 0.0f;
        int alphaMode = 0;
        if (const auto* ref = reg.try_get<MaterialRef>(e))
            if (const auto* mat = reg.try_get<Material>(ref->mat)) {
                base = mat->baseColor;
                emissive = mat->emissive;
                metallic = mat->metallic;
                roughness = mat->roughness;
                baseAlpha = mat->alpha;
                alphaCutoff = mat->alphaCutoff;
                alphaMode = mat->alphaMode;
                ssssWeight = mat->ssssWeight;
                refraction = mat->refraction;
                ior = mat->ior;
                normalScale = mat->normalScale;
                ssssScale = mat->ssssScale;
                ssssSplit = mat->ssssSplit;
                uvOffset = mat->uvOffset;
                uvScale = mat->uvScale;
                uvRotation = mat->uvRotation;
                const entt::entity slots[kTexChannels] = {mat->tex, mat->texMR, mat->texNormal, mat->texEmissive,
                                                          mat->texTransmission};
                if (rend.visible)
                    for (int c = 0; c < kTexChannels; ++c)
                        setTexture(inst, c, textureFor(slots[c], reg));
            }
        Mat4 model = Mat4(1.0f);
        const bool isSoft = reg.try_get<SoftBodyData>(e) != nullptr;
        const GpuMesh& geom = m_geoms[(size_t)im.geom];
        im.noCull = isSoft || alphaMode == 2 || refraction > 0.0f || geom.animated;
        if (const auto* wt = reg.try_get<WorldTransform>(e)) {
            im.wpos = wt->pos;
            // soft-body vertices are simulated in world space: their WorldTransform is the pin anchor, not a render
            // transform
            if (!isSoft)
                model = wt->toMat4();
        }
        im.alphaMode = alphaMode;
        im.refraction = refraction;
        im.visible = rend.visible;
        // Caster sphere for the shadow passes. Soft bodies are simulated in world space against an arbitrary pin
        // anchor, so their mesh bounds say nothing about where they are: keep them always-drawn.
        const float scMax = std::max(
            {glm::length(glm::vec3(model[0])), glm::length(glm::vec3(model[1])), glm::length(glm::vec3(model[2]))});
        im.cullCenter = isSoft ? im.wpos : V3(model * V4(geom.boundCenter, 1.0f));
        im.boundR = isSoft ? 1e9f : geom.boundRadius * scMax;
        writeInstances(inst, model, reg.try_get<Instances>(e));
        if (ssssWeight.x > 0.0f || ssssWeight.y > 0.0f || ssssWeight.z > 0.0f)
            m_hasSss = true;
        if (refraction > 0.0f)
            m_hasGlass = true;
        if (alphaMode == 2 || refraction > 0.0f)
            m_hasTrans = true;
        ModelUbo mb =
            packModel(model, base, metallic, roughness, emissive, baseAlpha, alphaCutoff, (float)alphaMode, ssssWeight,
                      refraction, ior, normalScale, ssssScale, ssssSplit, uvOffset, uvScale, uvRotation);
        mb.interpSoft = isSoft ? 1.0f : 0.0f; // vertex shader mixes posPrev→pos for soft bodies only
        mb.interpAlpha = m_interpAlpha;
        mb.normalMode[0] = im.uniformScale ? 1.0f : 0.0f;
        vkWriteBuffer(m_dev, im.modelMem[m_slot], &mb, sizeof(ModelUbo));
    }
}

namespace {

void setPassId(VkCommandBuffer cmd, VkPipelineLayout pl, float id) {
    vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &id);
}

} // namespace

void Renderer::renderOpaquePass(VkCommandBuffer cmd, VkApp& app, const float bg[3]) {
    const VkExtent2D ext = app.renderExtent();
    VkViewport vpt{0, (float)ext.height, (float)ext.width, -(float)ext.height, 0, 1};
    VkRect2D sc{0, 0, ext.width, ext.height};
    VkClearValue scv[4]{};
    scv[0].color = {bg[0], bg[1], bg[2], 0.0f};
    scv[1].depthStencil = {1.0f, 0};
    scv[2].color = {0.0f, 0.0f, 0.0f, 0.0f};
    scv[3].color = {0.0f, 0.0f, 0.0f, 0.0f};
    VkRenderPassBeginInfo spb{};
    spb.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    spb.renderPass = app.sceneRenderPass();
    spb.framebuffer = app.sceneFramebuffer();
    spb.renderArea = {{0, 0}, ext};
    spb.clearValueCount = 4;
    spb.pClearValues = scv;
    vkCmdBeginRenderPass(cmd, &spb, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdSetViewport(cmd, 0, 1, &vpt);
    vkCmdSetScissor(cmd, 0, 1, &sc);
    drawSky(cmd); // first, with no depth test: everything below draws over it
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipe);
    setPassId(cmd, m_pl, 0.0f);
    auto cull = [this](const V3& center, float radius) {
        return cullSphereFrustum(center, radius);
    };
    for (auto& im : m_insts) {
        if (!im.visible || im.dead || im.alphaMode == 2 || im.refraction > 0.0f)
            continue;
        drawVisibleInstances(cmd, m_pl, im, im.set[m_slot], cull);
    }
    vkCmdEndRenderPass(cmd);
}

void Renderer::renderTransparentPass(VkCommandBuffer cmd, VkApp& app, const V3& camPos) {
    if (!m_hasTrans)
        return;
    const VkExtent2D ext = app.renderExtent();
    VkViewport vpt{0, (float)ext.height, (float)ext.width, -(float)ext.height, 0, 1};
    VkRect2D sc{0, 0, ext.width, ext.height};
    VkRenderPass rp = app.sceneNoClearRenderPass();
    VkFramebuffer fb = app.sceneNoClearFramebuffer();
    float passId = 1.0f;
    VkRenderPassBeginInfo spb{};
    spb.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    spb.renderPass = rp;
    spb.framebuffer = fb;
    spb.renderArea = {{0, 0}, ext};
    vkCmdBeginRenderPass(cmd, &spb, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdSetViewport(cmd, 0, 1, &vpt);
    vkCmdSetScissor(cmd, 0, 1, &sc);
    std::vector<int> trans;
    for (size_t i = 0; i < m_insts.size(); ++i)
        if (m_insts[i].visible && !m_insts[i].dead && (m_insts[i].alphaMode == 2 || m_insts[i].refraction > 0.0f))
            trans.push_back((int)i);
    std::ranges::sort(trans, [&](int a, int b) {
        const V3 da = camPos - m_insts[a].wpos, db = camPos - m_insts[b].wpos;
        return glm::dot(db, db) > glm::dot(da, da);
    });
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeBlend);
    setPassId(cmd, m_pl, passId);
    auto cull = [this](const V3& center, float radius) {
        return cullSphereFrustum(center, radius);
    };
    for (int i : trans) {
        auto& im = m_insts[i];
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, im.refraction > 0.0f ? m_pipeBlendCull : m_pipeBlend);
        drawVisibleInstances(cmd, m_pl, im, im.setTrans[m_slot], cull);
    }
    vkCmdEndRenderPass(cmd);
}

void Renderer::renderSceneBuffers(VkCommandBuffer cmd, VkApp& app, const float bg[3], const CameraView& cv) {
    updateFrustum(cv);
    const VkExtent2D ext = app.renderExtent();
    const uint32_t mips = app.sceneColorMips();
    renderOpaquePass(cmd, app, bg);
    app.stamp(cmd, VkApp::kStampOpaque);
    const bool needRead = m_hasSss || m_hasGlass || m_hasFog; // all three read the depth copy
    if (needRead) {
        const VkImageLayout scNew = m_hasSss ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        const VkAccessFlags scDst =
            m_hasSss ? (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT) : VK_ACCESS_SHADER_READ_BIT;
        vkImgBarrier(cmd, app.sceneColorImage(), VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                     scNew, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, scDst, 1);
        vkImgBarrier(cmd, app.depthImage(), VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                     VK_IMAGE_LAYOUT_GENERAL,
                     VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                     VK_ACCESS_SHADER_READ_BIT, 1);
        if (m_hasSss) {
            vkImgBarrier(cmd, app.sceneColorTempImage(), VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                         VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT, 1);
            if (mips > 1)
                vkImgBarrier(cmd, app.sceneColorImage(), VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                             VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_READ_BIT, mips - 1,
                             VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, 1);
            vkImgBarrier(cmd, app.sssDiffuseImage(), VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                         VK_IMAGE_LAYOUT_GENERAL, 0,
                         VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
                         mips - 1);
            vkImgBarrier(cmd, app.sssWeightImage(), VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                         VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_READ_BIT, 1);
            vkImgBarrier(cmd, app.sssPostImage(), VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                         VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_READ_BIT, 1);
        }
        vkImgBarrier(cmd, app.depthCopyImage(), VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, 1);
    }
    // depth copy while the depth buffer is still in GENERAL; every reader below (SSS blur, glass refraction,
    // fog) samples the copy, which stays read-only for the rest of the frame
    if (needRead)
        copySceneDepth(cmd, app);
    if (m_hasSss && mips > 1)
        for (uint32_t mip = 1; mip < mips; ++mip) {
            const int sw = std::max(1, (int)(ext.width >> (mip - 1)));
            const int sh = std::max(1, (int)(ext.height >> (mip - 1)));
            const int dw = std::max(1, (int)(ext.width >> mip));
            const int dh = std::max(1, (int)(ext.height >> mip));
            VkImageBlit ib{};
            ib.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip - 1, 0, 1};
            ib.srcOffsets[1] = {sw, sh, 1};
            ib.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 0, 1};
            ib.dstOffsets[1] = {dw, dh, 1};
            vkCmdBlitImage(cmd, app.sssDiffuseImage(), VK_IMAGE_LAYOUT_GENERAL, app.sssDiffuseImage(),
                           VK_IMAGE_LAYOUT_GENERAL, 1, &ib, VK_FILTER_LINEAR);
        }
    renderSssBlur(cmd, app, cv);
    app.stamp(cmd, VkApp::kStampBlur);
    VkImageLayout sceneOld;
    VkAccessFlags sceneSrc;
    if (m_hasSss) {
        sceneOld = VK_IMAGE_LAYOUT_GENERAL;
        sceneSrc = VK_ACCESS_SHADER_WRITE_BIT;
    } else if (needRead) {
        sceneOld = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        sceneSrc = VK_ACCESS_SHADER_READ_BIT;
    } else {
        sceneOld = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        sceneSrc = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    }
    vkImgBarrier(cmd, app.sceneColorImage(), VK_IMAGE_ASPECT_COLOR_BIT, sceneOld, VK_IMAGE_LAYOUT_GENERAL, sceneSrc,
                 VK_ACCESS_TRANSFER_READ_BIT | (m_hasGlass ? VK_ACCESS_TRANSFER_WRITE_BIT : 0), 1);
    if (m_hasGlass && mips > 1)
        vkImgBarrier(cmd, app.sceneColorImage(), VK_IMAGE_ASPECT_COLOR_BIT,
                     m_hasSss ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0,
                     VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, mips - 1,
                     VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, 1);
    if (m_hasGlass)
        for (uint32_t mip = 1; mip < mips; ++mip) {
            const int sw = std::max(1, (int)(ext.width >> (mip - 1)));
            const int sh = std::max(1, (int)(ext.height >> (mip - 1)));
            const int dw = std::max(1, (int)(ext.width >> mip));
            const int dh = std::max(1, (int)(ext.height >> mip));
            VkImageBlit ib{};
            ib.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip - 1, 0, 1};
            ib.srcOffsets[1] = {sw, sh, 1};
            ib.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 0, 1};
            ib.dstOffsets[1] = {dw, dh, 1};
            vkCmdBlitImage(cmd, app.sceneColorImage(), VK_IMAGE_LAYOUT_GENERAL, app.sceneColorImage(),
                           VK_IMAGE_LAYOUT_GENERAL, 1, &ib, VK_FILTER_LINEAR);
        }
    if (app.hdrView() != m_hdrView) {
        m_hdrView = app.hdrView();
        m_hdrFirst = true;
    }
    const VkImageLayout hdrOld = m_hdrFirst ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const VkAccessFlags hdrSrcA = m_hdrFirst ? 0 : VK_ACCESS_SHADER_READ_BIT;
    vkImgBarrier(cmd, app.hdrImage(), VK_IMAGE_ASPECT_COLOR_BIT, hdrOld, VK_IMAGE_LAYOUT_GENERAL, hdrSrcA,
                 VK_ACCESS_TRANSFER_WRITE_BIT, 1);
    {
        VkImageBlit ib{};
        ib.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        ib.srcOffsets[1] = {int(ext.width), int(ext.height), 1};
        ib.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        ib.dstOffsets[1] = {int(ext.width), int(ext.height), 1};
        vkCmdBlitImage(cmd, app.sceneColorImage(), VK_IMAGE_LAYOUT_GENERAL, app.hdrImage(), VK_IMAGE_LAYOUT_GENERAL, 1,
                       &ib, VK_FILTER_LINEAR);
    }
    vkImgBarrier(cmd, app.hdrImage(), VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 1);
    m_hdrFirst = false;
    if (needRead)
        vkImgBarrier(cmd, app.depthImage(), VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_GENERAL,
                     VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                     VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT, 1);
    if (m_hasGlass) {
        // the depth copy is already SHADER_READ_ONLY (copySceneDepth); only sceneColor still needs the flip
        vkImgBarrier(cmd, app.sceneColorImage(), VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
                     mips);
    }
    renderTransparentPass(cmd, app, cv.pos);
    app.stamp(cmd, VkApp::kStampTransp);
    // Fog last: it filters everything the frame produced (opaque and transparent) on its way to the tonemap,
    // which composites rgb * transmittance + in-scatter.
    if (m_hasFog)
        renderFog(cmd, app);
    app.stamp(cmd, VkApp::kStampPost);
}

void Renderer::ensureSceneSamplers(VkApp& app) {
    if (app.sceneColorView() != m_sssSceneView || app.sceneColorTempView() != m_sssTempView ||
        app.depthView() != m_sssDepthView || app.depthCopyView() != m_sssDepthCopyView ||
        app.sssDiffuseView() != m_sssDiffuseView || app.sssWeightView() != m_sssWeightView ||
        app.sssPostView() != m_sssPostView || m_samplersDirty) {
        updateSceneSamplers(app);
        m_samplersDirty = false;
    }
}

void Renderer::updateSceneSamplers(VkApp& app) {
    // Rare path (view changes / new instances): wait for all in-flight frames before touching any set — the
    // SSS sets and every instance's slot sets may all be in use by up to kSlots-1 older frames.
    if (m_app)
        m_app->waitAll();
    m_sssSceneView = app.sceneColorView();
    m_sssTempView = app.sceneColorTempView();
    m_sssDepthView = app.depthView();
    m_sssDepthCopyView = app.depthCopyView();
    m_sssDiffuseView = app.sssDiffuseView();
    m_sssWeightView = app.sssWeightView();
    m_sssPostView = app.sssPostView();
    const VkDescriptorImageInfo sceneSam{m_sceneColorSampler, app.sceneColorView(),
                                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo sceneStore{VK_NULL_HANDLE, app.sceneColorView(), VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorImageInfo sceneRw{VK_NULL_HANDLE, app.sceneColorView(), VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorImageInfo diffSam{m_sceneColorSampler, app.sssDiffuseView(), VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorImageInfo diffRw{VK_NULL_HANDLE, app.sssDiffuseView(), VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorImageInfo weightSam{m_sceneColorSampler, app.sssWeightView(), VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorImageInfo postSam{m_sceneColorSampler, app.sssPostView(), VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorImageInfo tempSam{m_sceneColorSampler, app.sceneColorTempView(),
                                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo tempStore{VK_NULL_HANDLE, app.sceneColorTempView(), VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorImageInfo dcopySam{m_depthCopySampler, app.depthCopyView(),
                                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    WriteDescs w;
    w.image(m_sssSet[0], 0, diffSam);
    w.image(m_sssSet[0], 1, tempStore, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
    w.image(m_sssSet[0], 2, dcopySam);
    w.image(m_sssSet[1], 0, tempSam);
    w.image(m_sssSet[1], 1, sceneStore, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
    w.image(m_sssSet[1], 2, dcopySam);
    w.image(m_sssSet[0], 3, sceneRw, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
    w.image(m_sssSet[0], 4, diffRw, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
    w.image(m_sssSet[1], 3, sceneRw, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
    w.image(m_sssSet[1], 4, diffRw, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
    w.image(m_sssSet[0], 5, weightSam);
    w.image(m_sssSet[1], 5, weightSam);
    w.image(m_sssSet[0], 6, postSam);
    w.image(m_sssSet[1], 6, postSam);
    // Fog sets: skipped until the targets exist (a descriptor cannot hold a null view). ensureFogTargets calls
    // back into this function the moment they are created.
    if (m_fogInjSet[0] != VK_NULL_HANDLE && m_fogVolView != VK_NULL_HANDLE && m_fogImgView != VK_NULL_HANDLE) {
        const VkDescriptorImageInfo volStore{VK_NULL_HANDLE, m_fogVolView, VK_IMAGE_LAYOUT_GENERAL};
        const VkDescriptorImageInfo volSam{m_fogVolSampler, m_fogVolView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo imgStore{VK_NULL_HANDLE, m_fogImgView, VK_IMAGE_LAYOUT_GENERAL};
        for (int s = 0; s < kRing; ++s) {
            w.image(m_fogInjSet[s], 2, dcopySam);
            w.buffer(m_fogInjSet[s], 3, {m_vpUbuf[s], 0, sizeof(ViewUbo)});
            w.image(m_fogInjSet[s], 12, m_shadowInfo);
            w.buffer(m_fogInjSet[s], 13, {m_lightsUbuf[s], 0, sizeof(LightsUbo)});
            w.image(m_fogInjSet[s], 17, m_sunShadowInfo);
            w.buffer(m_fogInjSet[s], 18, {m_sunUbuf[s], 0, sizeof(SunUbo)});
            w.image(m_fogInjSet[s], 20, volStore, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
            w.image(m_fogInjSet[s], 23, m_envIrrInfo);
            w.image(m_fogUpSet[s], 2, dcopySam);
            w.buffer(m_fogUpSet[s], 3, {m_vpUbuf[s], 0, sizeof(ViewUbo)});
            w.image(m_fogUpSet[s], 21, volSam);
            w.image(m_fogUpSet[s], 22, imgStore, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
        }
    }
    w.update(m_dev);
    const VkDescriptorImageInfo neutral{m_texSampler, m_white.view, VK_IMAGE_LAYOUT_GENERAL};
    WriteDescs wi;
    for (const auto& inst : m_insts) {
        if (inst.dead)
            continue;
        for (int s = 0; s < kRing; ++s) {
            wi.image(inst.set[s], 2, neutral);
            wi.image(inst.setTrans[s], 2, dcopySam);
            wi.image(inst.set[s], 15, neutral);
            wi.image(inst.setTrans[s], 15, sceneSam);
        }
    }
    wi.update(m_dev);
}

void Renderer::writeLights(const entt::registry& reg) {
    LightsUbo u{};
    int n = 0;
    reg.view<WorldTransform, PointLight>().each([&](auto, const WorldTransform& wt, const PointLight& p) {
        if (n >= kMaxLights || p.on < 0.5f || p.intensity <= 0.0f)
            return;
        LightGPU& g = u.lights[n++];
        g.pos[0] = wt.pos.x;
        g.pos[1] = wt.pos.y;
        g.pos[2] = wt.pos.z;
        g.intensity = p.intensity;
        g.color[0] = p.color.x;
        g.color[1] = p.color.y;
        g.color[2] = p.color.z;
        g.radius = p.radius;
        g.on = p.on;
        g.shadowNear = p.shadowNear;
        // A negative far plane takes the shaders' existing unshadowed early-out, without a cube fetch.
        g.shadowFar = p.castShadow ? p.shadowFar : -1.0f;
        g.shadowNormalBias = p.shadowNormalBias;
        g.biasBase = p.shadowBiasBase;
        g.biasSlope = p.shadowBiasSlope;
        g.searchScale = p.shadowSearchScale;
        g.maxRadius = p.shadowMaxRadius;
    });
    u.count = n;
    vkWriteBuffer(m_dev, m_lightsMem[m_slot], &u, sizeof(LightsUbo));
}

void Renderer::drawInstance(VkCommandBuffer cmd, VkPipelineLayout pl, const GpuMesh& g, VkDescriptorSet set,
                            uint32_t nInstances, uint32_t firstInstance, bool bindResources) {
    if (pl == m_shadowPl) { // the shadow passes share this helper; count them apart from the scene passes
        ++m_stats.shadowDraws;
        m_stats.shadowInsts += nInstances;
    } else {
        ++m_stats.draws;
        m_stats.insts += nInstances;
    }
    if (bindResources) {
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &set, 0, nullptr);
        vkCmdBindIndexBuffer(cmd, g.ibuf, 0, VK_INDEX_TYPE_UINT32);
    }
    vkCmdDrawIndexed(cmd, g.idxCount, nInstances, 0, 0, firstInstance);
}

void Renderer::draw(VkCommandBuffer cmd, VkApp& app, uint32_t fb, entt::registry& reg, const RenderSettings& rs) {
    m_exposure = rs.exposure;
    m_sssDepthReject = rs.sssDepthReject;
    m_hasFog = rs.fogEnable > 0.5f;
    m_fogDensity = rs.fogDensity;
    m_fogAlbedo[0] = rs.fogAlbedo[0];
    m_fogAlbedo[1] = rs.fogAlbedo[1];
    m_fogAlbedo[2] = rs.fogAlbedo[2];
    m_fogG = rs.fogG;
    m_fogResScale = rs.fogResolutionScale;
    m_fogSunMul = rs.fogSunMul;
    m_fogLightMul = rs.fogLightMul;
    m_fogAmbient = rs.fogAmbient;
    const VkExtent2D rend = app.renderExtent();
    const VkExtent2D ext = app.extent();
    syncEnvironments(app, reg);
    writeViewUbo(m_camView, envIntensity(reg), rend, rs.sssCurvScale);
    prepBuffers(reg);
    ensureSceneSamplers(app);
    m_stats = {};
    // rec* measure command *recording* on this thread; the GPU's own timings come from the stamps (VkApp::gpu).
    auto tPrev = std::chrono::steady_clock::now();
    auto recMs = [&](float& acc) {
        const auto now = std::chrono::steady_clock::now();
        if (profOn)
            acc += msBetween(tPrev, now);
        tPrev = now;
    };
    app.stamp(cmd, VkApp::kStampBegin);
    for (auto e : reg.view<UICanvas>())
        uiRender(e, cmd);
    recMs(prof.recUi);
    app.stamp(cmd, VkApp::kStampUi);
    renderShadowCubes(cmd, reg);
    renderSunCascades(cmd, reg, m_camView);
    recMs(prof.recShadow);
    app.stamp(cmd, VkApp::kStampShadow);
    renderSceneBuffers(cmd, app, rs.bgColor, m_camView);
    recMs(prof.recScene);
    hdrBarrier(cmd, app);
    if (app.hdrView() != m_tmSrcView || m_fogImgView != m_tmFogView)
        rebuildTonemapSet(app);
    writeTonemapUbo(0.0f, 0.0f, (float)ext.width, (float)ext.height, tonemapLsb(app.swapchainFormat()));
    drawTonemapRegion(cmd, app, fb, {0, 0, ext.width, ext.height}, true);
    recMs(prof.recTonemap);
    app.stamp(cmd, VkApp::kStampEnd);
    prof.draws = m_stats.draws;
    prof.insts = m_stats.insts;
    prof.shadowDraws = m_stats.shadowDraws;
    prof.shadowInsts = m_stats.shadowInsts;
    vkCmdEndRenderPass(cmd);
    // --shot N PATH: after frame N, dump the tonemapped swapchain image to PATH
    const bool shot = m_shotFrame > 0 && ++m_shotSeen == (uint32_t)m_shotFrame;
    VkBuffer shotBuf = VK_NULL_HANDLE;
    VkDeviceMemory shotMem = VK_NULL_HANDLE;
    if (shot) {
        vkImgBarrier(cmd, app.image(fb), VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                     VK_ACCESS_TRANSFER_READ_BIT, 1, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT);
        const VkExtent2D se = app.extent();
        vkMakeBuffer(m_dev, m_pdev, shotBuf, shotMem, (VkDeviceSize)se.width * se.height * 4,
                     VK_BUFFER_USAGE_TRANSFER_DST_BIT, nullptr);
        VkBufferImageCopy bic{};
        bic.bufferImageHeight = 1;
        bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        bic.imageExtent = {se.width, se.height, 1};
        vkCmdCopyImageToBuffer(cmd, app.image(fb), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shotBuf, 1, &bic);
        vkImgBarrier(cmd, app.image(fb), VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_READ_BIT, 0, 1, VK_PIPELINE_STAGE_TRANSFER_BIT,
                     VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    }
    app.submit(cmd);
    if (shot) {
        app.flushBatch(); // async: queue the copy now so drain() waits for it (no-ops in --sync mode)
        app.drain();
        void* p;
        VK(vkMapMemory(m_dev, shotMem, 0, VK_WHOLE_SIZE, 0, &p));
        const VkExtent2D se = app.extent();
        std::vector<uint8_t> rgba((size_t)se.width * se.height * 4);
        const uint32_t* px = (const uint32_t*)p;
        const bool fmt10 = app.swapchainFormat() == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        for (size_t i = 0; i < rgba.size() / 4; ++i) {
            const uint32_t w = px[i];
            rgba[i * 4 + 0] = fmt10 ? (uint8_t)((w & 0x3FF) >> 2) : (uint8_t)((w >> 16) & 0xFF);
            rgba[i * 4 + 1] = fmt10 ? (uint8_t)(((w >> 10) & 0x3FF) >> 2) : (uint8_t)((w >> 8) & 0xFF);
            rgba[i * 4 + 2] = fmt10 ? (uint8_t)(((w >> 20) & 0x3FF) >> 2) : (uint8_t)(w & 0xFF);
            rgba[i * 4 + 3] = 0xFF;
        }
        vkUnmapMemory(m_dev, shotMem);
        if (stbi_write_png(m_shotPath.c_str(), (int)se.width, (int)se.height, 4, rgba.data(), (int)se.width * 4))
            std::fprintf(stderr, "3dsim: shot wrote %s (%ux%u)\n", m_shotPath.c_str(), se.width, se.height);
        vkDestroyBuffer(m_dev, shotBuf, nullptr);
        vkFreeMemory(m_dev, shotMem, nullptr);
    }
}

void Renderer::shutdown() {
    if (m_dev == VK_NULL_HANDLE)
        return;
    m_entInst.clear();
    m_entTex.clear();
    m_freeInst.clear();
    m_freeTex.clear();
    for (auto& inst : m_insts)
        for (int s = 0; s < kRing; ++s)
            vkFreeBuffer(m_dev, inst.modelUbuf[s], inst.modelMem[s]);
    for (auto& g : m_geoms) {
        vkFreeBuffer(m_dev, g.pos, g.posMem);
        vkFreeBuffer(m_dev, g.nrm, g.nrmMem);
        vkFreeBuffer(m_dev, g.uv, g.uvMem);
        vkFreeBuffer(m_dev, g.ibuf, g.ibmem);
    }
    for (auto& t : m_texs)
        vkFreeImage2D(m_dev, t.img, t.mem, t.view);
    releaseSss();
    releaseFog();
    vkFreeImage2D(m_dev, m_white.img, m_white.mem, m_white.view);
    vkFree(m_dev, &m_texSampler, vkDestroySampler);
    releaseEnv();
    releaseSky();
    for (VkDescriptorPool p : m_meshPools)
        vkDestroyDescriptorPool(m_dev, p, nullptr);
    m_meshPools.clear();
    vkFree(m_dev, &m_dsl, vkDestroyDescriptorSetLayout);
    vkFree(m_dev, &m_pl, vkDestroyPipelineLayout);
    vkFree(m_dev, &m_pipe, vkDestroyPipeline);
    vkFree(m_dev, &m_pipeBlend, vkDestroyPipeline);
    vkFree(m_dev, &m_pipeBlendCull, vkDestroyPipeline);
    for (auto* fb : m_noClearFbs)
        vkDestroyFramebuffer(m_dev, fb, nullptr);
    vkFree(m_dev, &m_noClearRp, vkDestroyRenderPass);
    if (m_xrReady) {
        for (auto& eye : m_xrFbs)
            for (auto* fb : eye)
                vkDestroyFramebuffer(m_dev, fb, nullptr);
        for (auto& eye : m_xrViews)
            for (auto* v : eye)
                vkDestroyImageView(m_dev, v, nullptr);
        vkFree(m_dev, &m_xrPipe, vkDestroyPipeline);
        vkFree(m_dev, &m_xrRp, vkDestroyRenderPass);
        for (int s = 0; s < kRing; ++s)
            vkFreeBuffer(m_dev, m_xrTmUbuf[s], m_xrTmMem[s]);
    }
    vkFree(m_dev, &m_tmPool, vkDestroyDescriptorPool);
    vkFree(m_dev, &m_tmDsl, vkDestroyDescriptorSetLayout);
    vkFree(m_dev, &m_tmPl, vkDestroyPipelineLayout);
    vkFree(m_dev, &m_tmPipe, vkDestroyPipeline);
    for (int s = 0; s < kRing; ++s) {
        vkFreeBuffer(m_dev, m_tmUbuf[s], m_tmMem[s]);
        vkFreeBuffer(m_dev, m_vpUbuf[s], m_vpMem[s]);
    }
    for (uint32_t l = 0; l < kMaxLights * 6; ++l) {
        vkDestroyFramebuffer(m_dev, m_shadowFb[l], nullptr);
        vkDestroyImageView(m_dev, m_shadowColorFace[l], nullptr);
    }
    for (auto* face : m_shadowDepthFace)
        vkDestroyImageView(m_dev, face, nullptr);
    for (int s = 0; s < kRing; ++s)
        vkFreeBuffer(m_dev, m_lightsUbuf[s], m_lightsMem[s]);
    for (uint32_t c = 0; c < kSunCascades; ++c) {
        vkFree(m_dev, &m_sunFb[c], vkDestroyFramebuffer);
        vkFree(m_dev, &m_sunLayer[c], vkDestroyImageView);
        vkFree(m_dev, &m_sunDepthLayer[c], vkDestroyImageView);
    }
    vkFree(m_dev, &m_sunSampleView, vkDestroyImageView);
    if (m_sunShadow) {
        vkDestroyImage(m_dev, m_sunShadow, nullptr);
        vkFreeMemory(m_dev, m_sunShadowMem, nullptr);
    }
    if (m_sunDepth) {
        vkDestroyImage(m_dev, m_sunDepth, nullptr);
        vkFreeMemory(m_dev, m_sunDepthMem, nullptr);
    }
    for (int s = 0; s < kRing; ++s)
        vkFreeBuffer(m_dev, m_sunUbuf[s], m_sunMem[s]);
    vkFree(m_dev, &m_sunPipe, vkDestroyPipeline);
    vkFree(m_dev, &m_sunShadowSampler, vkDestroySampler);
    vkFree(m_dev, &m_shadowPipe, vkDestroyPipeline);
    vkFree(m_dev, &m_shadowPl, vkDestroyPipelineLayout);
    vkFree(m_dev, &m_shadowRp, vkDestroyRenderPass);
    vkFree(m_dev, &m_shadowSampler, vkDestroySampler);
    vkFree(m_dev, &m_shadowSampleView, vkDestroyImageView);
    if (m_shadowCube) {
        vkDestroyImage(m_dev, m_shadowCube, nullptr);
        vkFreeMemory(m_dev, m_shadowCubeMem, nullptr);
    }
    if (m_shadowDepth) {
        vkDestroyImage(m_dev, m_shadowDepth, nullptr);
        vkFreeMemory(m_dev, m_shadowDepthMem, nullptr);
    }
    releaseUi();
}
