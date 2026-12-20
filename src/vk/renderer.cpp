#include "vk/renderer.hpp"

#include "assets.hpp"
#include "ecs.hpp"
#include "fog_inject_spv.hpp"
#include "fog_upsample_spv.hpp"
#include "mesh_frag_spv.hpp"
#include "mesh_vert_spv.hpp"
#include "sss_blur_spv.hpp"
#include "tonemap_frag_spv.hpp"
#include "tonemap_vert_spv.hpp"
#include "ui.hpp"
#include "util.hpp"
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

ModelUbo packModel(const Mat4& model, const V3& baseColor, float metallic, float roughness, const V3& emissive,
                   float baseAlpha, float alphaCutoff, float alphaMode, const V3& ssssWeight, float refraction,
                   float ior, float normalScale, float ssssScale, float ssssSplit, const V2& uvOffset = V2{0.0f, 0.0f},
                   const V2& uvScale = V2{1.0f, 1.0f}, float uvRotation = 0.0f) {
    ModelUbo mb{};
    std::memcpy(mb.model, &model, 64);
    mb.baseColor[0] = baseColor.x;
    mb.baseColor[1] = baseColor.y;
    mb.baseColor[2] = baseColor.z;
    mb.metallic = metallic;
    mb.roughness = roughness;
    mb.baseAlpha = baseAlpha;
    mb.alphaCutoff = alphaCutoff;
    mb.alphaMode = alphaMode;
    mb.emissive[0] = emissive.x;
    mb.emissive[1] = emissive.y;
    mb.emissive[2] = emissive.z;
    mb.ssssWeight[0] = ssssWeight.x;
    mb.ssssWeight[1] = ssssWeight.y;
    mb.ssssWeight[2] = ssssWeight.z;
    mb.refraction = refraction;
    mb.ior = ior;
    mb.normalScale = normalScale;
    mb.ssssScale = ssssScale;
    mb.ssssSplit = ssssSplit;
    mb.uvOffset[0] = uvOffset.x;
    mb.uvOffset[1] = uvOffset.y;
    mb.uvScale[0] = uvScale.x;
    mb.uvScale[1] = uvScale.y;
    mb.uvRotation = uvRotation;
    return mb;
}

std::vector<VkDescriptorSetLayoutBinding> meshBinds() {
    return {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT},
        {3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT},
        {4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT},
        {5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT},
        {8, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT}, // posPrev (soft-body interpolation)
        // Per-instance model matrices (std430 mat4[]). Every draw item has at least one; see InstancedMesh.
        // Buffer bindings must stay ahead of the image ones: vkMakeSet() pairs bufs[i] with binds[i].
        {19, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT},
        {6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {7, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {9, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {10, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {11, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {14, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {16, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT}, // transmission weight
        {12, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {13, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {15, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {17, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT}, // cascaded sun shadow
        {18, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},         // sun params + cascades
    };
}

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
    vkMakeSamplerEx(m_dev, m_pdev, VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_REPEAT, true, 0.0f, 16.0f,
                    m_texSampler);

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

void Renderer::releaseUi() {
    for (auto& [e, t] : m_uiTargs) {
        (void)e;
        vkFree(m_dev, &t.fb, vkDestroyFramebuffer);
        vkFree(m_dev, &t.rp, vkDestroyRenderPass);
    }
}

void Renderer::freeUiTarget(entt::entity e) {
    const auto it = m_uiTargs.find(e);
    if (it == m_uiTargs.end())
        return;
    vkFree(m_dev, &it->second.fb, vkDestroyFramebuffer);
    vkFree(m_dev, &it->second.rp, vkDestroyRenderPass);
    m_uiTargs.erase(it);
}

int Renderer::addMesh(const Mesh& mesh) {
    const auto n = (uint32_t)mesh.vertexCount();
    const VkDeviceSize attrSize = (VkDeviceSize)12 * n;
    GpuMesh g;
    g.vtxCount = n;
    g.idxCount = (uint32_t)mesh.indices.size();
    for (size_t v = 0; v + 2 < mesh.pos.size(); v += 3)
        g.boundRadius = std::max(g.boundRadius, glm::length(V3{mesh.pos[v], mesh.pos[v + 1], mesh.pos[v + 2]}));
    // TRANSFER bits: soft bodies copy pos→posPrev (render interpolation) at each tick start
    vkMakeBufferDev(m_dev, m_pdev, g.pos, g.posMem, attrSize,
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                        VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                    mesh.pos.data());
    vkMakeBufferDev(m_dev, m_pdev, g.nrm, g.nrmMem, attrSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, mesh.nrm.data());
    vkMakeBufferDev(m_dev, m_pdev, g.uv, g.uvMem, (VkDeviceSize)8 * n, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                    mesh.uv.data());
    vkMakeBufferDev(m_dev, m_pdev, g.ibuf, g.ibmem, (VkDeviceSize)g.idxCount * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                    mesh.indices.data());
    m_geoms.push_back(g);
    return (int)m_geoms.size() - 1;
}

GpuMeshRef Renderer::requestVerts(const entt::registry&, const Mesh& mesh, entt::entity keyEnt) {
    const auto it = m_entGeom.find(keyEnt);
    if (it != m_entGeom.end()) {
        const GpuMesh& g = m_geoms[(size_t)it->second];
        return {it->second,
                MeshGpu{VertexStore{g.pos, g.posMem, g.vtxCount}, VertexStore{g.nrm, g.nrmMem, g.vtxCount}}};
    }
    const int slot = addMesh(mesh);
    m_entGeom[keyEnt] = slot;
    const GpuMesh& g = m_geoms[(size_t)slot];
    return {slot, MeshGpu{VertexStore{g.pos, g.posMem, g.vtxCount}, VertexStore{g.nrm, g.nrmMem, g.vtxCount}}};
}

GpuMeshRef Renderer::vertsFor(entt::entity keyEnt) {
    const auto it = m_entGeom.find(keyEnt);
    if (it == m_entGeom.end())
        return {-1, MeshGpu{}};
    const GpuMesh& g = m_geoms[(size_t)it->second];
    return {it->second, MeshGpu{VertexStore{g.pos, g.posMem, g.vtxCount}, VertexStore{g.nrm, g.nrmMem, g.vtxCount}}};
}

int Renderer::geomFor(entt::entity g, const entt::registry& reg) {
    if (g == entt::null)
        return -1;
    const auto it = m_entGeom.find(g);
    if (it != m_entGeom.end())
        return it->second;
    const auto* gc = reg.try_get<Geometry>(g);
    if (!gc) {
        if (m_geomWarned.insert(g).second) {
            const auto* n = reg.try_get<Name>(g);
            std::fprintf(stderr, "3dsim: geometry entity '%s' has no Geometry component\n",
                         n ? n->id.c_str() : "(unnamed)");
        }
        return -1;
    }
    Mesh m = gc->mesh;
    const int nv = m.vertexCount();
    if (nv <= 0) {
        if (m_geomWarned.insert(g).second)
            std::fprintf(stderr, "3dsim: geometry entity has no vertices\n");
        return -1;
    }
    if (m.nrm.empty())
        m.nrm.assign((size_t)nv * 3, 0.0f);
    if (m.uv.empty())
        m.uv.assign((size_t)nv * 2, 0.0f);
    for (uint32_t i : m.indices)
        if (i >= (uint32_t)nv) {
            if (m_geomWarned.insert(g).second)
                std::fprintf(stderr, "3dsim: geometry entity has an out-of-range index\n");
            return -1;
        }
    m_entGeom[g] = addMesh(m);
    return m_entGeom[g];
}

int Renderer::allocInstance(int geom) {
    const GpuMesh& g = m_geoms[geom];
    InstancedMesh inst;
    inst.geom = geom;
    const ModelUbo modelInit = packModel(Mat4(1.0f), V3{1.0f, 1.0f, 1.0f}, 0.0f, 0.5f, V3{0.0f, 0.0f, 0.0f}, 1.0f, 0.5f,
                                         0.0f, V3{0.0f, 0.0f, 0.0f}, 0.0f, 1.5f, 1.0f, 0.15f, 0.333f);
    for (int s = 0; s < kRing; ++s)
        vkMakeBuffer(m_dev, m_pdev, inst.modelUbuf[s], inst.modelMem[s], sizeof(ModelUbo),
                     VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &modelInit);
    // One identity instance matrix to start with: grown by writeInstances when an Instances component arrives.
    const Mat4 identity(1.0f);
    for (int s = 0; s < kRing; ++s)
        vkMakeBuffer(m_dev, m_pdev, inst.instBuf[s], inst.instMem[s], sizeof(float) * 16,
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, &identity);
    const VkDeviceSize attrSize = (VkDeviceSize)12 * g.vtxCount;
    if (m_poolUsed + 2 * kRing > m_poolCap) {
        m_meshPools.push_back(vkMakePool(m_dev, meshBinds(), (uint32_t)kPoolChunk));
        m_poolCap = kPoolChunk;
        m_poolUsed = 0;
    }
    // One set pair per ring slot; each slot's sets reference only that slot's UBOs and are never updated while
    // in flight (see the kRing comment in renderer.hpp).
    for (int s = 0; s < kRing; ++s) {
        // order must match meshBinds(): [0 pos, 1 nrm, 3 viewUbo, 4 modelUbo, 5 uv, 8 posPrev, 19 instance matrices]
        const std::vector<VkDescriptorBufferInfo> bi = {{g.pos, 0, attrSize},
                                                        {g.nrm, 0, attrSize},
                                                        {m_vpUbuf[s], 0, sizeof(ViewUbo)},
                                                        {inst.modelUbuf[s], 0, sizeof(ModelUbo)},
                                                        {g.uv, 0, (VkDeviceSize)8 * g.vtxCount},
                                                        {g.posPrev != VK_NULL_HANDLE ? g.posPrev : g.pos, 0, attrSize},
                                                        {inst.instBuf[s], 0, sizeof(float) * 16}};
        vkMakeSet(m_dev, m_meshPools.back(), m_dsl, meshBinds(), inst.set[s], bi);
        vkMakeSet(m_dev, m_meshPools.back(), m_dsl, meshBinds(), inst.setTrans[s], bi);
    }
    m_poolUsed += 2 * kRing;
    m_insts.push_back(inst);
    const int id = (int)m_insts.size() - 1;
    for (int c = 0; c < kTexChannels; ++c)
        setTexture(id, c, -1);
    WriteDescs sw;
    for (int s = 0; s < kRing; ++s) {
        const VkDescriptorBufferInfo lb{m_lightsUbuf[s], 0, sizeof(LightsUbo)};
        const VkDescriptorBufferInfo sb{m_sunUbuf[s], 0, sizeof(SunUbo)};
        sw.image(inst.set[s], 12, m_shadowInfo);
        sw.image(inst.setTrans[s], 12, m_shadowInfo);
        sw.buffer(inst.set[s], 13, lb);
        sw.buffer(inst.setTrans[s], 13, lb);
        sw.image(inst.set[s], 17, m_sunShadowInfo);
        sw.image(inst.setTrans[s], 17, m_sunShadowInfo);
        sw.buffer(inst.set[s], 18, sb);
        sw.buffer(inst.setTrans[s], 18, sb);
    }
    sw.update(m_dev);
    if (m_envReady) {
        for (int s = 0; s < kRing; ++s) {
            writeEnvSet(inst.set[s]);
            writeEnvSet(inst.setTrans[s]);
        }
    }
    m_samplersDirty = true;
    return id;
}

void Renderer::addGpuTexture(entt::entity e, const void* data, uint32_t w, uint32_t h, TexelFormat fmt, float lumCap) {
    const VkFormat vf = fmt == TexelFormat::RGB32F ? VK_FORMAT_R32G32B32A32_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
    const size_t bpt = fmt == TexelFormat::RGB32F ? 16 : 4;
    GpuTexture t;
    vkMakeImage2DMips(m_dev, m_pdev, vf, w, h, data, (VkDeviceSize)w * h * bpt, fmt == TexelFormat::RGBA8, t.img, t.mem,
                      t.view);
    t.w = w;
    t.h = h;
    t.lumCap = lumCap;
    m_texs.push_back(t);
    m_entTex[e] = (int)m_texs.size() - 1;
}

void Renderer::makeGpuTexture(entt::entity e, uint32_t w, uint32_t h) {
    GpuTexture t;
    vkMakeImage2DTarget(m_dev, m_pdev, w, h, t.img, t.mem, t.view);
    t.w = w;
    t.h = h;
    m_texs.push_back(t);
    m_entTex[e] = (int)m_texs.size() - 1;
}

namespace {
void repackRgb32f(std::vector<uint8_t>& d) {
    const size_t n = d.size() / 12;
    std::vector<uint8_t> rgba(n * 16);
    for (size_t i = 0; i < n; ++i) {
        std::memcpy(&rgba[i * 16], &d[i * 12], 12);
        rgba[i * 16 + 12] = 0x00;
        rgba[i * 16 + 13] = 0x00;
        rgba[i * 16 + 14] = 0x80;
        rgba[i * 16 + 15] = 0x3f;
    }
    d = std::move(rgba);
}

// The IBL cube is half float, which tops out at 65504: a texel above that arrives as +inf, and one inf texel
// turns every prefilter mip whose sampling cone reaches it to inf too - the glittering fireflies on rocks and
// skin. So clamp only what does not fit, and nothing else. An earlier version capped at a percentile of the
// luminance (p99.99 x 4); measured on Golden Gate Hills that pivot is 19.6 - ordinary sky, because its sun is
// 16 texels out of two million - so it clamped a 97371 sun down to 78 and quietly deleted the highlight from
// every reflection in the scene. Returns 0 when nothing needs clamping, which is what tells env_cube.comp to
// skip the min() entirely.
float hdrLumCap(const std::vector<float>& rgb) {
    float hi = 0.0f;
    for (size_t i = 0; i + 2 < rgb.size(); i += 3) {
        const float m = std::max({rgb[i], rgb[i + 1], rgb[i + 2]});
        if (std::isfinite(m) && m > hi)
            hi = m; // a source map carrying inf or NaN must not make the cap itself one
    }
    return hi > 60000.0f ? 60000.0f : 0.0f;
}
} // namespace

entt::entity Renderer::uploadTexture(entt::registry& reg, entt::entity texEnt) {
    const auto* t = reg.try_get<Texture>(texEnt);
    if (!t)
        return entt::null;
    std::vector<uint8_t> data = t->data;
    auto fmt = t->fmt;
    uint32_t w = t->w, h = t->h;
    float lumCap = 0.0f;
    const bool srgb = t->space == "srgb";
    const bool isHdr = fmt == TexelFormat::RGB32F ||
                       (t->path.size() > 4 && std::strcmp(t->path.c_str() + t->path.size() - 4, ".exr") == 0);
    if (data.empty()) {
        bool ok = false;
        const std::string dir = assetsRoot() + "/";
        if (isHdr) {
            HdrData hd;
            if (loadHdr(dir + t->path, hd) && !hd.rgb.empty()) {
                data.resize(hd.rgb.size() * 4);
                std::memcpy(data.data(), hd.rgb.data(), hd.rgb.size() * 4);
                w = hd.w;
                h = hd.h;
                fmt = TexelFormat::RGB32F;
                lumCap = hdrLumCap(hd.rgb);
                ok = true;
            }
        } else {
            TextureData td;
            if (loadTexture(dir + t->path, td, true) && !td.rgba.empty()) {
                data = std::move(td.rgba);
                w = td.w;
                h = td.h;
                ok = true;
            }
        }
        if (!ok) {
            TextureData td;
            if (loadEmbeddedTexture(t->path, td) && !td.rgba.empty()) {
                data = std::move(td.rgba);
                w = td.w;
                h = td.h;
                ok = true;
            }
        }
        if (!ok) {
            if (m_texWarned.insert(texEnt).second)
                std::fprintf(stderr, "3dsim: texture '%s' not found\n", t->path.c_str());
            return entt::null;
        }
    }
    if (srgb && fmt == TexelFormat::RGBA8)
        linearizeRgba(data);
    if (fmt == TexelFormat::RGB32F)
        repackRgb32f(data);
    const entt::entity ge = reg.create();
    reg.emplace<GPUTexture>(ge, GPUTexture{w, h, fmt});
    reg.emplace<Parent>(ge, texEnt);
    addGpuTexture(ge, data.data(), w, h, fmt, lumCap);
    return ge;
}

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

void Renderer::uiEnsureTarget(const entt::registry& reg, entt::entity canvas) {
    if (m_uiTargs.contains(canvas))
        return;
    const auto* g = reg.try_get<GPUTexture>(canvas);
    if (!g)
        return;
    const int tid = textureId(canvas);
    if (tid < 0)
        makeGpuTexture(canvas, g->w, g->h);
    const GpuTexture& t = m_texs[(size_t)textureId(canvas)];
    VkAttachmentDescription att{};
    att.format = VK_FORMAT_R8G8B8A8_UNORM;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkRenderPass rp = makeSimpleRenderPass(m_dev, att);
    VkImageView view = t.view;
    VkFramebuffer fb;
    makeFramebuffer(m_dev, rp, g->w, g->h, &view, 1, fb);
    m_uiTargs[canvas] = UiTarget{rp, fb};
}

int Renderer::instFor(entt::entity e, entt::entity geomEnt, const entt::registry& reg) {
    const int geom = geomFor(geomEnt, reg);
    if (geom < 0)
        return -1;
    auto it = m_entInst.find(e);
    if (it != m_entInst.end() && !m_insts[(size_t)it->second].dead && m_insts[(size_t)it->second].geom == geom)
        return it->second;
    if (it != m_entInst.end())
        queueFreeInst(it->second);
    const int inst = allocInstance(geom);
    m_entInst[e] = inst;
    return inst;
}

int Renderer::instOf(entt::entity e) const {
    const auto it = m_entInst.find(e);
    return it != m_entInst.end() ? it->second : -1;
}

int Renderer::textureId(entt::entity e) const {
    const auto it = m_entTex.find(e);
    return it != m_entTex.end() ? it->second : -1;
}

int Renderer::textureFor(entt::entity e, entt::registry& reg) {
    const entt::entity r = resolveTex(reg, e);
    if (r == entt::null && e != entt::null && !reg.try_get<GPUTexture>(e) && !reg.try_get<Texture>(e) &&
        m_texWarned.insert(e).second)
        std::fprintf(stderr, "3dsim: texture ref is neither a Texture nor a GPUTexture\n");
    return r == entt::null ? -1 : textureId(r);
}

// Instance matrices for one draw item. An entity without an Instances component is a single instance holding its own
// world transform, so the vertex shader always reads instB.m[gl_InstanceIndex] and has no non-instanced path at all.
void Renderer::writeInstances(int instId, const Mat4& groupWorld, const Instances* insts) {
    InstancedMesh& im = m_insts[(size_t)instId];
    const uint32_t n = insts ? (uint32_t)(insts->poses.size() / 10) : 1u;
    im.instCount = n > 0 ? n : 1u;

    // Static scatter (grass, rocks) is the common case: skip the compose and the upload when nothing moved. Moving
    // entities have no poses to compare, so they rebuild every frame - one matrix, and the same cost as the old
    // per-frame ModelUbo write.
    const bool same = insts && im.staged && im.lastPoses == insts->poses &&
                      std::memcmp(&im.lastGroup, &groupWorld, sizeof(Mat4)) == 0;
    if (!same) {
        im.stage.resize(n > 0 ? n : 1);
        if (insts) {
            for (uint32_t i = 0; i < n; ++i) {
                const float* p = insts->poses.data() + (size_t)i * 10;
                Transform t;
                t.pos = {p[0], p[1], p[2]};
                t.quat = {p[6], p[3], p[4], p[5]}; // Lua quats are {x,y,z,w}, glm's are {w,x,y,z}
                t.scale = {p[7], p[8], p[9]};
                im.stage[i] = groupWorld * t.toMat4();
            }
        } else {
            im.stage[0] = groupWorld;
        }
        im.lastPoses = insts ? insts->poses : std::vector<float>{};
        im.lastGroup = groupWorld;
        im.staged = true;
        im.poseVer++;
    }

    if (n > im.instCap) { // rare: only when an Instances component grows (scene load, a scatter added at runtime)
        if (m_app)
            m_app->waitAll(); // in-flight frames still hold sets pointing at the old buffers
        const uint32_t cap = std::max(n, im.instCap * 2);
        WriteDescs w;
        for (int s = 0; s < kRing; ++s) {
            vkFreeBuffer(m_dev, im.instBuf[s], im.instMem[s]);
            vkMakeBuffer(m_dev, m_pdev, im.instBuf[s], im.instMem[s], (VkDeviceSize)cap * sizeof(Mat4),
                         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, nullptr);
            const VkDescriptorBufferInfo bi{im.instBuf[s], 0, (VkDeviceSize)cap * sizeof(Mat4)};
            w.buffer(im.set[s], 19, bi, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
            w.buffer(im.setTrans[s], 19, bi, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
            im.slotVer[s] = -1; // fresh buffer: nothing uploaded yet
        }
        w.update(m_dev);
        im.instCap = cap;
    }

    if (im.slotVer[m_slot] != (int32_t)im.poseVer && !im.stage.empty()) {
        vkWriteBuffer(m_dev, im.instMem[m_slot], im.stage.data(), (VkDeviceSize)im.stage.size() * sizeof(Mat4));
        im.slotVer[m_slot] = (int32_t)im.poseVer;
    }
}

void Renderer::queueFreeInst(int inst) {
    m_insts[(size_t)inst].dead = true;
    m_freeInst.push_back(inst);
}

void Renderer::onRenderableDestroyed(entt::registry&, entt::entity e) {
    const auto it = m_entInst.find(e);
    if (it != m_entInst.end()) {
        queueFreeInst(it->second);
        m_entInst.erase(it);
    }
    m_entGeom.erase(e);
}

void Renderer::onTextureDestroyed(entt::registry&, entt::entity e) {
    m_texResolve.erase(e);
}

void Renderer::onGpuTextureDestroyed(entt::registry&, entt::entity e) {
    const auto it = m_entTex.find(e);
    if (it != m_entTex.end()) {
        m_freeTex.push_back(it->second);
        m_entTex.erase(it);
    }
}

void Renderer::onGeometryDestroyed(entt::registry&, entt::entity e) {
    m_entGeom.erase(e);
}

void Renderer::watch(entt::registry& reg) {
    reg.on_destroy<Renderable>().connect<&Renderer::onRenderableDestroyed>(this);
    reg.on_destroy<Texture>().connect<&Renderer::onTextureDestroyed>(this);
    reg.on_destroy<GPUTexture>().connect<&Renderer::onGpuTextureDestroyed>(this);
    reg.on_destroy<Geometry>().connect<&Renderer::onGeometryDestroyed>(this);
    reg.on_destroy<UICanvas>().connect<&Renderer::onUiCanvasDestroyed>(this);
}

void Renderer::onUiCanvasDestroyed(entt::registry&, entt::entity e) {
    m_freeUiTargs.push_back(e);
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

void Renderer::setTexture(int inst, int channel, int texId) {
    static const int kBinding[kTexChannels] = {6, 7, 11, 14, 16};
    InstancedMesh& im = m_insts[inst];
    if (im.tex[channel] == texId)
        return;
    im.tex[channel] = texId;
    const bool hasTex = texId >= 0 && (size_t)texId < m_texs.size() && m_texs[texId].img != VK_NULL_HANDLE;
    const GpuTexture* tp;
    if (hasTex)
        tp = &m_texs[texId];
    else if (channel == 2)
        tp = &m_neutralNrm;
    else
        tp = &m_white;
    const GpuTexture& t = *tp;
    const VkDescriptorImageInfo ii{m_texSampler, t.view, VK_IMAGE_LAYOUT_GENERAL};
    // Rare path: wait for all in-flight frames, then update every slot's sets.
    if (m_app)
        m_app->waitAll();
    WriteDescs w;
    for (int s = 0; s < kRing; ++s) {
        w.image(im.set[s], kBinding[channel], ii);
        w.image(im.setTrans[s], kBinding[channel], ii);
    }
    w.update(m_dev);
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

float Renderer::envIntensity(const entt::registry& reg) const {
    if (m_envEnt != entt::null)
        if (const auto* e = reg.try_get<Environment>(m_envEnt))
            return e->intensity;
    return 1.0f;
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
                for (int c = 0; c < kTexChannels; ++c)
                    setTexture(inst, c, textureFor(slots[c], reg));
            }
        Mat4 model = Mat4(1.0f);
        const bool isSoft = reg.try_get<SoftBodyData>(e) != nullptr;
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
        im.boundR = isSoft ? 1e9f : m_geoms[(size_t)im.geom].boundRadius * scMax;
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
        vkWriteBuffer(m_dev, im.modelMem[m_slot], &mb, sizeof(ModelUbo));
    }
}

namespace {

void setPassId(VkCommandBuffer cmd, VkPipelineLayout pl, float id) {
    vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &id);
}

float halfToFloat(uint16_t h) {
    const uint32_t u = h;
    const uint32_t sign = (u & 0x8000) << 16;
    const uint32_t exp = (u >> 10) & 0x1F;
    const uint32_t mant = u & 0x3FF;
    uint32_t out = sign;
    if (exp > 0 && exp < 31)
        out |= ((exp + 112) << 23) | (mant << 13);
    else if (exp == 31)
        out |= 0x7F << 23;
    float f;
    std::memcpy(&f, &out, 4);
    return f;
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
    for (const auto& im : m_insts) {
        if (!im.visible || im.dead || im.alphaMode == 2 || im.refraction > 0.0f)
            continue;
        drawInstance(cmd, m_pl, m_geoms[im.geom], im.set[m_slot], im.instCount);
    }
    vkCmdEndRenderPass(cmd);
}

void Renderer::renderTransparentPass(VkCommandBuffer cmd, VkApp& app, const V3& camPos) {
    if (!m_hasTrans)
        return;
    const VkExtent2D ext = app.renderExtent();
    VkViewport vpt{0, (float)ext.height, (float)ext.width, -(float)ext.height, 0, 1};
    VkRect2D sc{0, 0, ext.width, ext.height};
    m_dbgReadScene = std::getenv("VKSIM_DBG_SCENE") != nullptr;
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
    for (int i : trans) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          m_insts[i].refraction > 0.0f ? m_pipeBlendCull : m_pipeBlend);
        drawInstance(cmd, m_pl, m_geoms[m_insts[i].geom], m_insts[i].setTrans[m_slot], m_insts[i].instCount);
    }
    vkCmdEndRenderPass(cmd);
}

// The depth copy is a frame step of its own (called from renderSceneBuffers): the SSS blur, the glass refraction
// and the fog passes all read it, and gating it on any one of them leaves the others reading stale depth.
void Renderer::copySceneDepth(VkCommandBuffer cmd, VkApp& app) {
    const VkExtent2D ext = app.renderExtent();
    VkImageCopy ic{};
    ic.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    ic.srcOffset = {0, 0, 0};
    ic.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    ic.dstOffset = {0, 0, 0};
    ic.extent = {(uint32_t)ext.width, (uint32_t)ext.height, 1};
    vkCmdCopyImage(cmd, app.depthImage(), VK_IMAGE_LAYOUT_GENERAL, app.depthCopyImage(), VK_IMAGE_LAYOUT_GENERAL, 1,
                   &ic);
    vkImgBarrier(cmd, app.depthCopyImage(), VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, 1);
}

void Renderer::renderSssBlur(VkCommandBuffer cmd, VkApp& app, const CameraView& cv) {
    const VkExtent2D ext = app.renderExtent();
    if (!m_hasSss)
        return;
    SssPc pc{};
    pc.screenSize[0] = (float)ext.width;
    pc.screenSize[1] = (float)ext.height;
    pc.zNear = cv.zNear;
    pc.zFar = cv.zFar;
    pc.unitSizeH = 2.0f / (cv.tanR - cv.tanL);
    pc.unitSizeV = 2.0f / (cv.tanU - cv.tanD);
    pc.depthScale = m_sssDepthScale;
    pc.depthReject = m_sssDepthReject;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_sss.pipe);
    for (int pass = 0; pass < 2; ++pass) {
        pc.vertical = pass == 1 ? 1.0f : 0.0f;
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_sss.pl, 0, 1, &m_sssSet[pass], 0, nullptr);
        vkCmdPushConstants(cmd, m_sss.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(SssPc), &pc);
        vkCmdDispatch(cmd, (ext.width + 7) / 8, (ext.height + 7) / 8, 1);
        if (pass == 0)
            vkImgBarrier(cmd, app.sceneColorTempImage(), VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT,
                         VK_ACCESS_SHADER_READ_BIT, 1);
    }
}

void Renderer::renderSceneBuffers(VkCommandBuffer cmd, VkApp& app, const float bg[3], const CameraView& cv) {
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

void Renderer::initSss(VkApp& app) {
    const std::vector<VkDescriptorSetLayoutBinding> sssBinds = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT},
        {5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
        {6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
    };
    vkMakeDslPool(m_dev, sssBinds, 2, m_sss.dsl, m_sss.pool);
    m_sss.pl = vkMakePipelineLayoutPC(m_dev, m_sss.dsl, VK_SHADER_STAGE_COMPUTE_BIT, sizeof(SssPc));
    m_sss.pipe = makeComputePipeline(m_dev, sss_blur_spv, sss_blur_spv_len / 4, m_sss.pl);
    VkDescriptorSetLayout sssLayouts[2] = {m_sss.dsl, m_sss.dsl};
    VkDescriptorSetAllocateInfo sa{};
    sa.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    sa.descriptorPool = m_sss.pool;
    sa.descriptorSetCount = 2;
    sa.pSetLayouts = sssLayouts;
    VK(vkAllocateDescriptorSets(m_dev, &sa, m_sssSet));
    vkMakeSamplerEx(m_dev, m_pdev, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, true,
                    (float)app.sceneColorMips(), 1000.0f, m_sceneColorSampler);
    vkMakeSamplerEx(m_dev, m_pdev, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, false,
                    0.0f, 1000.0f, m_depthCopySampler);
    updateSceneSamplers(app);
}

void Renderer::releaseSss() {
    vkFree(m_dev, &m_sss.pool, vkDestroyDescriptorPool);
    vkFree(m_dev, &m_sss.dsl, vkDestroyDescriptorSetLayout);
    vkFree(m_dev, &m_sss.pl, vkDestroyPipelineLayout);
    vkFree(m_dev, &m_sss.pipe, vkDestroyPipeline);
    m_sssSet[0] = m_sssSet[1] = VK_NULL_HANDLE;
    for (VkSampler s : {m_sceneColorSampler, m_depthCopySampler})
        vkFree(m_dev, &s, vkDestroySampler);
    m_sceneColorSampler = m_depthCopySampler = VK_NULL_HANDLE;
}

void Renderer::initFog(VkApp& app) {
    const std::vector<VkDescriptorSetLayoutBinding> injBinds = {
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT},  // the depth copy
        {3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT},          // view UBO (frustum)
        {12, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT}, // point-light shadows
        {13, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT},         // lights
        {17, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT}, // cascaded sun shadow
        {18, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT},         // sun (dir, color, splits)
        {20, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT},          // froxel volume
        {23, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT}, // env irradiance (dome)
    };
    const std::vector<VkDescriptorSetLayoutBinding> upBinds = {
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
        {3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
        {21, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT}, // froxel volume
        {22, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT},          // screen fog target
    };
    makeComputePass(fog_inject_spv, fog_inject_spv_len / 4, injBinds, sizeof(FogPc), m_fogInj, kRing);
    makeComputePass(fog_upsample_spv, fog_upsample_spv_len / 4, upBinds, sizeof(FogPc), m_fogUp, kRing);
    // One set per ring slot: both passes bind the per-slot view/lights/sun UBOs. makeComputePass took slot 0.
    m_fogInjSet[0] = m_fogInj.set;
    m_fogUpSet[0] = m_fogUp.set;
    for (int s = 1; s < kRing; ++s) {
        VkDescriptorSetAllocateInfo sa{};
        sa.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        sa.descriptorPool = m_fogInj.pool;
        sa.descriptorSetCount = 1;
        sa.pSetLayouts = &m_fogInj.dsl;
        VK(vkAllocateDescriptorSets(m_dev, &sa, &m_fogInjSet[s]));
        sa.descriptorPool = m_fogUp.pool;
        sa.pSetLayouts = &m_fogUp.dsl;
        VK(vkAllocateDescriptorSets(m_dev, &sa, &m_fogUpSet[s]));
    }
    vkMakeSamplerEx(m_dev, m_pdev, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, false,
                    0.0f, 1.0f, m_fogVolSampler);
    vkMakeSamplerEx(m_dev, m_pdev, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, false,
                    0.0f, 1.0f, m_fogImgSampler);
    updateSceneSamplers(app); // writes the fog sets alongside the scene ones
}

void Renderer::releaseFog() {
    if (m_app)
        m_app->waitAll(); // in-flight frames may still sample the views and use the sets
    freeFogTargets();
    for (VkSampler s : {m_fogVolSampler, m_fogImgSampler})
        vkFree(m_dev, &s, vkDestroySampler);
    m_fogVolSampler = m_fogImgSampler = VK_NULL_HANDLE;
    for (EnvPass* p : {&m_fogInj, &m_fogUp}) {
        vkFree(m_dev, &p->pool, vkDestroyDescriptorPool);
        vkFree(m_dev, &p->dsl, vkDestroyDescriptorSetLayout);
        vkFree(m_dev, &p->pl, vkDestroyPipelineLayout);
        vkFree(m_dev, &p->pipe, vkDestroyPipeline);
    }
    for (int s = 0; s < kRing; ++s)
        m_fogInjSet[s] = m_fogUpSet[s] = VK_NULL_HANDLE;
}

// Both fog targets live and die together: freeing them clears the views, which is what makes ensureFogTargets
// recreate them (and what tells the tonemap set its bound view is gone).
void Renderer::freeFogTargets() {
    vkFreeImage2D(m_dev, m_fogVol, m_fogVolMem, m_fogVolView);
    vkFreeImage2D(m_dev, m_fogImg, m_fogImgMem, m_fogImgView);
    m_fogVol = m_fogImg = VK_NULL_HANDLE;
    m_fogVolMem = m_fogImgMem = VK_NULL_HANDLE;
    m_fogVolView = m_fogImgView = VK_NULL_HANDLE;
    m_fogGridW = m_fogGridH = m_fogImgW = m_fogImgH = 0;
}

// The froxel grid and its screen target are scene-sized, so they follow renderExtent. Recreated only on a
// change (resize or a fogResolutionScale change), which is rare enough to pay a waitAll for.
void Renderer::ensureFogTargets(VkCommandBuffer cmd, VkApp& app) {
    const VkExtent2D ext = app.renderExtent();
    const int rs = std::clamp((int)std::lroundf(m_fogResScale), 1, 8);
    const uint32_t gw = std::max(1u, (ext.width + (uint32_t)rs - 1) / (uint32_t)rs);
    const uint32_t gh = std::max(1u, (ext.height + (uint32_t)rs - 1) / (uint32_t)rs);
    if (m_fogVolView != VK_NULL_HANDLE && gw == m_fogGridW && gh == m_fogGridH && ext.width == m_fogImgW &&
        ext.height == m_fogImgH)
        return;
    if (m_app)
        m_app->waitAll();
    freeFogTargets();
    const VkImageUsageFlags use = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    vkMakeImage3D(m_dev, m_pdev, gw, gh, kFogSlices, VK_FORMAT_R16G16B16A16_SFLOAT, use, m_fogVol, m_fogVolMem,
                  m_fogVolView);
    vkMakeImage2DFmt(m_dev, m_pdev, ext.width, ext.height, VK_FORMAT_R16G16B16A16_SFLOAT, use, m_fogImg, m_fogImgMem,
                     m_fogImgView);
    m_fogGridW = gw;
    m_fogGridH = gh;
    m_fogImgW = ext.width;
    m_fogImgH = ext.height;
    // Both start UNDEFINED. Park them in SHADER_READ_ONLY, the layout renderFog expects at frame start: each
    // pass flips its target to GENERAL, writes, and flips it back.
    for (VkImage img : {m_fogVol, m_fogImg})
        vkImgBarrier(cmd, img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, VK_ACCESS_SHADER_READ_BIT, 1);
    updateSceneSamplers(app); // the fog sets referenced the views that just went away
}

void Renderer::renderFog(VkCommandBuffer cmd, VkApp& app) {
    ensureFogTargets(cmd, app);
    if (m_fogVolView == VK_NULL_HANDLE || m_fogImgView == VK_NULL_HANDLE)
        return;
    const VkExtent2D ext = app.renderExtent();
    FogPc pc{};
    pc.gridSize[0] = (float)m_fogGridW;
    pc.gridSize[1] = (float)m_fogGridH;
    pc.gridZ = (float)kFogSlices;
    pc.resScale = (float)ext.width / (float)m_fogGridW; // the upsample's UV step per froxel
    pc.density = m_fogDensity;
    pc.albedo[0] = m_fogAlbedo[0];
    pc.albedo[1] = m_fogAlbedo[1];
    pc.albedo[2] = m_fogAlbedo[2];
    pc.g = m_fogG;
    pc.sunMul = m_fogSunMul;
    pc.lightMul = m_fogLightMul;
    pc.frame = float(m_fogFrame++ % 1024u) * 0.75487766f; // golden-ratio offsets: no repeating stipple
    pc.minContrib = 1e-4f;
    pc.ambient = m_fogAmbient;
    vkImgBarrier(cmd, m_fogVol, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT, 1);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_fogInj.pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_fogInj.pl, 0, 1, &m_fogInjSet[m_slot], 0, nullptr);
    vkCmdPushConstants(cmd, m_fogInj.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(FogPc), &pc);
    vkCmdDispatch(cmd, (m_fogGridW + 7) / 8, (m_fogGridH + 7) / 8, 1);
    vkImgBarrier(cmd, m_fogVol, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, 1);
    vkImgBarrier(cmd, m_fogImg, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT, 1);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_fogUp.pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_fogUp.pl, 0, 1, &m_fogUpSet[m_slot], 0, nullptr);
    vkCmdPushConstants(cmd, m_fogUp.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(FogPc), &pc);
    vkCmdDispatch(cmd, (ext.width + 7) / 8, (ext.height + 7) / 8, 1);
    vkImgBarrier(cmd, m_fogImg, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, 1);
}

void Renderer::hdrBarrier(VkCommandBuffer cmd, VkApp& app) {
    vkImgBarrier(cmd, app.hdrImage(), VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_ACCESS_SHADER_READ_BIT, 1, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
}

// ±half-LSB dither step matching the swapchain's quantization (consumed by tonemap.frag).
// Float targets quantize far below visible banding, so no dither there.
static float tonemapLsb(VkFormat f) {
    switch (f) {
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_UNORM:
        return 1.0f / 255.0f;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        return 1.0f / 1023.0f;
    default:
        return 0.0f;
    }
}

void Renderer::writeTonemapUbo(float ox, float oy, float sx, float sy, float lsb) {
    const float tm[8] = {ox, oy, sx, sy, m_exposure, lsb, m_hasFog ? 1.0f : 0.0f, 0.0f};
    vkWriteBuffer(m_dev, m_tmMem[m_slot], tm, 32);
}

void Renderer::drawTonemapRegion(VkCommandBuffer cmd, VkApp& app, uint32_t fb, const VkRect2D& region, bool clear) {
    const VkExtent2D ext = app.extent();
    VkClearValue bcv{};
    VkRenderPassBeginInfo bpb{};
    bpb.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    bpb.renderPass = clear ? app.renderPass() : m_noClearRp;
    bpb.framebuffer = clear ? app.frameBuffer(fb) : m_noClearFbs[fb];
    bpb.renderArea = {{0, 0}, ext};
    bpb.clearValueCount = 1;
    bpb.pClearValues = &bcv;
    vkCmdBeginRenderPass(cmd, &bpb, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport vpt{0, (float)ext.height, (float)ext.width, -(float)ext.height, 0, 1};
    vkCmdSetViewport(cmd, 0, 1, &vpt);
    vkCmdSetScissor(cmd, 0, 1, &region);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_tmPipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_tmPl, 0, 1, &m_tmSet[m_slot], 0, nullptr);
    vkCmdDraw(cmd, 3, 1, 0, 0);
}

void Renderer::writeLights(const entt::registry& reg) {
    LightsUbo u{};
    int n = 0;
    reg.view<WorldTransform, PointLight>().each([&](auto, const WorldTransform& wt, const PointLight& p) {
        if (n >= kMaxLights)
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
        g.shadowFar = p.shadowFar;
        g.shadowNormalBias = p.shadowNormalBias;
        g.biasBase = p.shadowBiasBase;
        g.biasSlope = p.shadowBiasSlope;
        g.searchScale = p.shadowSearchScale;
        g.maxRadius = p.shadowMaxRadius;
    });
    u.count = n;
    vkWriteBuffer(m_dev, m_lightsMem[m_slot], &u, sizeof(LightsUbo));
}

void Renderer::setGeomPosPrev(int geom, VkBuffer buf) {
    if (geom < 0 || geom >= (int)m_geoms.size())
        return;
    m_geoms[(size_t)geom].posPrev = buf;
    // Instances are normally created on first draw (after the soft body is projected); if one already
    // exists, refresh its posPrev binding. Rare path (body spawn): wait for all in-flight frames first.
    VkDescriptorBufferInfo bi{buf, 0, (VkDeviceSize)12 * m_geoms[(size_t)geom].vtxCount};
    if (m_app)
        m_app->waitAll();
    WriteDescs w;
    for (auto& im : m_insts)
        if (im.geom == geom && !im.dead)
            for (int s = 0; s < kRing; ++s) {
                w.buffer(im.set[s], 8, bi, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
                w.buffer(im.setTrans[s], 8, bi, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
            }
    w.update(m_dev);
}

void Renderer::drawInstance(VkCommandBuffer cmd, VkPipelineLayout pl, const GpuMesh& g, VkDescriptorSet set,
                            uint32_t nInstances) {
    if (pl == m_shadowPl) { // the shadow passes share this helper; count them apart from the scene passes
        ++m_cntShadowDraws;
        m_cntShadowInsts += nInstances;
    } else {
        ++m_cntDraws;
        m_cntInsts += nInstances;
    }
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &set, 0, nullptr);
    vkCmdBindIndexBuffer(cmd, g.ibuf, 0, VK_INDEX_TYPE_UINT32);
    vkCmdDrawIndexed(cmd, g.idxCount, nInstances, 0, 0, 0);
}

void Renderer::rebuildTonemapSet(VkApp& app) {
    if (m_app)
        m_app->waitAll(); // pool reset invalidates sets that in-flight frames may still be using
    vkResetDescriptorPool(m_dev, m_tmPool, 0);
    VkDescriptorSet sets[2 * kRing]{};
    const uint32_t n = m_xrReady ? 2 * kRing : (uint32_t)kRing;
    std::vector<VkDescriptorSetLayout> layouts(n, m_tmDsl);
    VkDescriptorSetAllocateInfo sai{};
    sai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    sai.descriptorPool = m_tmPool;
    sai.descriptorSetCount = n;
    sai.pSetLayouts = layouts.data();
    VK(vkAllocateDescriptorSets(m_dev, &sai, sets));
    const VkDescriptorImageInfo ii{app.hdrSampler(), app.hdrView(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    // The fog target is white until the first fog frame creates it; tonemap.frag only samples it when
    // tbo.fogOn is set, which cannot happen before then.
    const bool fogBound = m_fogImgView != VK_NULL_HANDLE && m_fogImgSampler != VK_NULL_HANDLE;
    const VkDescriptorImageInfo fi{fogBound ? m_fogImgSampler : m_texSampler, fogBound ? m_fogImgView : m_white.view,
                                   fogBound ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL};
    WriteDescs w;
    for (int s = 0; s < kRing; ++s) {
        m_tmSet[s] = sets[s];
        w.image(sets[s], 0, ii);
        w.buffer(sets[s], 1, {m_tmUbuf[s], 0, 32});
        w.image(sets[s], 2, fi);
        if (m_xrReady) {
            m_xrSet[s] = sets[kRing + s];
            w.image(sets[kRing + s], 0, ii);
            w.buffer(sets[kRing + s], 1, {m_xrTmUbuf[s], 0, 32});
            w.image(sets[kRing + s], 2, fi);
        }
    }
    w.update(m_dev);
    m_tmSrcView = app.hdrView();
    m_tmFogView = fogBound ? m_fogImgView : VK_NULL_HANDLE;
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
    m_cntDraws = m_cntInsts = m_cntShadowDraws = m_cntShadowInsts = 0;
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
    renderSunCascades(cmd, reg);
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
    if (profOn) {
        prof.draws = m_cntDraws;
        prof.insts = m_cntInsts;
        prof.shadowDraws = m_cntShadowDraws;
        prof.shadowInsts = m_cntShadowInsts;
    }
    const bool dbgHdr = std::getenv("VKSIM_DBG_HDR") != nullptr || std::getenv("VKSIM_DBG_SCENE") != nullptr;
    const bool dbgMips = std::getenv("VKSIM_DBG_MIPS") != nullptr;
    if ((dbgHdr || dbgMips) && m_dbgBuf == VK_NULL_HANDLE) {
        m_dbgSize = (uint64_t)rend.width * rend.height * 32 + (uint64_t)16 * 1024 * 1024;
        vkMakeBuffer(m_dev, m_pdev, m_dbgBuf, m_dbgMem, (VkDeviceSize)m_dbgSize, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     nullptr);
    }
    if (dbgHdr) {
        vkImgBarrier(cmd, m_dbgReadScene ? app.sceneColorImage() : app.hdrImage(), VK_IMAGE_ASPECT_COLOR_BIT,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT, 1, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy bic{};
        bic.bufferOffset = 0;
        bic.bufferImageHeight = 1;
        bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        bic.imageOffset = {0, 0, 0};
        bic.imageExtent = {rend.width, rend.height, 1};
        if (m_dbgReadScene)
            vkCmdCopyImageToBuffer(cmd, app.sceneColorImage(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, m_dbgBuf, 1,
                                   &bic);
        else
            vkCmdCopyImageToBuffer(cmd, app.hdrImage(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, m_dbgBuf, 1, &bic);
    }
    if (dbgMips) {
        for (int slot = 0; slot < 4; ++slot) {
            const bool hdr = slot == 2, dcp = slot == 3;
            const uint32_t mw = rend.width >> ((hdr || dcp) ? 0 : slot);
            const uint32_t mh = rend.height >> ((hdr || dcp) ? 0 : slot);
            VkImage src;
            if (hdr)
                src = app.hdrImage();
            else if (dcp)
                src = app.depthCopyImage();
            else
                src = app.sceneColorImage();
            vkImgBarrier(cmd, src, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                         VK_ACCESS_TRANSFER_READ_BIT, 1, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, hdr ? 0 : (uint32_t)slot);
            VkBufferImageCopy bic{};
            bic.bufferOffset = (uint64_t)slot * rend.width * rend.height * 8;
            bic.bufferImageHeight = 1;
            bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, hdr ? 0 : (uint32_t)slot, 0, 1};
            bic.imageOffset = {0, 0, 0};
            bic.imageExtent = {mw, mh, 1};
            vkCmdCopyImageToBuffer(cmd, src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, m_dbgBuf, 1, &bic);
        }
        if (m_envReady)
            for (uint32_t face = 0; face < 6; ++face) {
                vkImgBarrier(cmd, m_envPre.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                             VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT, 1,
                             VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 6);
                VkBufferImageCopy bic{};
                bic.bufferOffset = (uint64_t)28 * rend.width * rend.height + (uint64_t)face * 256 * 256 * 8;
                bic.bufferImageHeight = 1;
                bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, face, 1};
                bic.imageOffset = {0, 0, 0};
                bic.imageExtent = {256, 256, 1};
                vkCmdCopyImageToBuffer(cmd, m_envPre.img, VK_IMAGE_LAYOUT_GENERAL, m_dbgBuf, 1, &bic);
            }
        if (m_envReady) {
            const size_t eqOff = (size_t)28 * rend.width * rend.height + (size_t)6 * 256 * 256 * 8;
            vkImgBarrier(cmd, m_envEqImg, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                         0, VK_ACCESS_TRANSFER_READ_BIT, 1, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy bic{};
            bic.bufferOffset = eqOff;
            bic.bufferImageHeight = 1;
            bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bic.imageOffset = {0, 0, 0};
            bic.imageExtent = {m_envEqW, m_envEqH, 1};
            vkCmdCopyImageToBuffer(cmd, m_envEqImg, VK_IMAGE_LAYOUT_GENERAL, m_dbgBuf, 1, &bic);
        }
    }
    vkCmdEndRenderPass(cmd);
    // --shot N PATH: after frame N, dump the tonemapped swapchain image to PATH
    const bool shot = m_shotFrame > 0 && ++m_shotSeen == (uint32_t)m_shotFrame;
    const bool skyDump = std::getenv("VKSIM_SKY_DUMP") != nullptr && m_envReady;
    const size_t eqOff = (size_t)app.extent().width * app.extent().height * 4 + 16;
    VkBuffer shotBuf = VK_NULL_HANDLE;
    VkDeviceMemory shotMem = VK_NULL_HANDLE;
    if (shot) {
        vkImgBarrier(cmd, app.image(fb), VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                     VK_ACCESS_TRANSFER_READ_BIT, 1, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT);
        const VkExtent2D se = app.extent();
        size_t shotBytes = (size_t)se.width * se.height * 4 + 16;
        if (skyDump)
            shotBytes += (size_t)m_envEqW * m_envEqH * 16;
        vkMakeBuffer(m_dev, m_pdev, shotBuf, shotMem, shotBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, nullptr);
        VkBufferImageCopy bic{};
        bic.bufferImageHeight = 1;
        bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        bic.imageExtent = {se.width, se.height, 1};
        vkCmdCopyImageToBuffer(cmd, app.image(fb), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shotBuf, 1, &bic);
        vkImgBarrier(cmd, app.image(fb), VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_READ_BIT, 0, 1, VK_PIPELINE_STAGE_TRANSFER_BIT,
                     VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        if (skyDump) {
            vkImgBarrier(cmd, m_envEqImg, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                         0, VK_ACCESS_TRANSFER_READ_BIT, 1, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy ec{};
            ec.bufferOffset = eqOff;
            ec.bufferImageHeight = 1;
            ec.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            ec.imageExtent = {m_envEqW, m_envEqH, 1};
            vkCmdCopyImageToBuffer(cmd, m_envEqImg, VK_IMAGE_LAYOUT_GENERAL, shotBuf, 1, &ec);
        }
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
            std::fprintf(stderr, "DBG SHOT: wrote %s (%ux%u)\n", m_shotPath.c_str(), se.width, se.height);
        if (skyDump) {
            FILE* f = std::fopen("/tmp/env_eq.f32", "wb");
            std::fwrite((const float*)((const uint8_t*)p + eqOff), sizeof(float), (size_t)4 * m_envEqW * m_envEqH, f);
            std::fclose(f);
            std::fprintf(stderr, "DBG SKYDUMP: wrote /tmp/env_eq.f32\n");
        }
        vkDestroyBuffer(m_dev, shotBuf, nullptr);
        vkFreeMemory(m_dev, shotMem, nullptr);
    }
    if (dbgHdr) {
        void* p;
        VK(vkMapMemory(m_dev, m_dbgMem, 0, m_dbgSize, 0, &p));
        const auto* px = (const uint16_t*)p;
        std::fprintf(stderr, "DBG HDR:");
        for (int i = 0; i < 5; ++i) {
            const uint16_t* q = px + (size_t)((int)rend.height / 2 * (int)rend.width + (i * (int)rend.width) / 5) * 4;
            std::fprintf(stderr, " (%.3f %.3f %.3f %.3f)", halfToFloat(q[0]), halfToFloat(q[1]), halfToFloat(q[2]),
                         halfToFloat(q[3]));
        }
        std::fprintf(stderr, "\n");
        vkUnmapMemory(m_dev, m_dbgMem);
    }
    if (dbgMips) {
        static bool dbgMipsDone = false;
        if (dbgMipsDone)
            return;
        dbgMipsDone = true;
        void* p;
        VK(vkMapMemory(m_dev, m_dbgMem, 0, m_dbgSize, 0, &p));
        for (int slot = 0; slot < 4; ++slot) {
            const uint32_t mw = rend.width >> ((slot == 2 || slot == 3) ? 0 : slot);
            const uint32_t mh = rend.height >> ((slot == 2 || slot == 3) ? 0 : slot);
            char fn[64];
            const char* tag;
            if (slot == 0)
                tag = "mip0";
            else if (slot == 1)
                tag = "mip1";
            else if (slot == 2)
                tag = "hdr";
            else
                tag = "depth";
            std::snprintf(fn, sizeof(fn), "/tmp/scene_%s.pgm", tag);
            FILE* f = std::fopen(fn, "wb");
            if (slot == 3) {
                const float* fp = (const float*)p + (size_t)3 * rend.width * rend.height * 2;
                std::fprintf(f, "P5 %u %u 255\n", mw, mh);
                for (uint32_t y = 0; y < mh; ++y)
                    for (uint32_t x = 0; x < mw; ++x) {
                        float v = fp[(size_t)y * mw + x];
                        std::fputc((int)(std::min(1.0f, v) * 255.0f), f);
                    }
            } else {
                const uint16_t* px = (const uint16_t*)p + (size_t)slot * rend.width * rend.height * 4;
                std::fprintf(f, "P6 %u %u 255\n", mw, mh);
                for (uint32_t y = 0; y < mh; ++y)
                    for (uint32_t x = 0; x < mw; ++x) {
                        const uint16_t* q = px + ((size_t)y * mw + x) * 4;
                        for (int c = 0; c < 3; ++c) {
                            float v = halfToFloat(q[c]);
                            v = v > 1.0f ? 1.0f : v;
                            std::fputc((int)(v * 255.0f), f);
                        }
                    }
            }
            std::fclose(f);
            std::fprintf(stderr, "DBG MIP: wrote %s\n", fn);
        }
        if (m_envReady) {
            const uint16_t* cp = (const uint16_t*)p + (size_t)14 * rend.width * rend.height;
            char fn[64];
            std::snprintf(fn, sizeof(fn), "/tmp/env_cube.pgm");
            FILE* f = std::fopen(fn, "wb");
            std::fprintf(f, "P6 768 512 255\n");
            for (uint32_t face = 0; face < 6; ++face) {
                const uint16_t* fp = cp + (size_t)face * 256 * 256 * 4;
                for (uint32_t y = 0; y < 256; ++y)
                    for (uint32_t x = 0; x < 256; ++x) {
                        const uint16_t* q = fp + ((size_t)y * 256 + x) * 4;
                        for (int c = 0; c < 3; ++c) {
                            float v = halfToFloat(q[c]);
                            v = v > 1.0f ? 1.0f : v;
                            std::fputc((int)(v * 255.0f), f);
                        }
                    }
            }
            std::fclose(f);
            std::fprintf(stderr, "DBG MIP: wrote %s\n", fn);
        }
        if (m_envReady) {
            const float* ef = (const float*)p + (size_t)7 * rend.width * rend.height + (size_t)6 * 256 * 256 * 2;
            char fn[64];
            std::snprintf(fn, sizeof(fn), "/tmp/env_eq.pgm");
            FILE* f = std::fopen(fn, "wb");
            std::fprintf(f, "P6 %u %u 255\n", m_envEqW, m_envEqH);
            for (uint32_t y = 0; y < m_envEqH; ++y)
                for (uint32_t x = 0; x < m_envEqW; ++x) {
                    const float* q = ef + ((size_t)y * m_envEqW + x) * 4;
                    for (int c = 0; c < 3; ++c) {
                        float v = q[c];
                        v = v > 1.0f ? 1.0f : v;
                        std::fputc((int)(v * 255.0f), f);
                    }
                }
            std::fclose(f);
            std::fprintf(stderr, "DBG MIP: wrote %s\n", fn);
        }
        vkUnmapMemory(m_dev, m_dbgMem);
    }
}

Mat4 Renderer::eyeVP(const View& v) {
    const Mat4 proj = projFov(v.tanL, v.tanR, v.tanU, v.tanD, 0.1f, 300.0f);
    return proj * poseView(v.pos, v.quat);
}

VkRect2D Renderer::eyeRegion(const View& v, VkExtent2D ext, int eye) {
    const float aspect = (v.tanR - v.tanL) / (v.tanU - v.tanD);
    const uint32_t halfW = ext.width / 2;
    float rw, rh;
    if (aspect > (float)halfW / (float)ext.height) {
        rw = (float)halfW;
        rh = rw / aspect;
    } else {
        rh = (float)ext.height;
        rw = rh * aspect;
    }
    const float ox = (float)eye * (float)halfW + ((float)halfW - rw) * 0.5f;
    const float oy = ((float)ext.height - rh) * 0.5f;
    return {(int)ox, (int)oy, (uint32_t)rw, (uint32_t)rh};
}

void Renderer::ensureNoClearFbs(VkApp& app) {
    const VkExtent2D ext = app.extent();
    if (m_noClearFbs.size() == app.imageCount() && m_noClearExt.width == ext.width && m_noClearExt.height == ext.height)
        return;
    for (auto* fb : m_noClearFbs)
        vkDestroyFramebuffer(m_dev, fb, nullptr);
    m_noClearFbs.clear();
    m_noClearFbs.resize(app.imageCount());
    for (uint32_t i = 0; i < app.imageCount(); ++i) {
        VkImageView att = app.view(i);
        makeFramebuffer(m_dev, m_noClearRp, ext.width, ext.height, &att, 1, m_noClearFbs[i]);
    }
    m_noClearExt = ext;
}

void Renderer::drawVr(VkCommandBuffer cmd, VkApp& app, uint32_t fb, entt::registry& reg, const RenderSettings& rs,
                      entt::entity cam, const uint32_t* xrImg, int nXr) {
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
    // The eye passes below CPU-write per-eye UBOs (view/tonemap) between eyes, so each eye must execute on
    // the queue before the next eye's UBO is written: submit everything from here on blocking (legacy
    // semantics). Pre-draw stages recorded earlier this frame (skin/cloth) go on the queue first.
    app.flushBatch();
    app.setBlocking(true);
    syncEnvironments(app, reg);
    prepBuffers(reg);
    const VkExtent2D rend = app.renderExtent();
    const VkExtent2D ext = app.extent();
    ensureSceneSamplers(app);
    renderShadowCubes(cmd, reg);
    renderSunCascades(cmd, reg);
    ensureNoClearFbs(app);
    for (auto e : reg.view<UICanvas>())
        uiRender(e, cmd);
    const Camera* c = cam != entt::null ? &reg.get<Camera>(cam) : nullptr;
    const int nViews = c ? c->nViews : 0;
    for (int eye = 0; eye < nViews; ++eye) {
        const View& v = c->views[eye];
        CameraView cv;
        cv.viewProj = eyeVP(v);
        cv.view = poseView(v.pos, v.quat);
        cv.pos = v.pos;
        cv.tanL = v.tanL;
        cv.tanR = v.tanR;
        cv.tanU = v.tanU;
        cv.tanD = v.tanD;
        cv.zNear = 0.1f;
        cv.zFar = 300.0f;
        writeViewUbo(cv, envIntensity(reg), rend, rs.sssCurvScale);
        renderSceneBuffers(cmd, app, rs.bgColor, cv);
        hdrBarrier(cmd, app);
        if (app.hdrView() != m_tmSrcView || m_fogImgView != m_tmFogView)
            rebuildTonemapSet(app);
        const VkRect2D r = eyeRegion(v, ext, eye);
        const bool first = eye == 0;
        writeTonemapUbo((float)r.offset.x, (float)r.offset.y, (float)r.extent.width, (float)r.extent.height,
                        tonemapLsb(app.swapchainFormat()));
        drawTonemapRegion(cmd, app, fb, r, first);
        vkCmdEndRenderPass(cmd);
        if (xrImg && eye < nXr)
            drawXrEye(cmd, app, eye, xrImg[eye], cv);
        app.submit(cmd);
        if (eye != nViews - 1)
            cmd = app.beginCommands();
    }
    app.setBlocking(false);
}

void Renderer::initXrTarget(VkApp& app, VkFormat fmt, int nEyes, const std::vector<std::vector<VkImage>>& images,
                            const VkExtent2D* exts) {
    m_xrFmt = fmt;
    VkAttachmentDescription att{};
    att.format = fmt;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_GENERAL;
    m_xrRp = makeSimpleRenderPass(m_dev, att);
    m_xrPipe = makeGraphicsPipeline(m_dev, m_xrRp, tonemap_vert_spv, tonemap_vert_spv_len / 4, tonemap_frag_spv,
                                    tonemap_frag_spv_len / 4, m_tmPl, false);
    for (int s = 0; s < kRing; ++s)
        vkMakeBuffer(m_dev, m_pdev, m_xrTmUbuf[s], m_xrTmMem[s], 32, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, nullptr);
    m_xrViews.resize(nEyes);
    m_xrFbs.resize(nEyes);
    for (int i = 0; i < nEyes; ++i) {
        m_xrExt[i] = exts[i];
        m_xrViews[i].resize(images[i].size());
        m_xrFbs[i].resize(images[i].size());
        for (size_t k = 0; k < images[i].size(); ++k) {
            m_xrViews[i][k] = makeImageView(m_dev, images[i][k], fmt);
            makeFramebuffer(m_dev, m_xrRp, exts[i].width, exts[i].height, &m_xrViews[i][k], 1, m_xrFbs[i][k]);
        }
    }
    m_xrReady = true;
    rebuildTonemapSet(app);
}

void Renderer::drawXrEye(VkCommandBuffer cmd, VkApp& app, int eye, uint32_t imgIdx, const CameraView&) {
    if (!m_xrReady)
        return;
    if (app.hdrView() != m_tmSrcView || m_fogImgView != m_tmFogView)
        rebuildTonemapSet(app);
    const uint32_t w = m_xrExt[eye].width, h = m_xrExt[eye].height;
    const float tm[8] = {0.0f, 0.0f, (float)w, (float)h, m_exposure, 0.0f, m_hasFog ? 1.0f : 0.0f, 0.0f};
    vkWriteBuffer(m_dev, m_xrTmMem[m_slot], tm, 32);
    VkClearValue clr[1]{};
    clr[0].color = {0.0f, 0.0f, 0.0f, 1.0f};
    VkRenderPassBeginInfo rpb{};
    rpb.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpb.renderPass = m_xrRp;
    rpb.framebuffer = m_xrFbs[eye][imgIdx];
    rpb.renderArea = {{0, 0}, {w, h}};
    rpb.clearValueCount = 1;
    rpb.pClearValues = clr;
    vkCmdBeginRenderPass(cmd, &rpb, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport vp{0, (float)h, (float)w, -(float)h, 0, 1};
    VkRect2D sc{0, 0, w, h};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &sc);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_xrPipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_tmPl, 0, 1, &m_xrSet[m_slot], 0, nullptr);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(cmd);
}

void Renderer::releaseEnv() {
    if (!m_envReady)
        return;
    // Pointers, not an initializer_list of values: the list would copy, and nulling a copy leaves the real handle
    // to be destroyed twice on the next rebuild. m_pcSky only exists for a procedural sky.
    EnvPass* passes[] = {&m_pcCube, &m_pcPref, &m_pcIrr, &m_pcSky};
    for (EnvPass* p : passes) {
        if (p->pool)
            vkDestroyDescriptorPool(m_dev, p->pool, nullptr);
        if (p->dsl)
            vkDestroyDescriptorSetLayout(m_dev, p->dsl, nullptr);
        if (p->pl)
            vkDestroyPipelineLayout(m_dev, p->pl, nullptr);
        if (p->pipe)
            vkDestroyPipeline(m_dev, p->pipe, nullptr);
        *p = {};
    }
    vkFreeImage2D(m_dev, m_envPre.img, m_envPre.mem, m_envPre.view);
    vkFreeImage2D(m_dev, m_envIrr.img, m_envIrr.mem, m_envIrr.view);
    for (VkImageView v : m_envPreMips)
        vkDestroyImageView(m_dev, v, nullptr);
    vkFree(m_dev, &m_envIrrArr, vkDestroyImageView);
    vkFree(m_dev, &m_eqSampler, vkDestroySampler);
    vkFree(m_dev, &m_cubeSampler, vkDestroySampler);
    m_envReady = false;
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
