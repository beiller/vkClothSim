#include "vk/renderer.hpp"
#include "vk/renderer_shared.hpp"

#include "assets.hpp"
#include "ecs.hpp"
#include "ui.hpp"
#include "util.hpp"
#include "vk/ubos.hpp"
#include "vk/vkapp.hpp"
#include "vk/vkutil.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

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


void Renderer::onUiCanvasDestroyed(entt::registry&, entt::entity e) {
    m_freeUiTargs.push_back(e);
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

