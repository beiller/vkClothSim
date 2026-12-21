#pragma once
#include <vulkan/vulkan.h>

#include "components.hpp"
#include "gpu_sim/gpuverts.hpp"
#include "math.hpp"
#include "mesh.hpp"
#include "vk/ubos.hpp"
#include "xr/xr_frame.hpp"
#include <entt/entt.hpp>
#include <functional>
#include <imgui.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class VkApp;

struct CameraView {
    Mat4 viewProj;
    Mat4 view;
    V3 pos;
    float tanL, tanR, tanU, tanD;
    float zNear, zFar;
};

class Renderer {
public:
    static constexpr int kMaxLights = ::kMaxLights;
    static constexpr int kPoolChunk = 64;

    void init(VkApp& app, int nInstances, const Mat4& viewProj);
    GpuMeshRef requestVerts(const entt::registry& reg, const Mesh& mesh, entt::entity keyEnt);
    // existing GPU vertices for an entity (slot < 0 when it has none); unlike requestVerts this never creates
    GpuMeshRef vertsFor(entt::entity keyEnt);
    int addMesh(const Mesh& mesh);
    int instFor(entt::entity e, entt::entity geomEnt, const entt::registry& reg);
    int instOf(entt::entity e) const;
    int textureId(entt::entity e) const;
    int textureFor(entt::entity e, entt::registry& reg);
    entt::entity resolveTex(entt::registry& reg, entt::entity e);
    void syncEnvironments(VkApp& app, entt::registry& reg);
    void addGpuTexture(entt::entity e, const void* data, uint32_t w, uint32_t h, TexelFormat fmt, float lumCap = 0.0f,
                       const std::vector<std::vector<uint8_t>>* cpuMips = nullptr);
    VkImage gpuTextureImage(entt::entity e) const {
        const auto it = m_entTex.find(e);
        return (it != m_entTex.end() && it->second < (int)m_texs.size() && m_texs[it->second].img != VK_NULL_HANDLE)
                   ? m_texs[it->second].img
                   : VK_NULL_HANDLE;
    }
    void makeGpuTexture(entt::entity e, uint32_t w, uint32_t h);
    entt::entity uploadTexture(entt::registry& reg, entt::entity texEnt);
    void uiEnsureTarget(const entt::registry& reg, entt::entity canvas);
    VkRenderPass uiTargetPass(entt::entity canvas) const {
        const auto it = m_uiTargs.find(canvas);
        return it != m_uiTargs.end() ? it->second.rp : VK_NULL_HANDLE;
    }
    VkFramebuffer uiTargetFb(entt::entity canvas) const {
        const auto it = m_uiTargs.find(canvas);
        return it != m_uiTargs.end() ? it->second.fb : VK_NULL_HANDLE;
    }
    void watch(entt::registry& reg);
    void flushFrees();
    void reset();
    void buildEnvironment(VkApp& app, entt::entity envEnt, entt::entity eqTex);
    float envIntensity(const entt::registry& reg) const;
    void setViewProj(const CameraView& cv);
    // Soft-body render interpolation (FRAME_PACING.md): publish a body's posPrev buffer to its geometry
    // (binding 8; non-soft meshes bind pos itself and the vertex shader skips the mix).
    void setGeomPosPrev(int geom, VkBuffer buf);
    // Per-frame alpha = accumulator/tick: how far between the last two tick states to render.
    void setInterpAlpha(float a) { m_interpAlpha = a; }
    // Async ring slot for this frame (GraphicsServer::beginFrame). All per-frame UBO writes and descriptor-set
    // updates below target m_slot; that slot's fence was waited on at frame start, so nothing in flight reads it.
    void setSlot(int s) { m_slot = s; }
    void shutdown();
    void draw(VkCommandBuffer cmd, VkApp& app, uint32_t fb, entt::registry& reg, const RenderSettings& rs);

    void initXrTarget(VkApp& app, VkFormat fmt, int nEyes, const std::vector<std::vector<VkImage>>& images,
                      const VkExtent2D* exts);
    void drawVr(VkCommandBuffer cmd, VkApp& app, uint32_t fb, entt::registry& reg, const RenderSettings& rs,
                entt::entity cam, const uint32_t* xrImg, int nXr);

    struct ProfMs {
        // rec* are CPU command-recording times (stopwatches around the recording calls). The GPU-side numbers are
        // in VkApp::gpu, from timestamp queries. draws/insts/shadowDraws/shadowInsts are the last drawn frame's
        // counts: scene passes and shadow passes separately.
        float recUi = 0.0f, recShadow = 0.0f, recScene = 0.0f, recTonemap = 0.0f;
        int draws = 0, insts = 0, shadowDraws = 0, shadowInsts = 0;
        void reset() { recUi = recShadow = recScene = recTonemap = 0.0f; }
    };
    ProfMs prof;
    bool profOn = false;
    void setShot(int frame, const std::string& path) {
        m_shotFrame = frame;
        m_shotPath = path;
    }

private:
    int m_shotFrame = -1;
    uint32_t m_shotSeen = 0;
    std::string m_shotPath;
    struct DrawStats { // this frame's scene/shadow-pass draws and instances
        int draws = 0, insts = 0, shadowDraws = 0, shadowInsts = 0;
    } m_stats;
    void releaseUi();
    void freeUiTarget(entt::entity e);
    void onUiCanvasDestroyed(entt::registry&, entt::entity e);
    void drawXrEye(VkCommandBuffer cmd, VkApp& app, int eye, uint32_t imgIdx, const CameraView& cv);
    struct GpuMesh {
        VkBuffer pos = VK_NULL_HANDLE, nrm = VK_NULL_HANDLE, uv = VK_NULL_HANDLE;
        VkBuffer posPrev = VK_NULL_HANDLE; // soft bodies only: previous tick's positions (render interpolation)
        VkDeviceMemory posMem = VK_NULL_HANDLE, nrmMem = VK_NULL_HANDLE, uvMem = VK_NULL_HANDLE;
        VkBuffer ibuf = VK_NULL_HANDLE;
        VkDeviceMemory ibmem = VK_NULL_HANDLE;
        uint32_t idxCount = 0;
        uint32_t vtxCount = 0;
        bool animated = false;
        float boundRadius = 0.0f; // furthest vertex from the mesh origin: shadow culling's caster sphere
    };

    struct GpuTexture {
        VkImage img = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        uint32_t w = 0, h = 0;
        // HDR textures only: the radiance an IBL cube may hold without overflowing half float (0 = no cap)
        float lumCap = 0.0f;
    };

    // Async pipeline ring depth (FRAME_PACING.md phase 6) — must match VkApp::kSlots. Per-frame CPU-written
    // GPU memory gets one copy per slot; each slot's descriptor sets are created once and never updated while
    // in flight (per-frame updates touch only the current slot, whose fence was waited on at frame start).
    static constexpr int kRing = 3;

    struct InstanceChunk {
        uint32_t first = 0;
        uint32_t count = 0;
        V3 center{};
        float radius = 0.0f;
    };

    struct InstancedMesh {
        int geom = -1;
        bool dead = false;
        VkBuffer modelUbuf[kRing] = {};
        VkDeviceMemory modelMem[kRing] = {};
        // Per-instance model matrices (std430 mat4 array, binding 19). A plain renderable is one instance holding its
        // own world transform, so every draw goes through this buffer and gl_InstanceIndex needs no special case.
        VkBuffer instBuf[kRing] = {};
        VkDeviceMemory instMem[kRing] = {};
        uint32_t instCount = 1;                // instances to draw this frame
        uint32_t instCap = 1;                  // mat4 slots allocated in instBuf
        uint32_t poseVer = 0;                  // bumped whenever the CPU-side poses or the group transform change
        int32_t slotVer[kRing] = {-1, -1, -1}; // poseVer each ring slot's instBuf was last written with
        uint64_t lastRevision = 0;
        Mat4 lastGroup{1.0f};                  // the group world transform those poses were composed against
        bool staged = false;                   // stage holds a first upload yet
        bool usesInstancePoses = false;
        bool uniformScale = false;
        std::vector<Mat4> stage;               // scratch: world-composed matrices, one per instance
        std::vector<InstanceChunk> chunks;
        std::vector<uint32_t> order;
        VkDescriptorSet set[kRing] = {};
        VkDescriptorSet setTrans[kRing] = {};
        int tex[5] = {-2, -2, -2, -2, -2};
        int alphaMode = 0;
        float refraction = 0.0f;
        bool visible = true;
        bool noCull = false;
        V3 wpos{};
        float boundR = 0.0f; // caster sphere radius in world units; only valid for single-instance items
    };

    struct EnvPass {
        VkPipeline pipe = VK_NULL_HANDLE;
        VkPipelineLayout pl = VK_NULL_HANDLE;
        VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
    };

    void drawInstance(VkCommandBuffer cmd, VkPipelineLayout pl, const GpuMesh& g, VkDescriptorSet set,
                      uint32_t nInstances, uint32_t firstInstance = 0, bool bindResources = true);
    template <typename Cull>
    void drawVisibleInstances(VkCommandBuffer cmd, VkPipelineLayout pl, InstancedMesh& im, VkDescriptorSet set,
                              Cull&& cull) {
        const GpuMesh& g = m_geoms[(size_t)im.geom];
        if (im.noCull || im.chunks.empty()) {
            drawInstance(cmd, pl, g, set, im.instCount);
            return;
        }
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &set, 0, nullptr);
        vkCmdBindIndexBuffer(cmd, g.ibuf, 0, VK_INDEX_TYPE_UINT32);
        uint32_t first = 0, count = 0;
        auto flush = [&]() {
            if (count == 0)
                return;
            drawInstance(cmd, pl, g, set, count, first, false);
            count = 0;
        };
        // Chunks are contiguous; coalesce adjacent visible ranges so finer culling does not inflate draw count.
        for (const InstanceChunk& chunk : im.chunks) {
            const bool visible = cull(chunk.center, chunk.radius);
            if (visible && (count == 0 || chunk.first == first + count)) {
                if (count == 0)
                    first = chunk.first;
                count += chunk.count;
            } else {
                flush();
                if (visible) {
                    first = chunk.first;
                    count = chunk.count;
                }
            }
        }
        flush();
    }
    // Shadow passes share one caster loop; the predicate decides whether a bounds sphere is in view.
    template <typename Cull> void drawShadowCasters(VkCommandBuffer cmd, const entt::registry& reg, Cull&& cull);
    int allocInstance(int geom);
    // Compose this draw item's instance matrices (group world transform x each Instances pose; one identity-ish
    // matrix when the entity has no Instances) and upload them to the current ring slot. Cheap when nothing changed:
    // the internal pose revision and group transform are compared, and each ring slot remembers its own version.
    static void rebuildInstanceChunks(InstancedMesh& im, float meshRadius);
    void uploadInstanceMatrices(InstancedMesh& im);
    void writeInstances(int inst, const Mat4& groupWorld, const Instances* insts);
    void queueFreeInst(int inst);
    int geomFor(entt::entity g, const entt::registry& reg);
    void onRenderableDestroyed(entt::registry&, entt::entity e);
    void invalidateInstances(entt::registry&, entt::entity e);
    void onTextureDestroyed(entt::registry&, entt::entity e);
    void onGpuTextureDestroyed(entt::registry&, entt::entity e);
    void onGeometryDestroyed(entt::registry&, entt::entity e);
    void rebuildTonemapSet(VkApp& app);
    void releaseEnv();
    void updateFrustum(const CameraView& cv);
    bool sphereInFrustum(const V3& center, float radius) const;
    void writeViewUbo(const CameraView& cv, float envIntensity, VkExtent2D ext, float sssCurvScale);
    void writeLights(const entt::registry& reg);
    void prepBuffers(entt::registry& reg);
    void renderSceneBuffers(VkCommandBuffer cmd, VkApp& app, const float bg[3], const CameraView& cv);
    void renderOpaquePass(VkCommandBuffer cmd, VkApp& app, const float bg[3]);
    void renderTransparentPass(VkCommandBuffer cmd, VkApp& app, const V3& camPos);
    void renderSssBlur(VkCommandBuffer cmd, VkApp& app, const CameraView& cv);
    void setTexture(int inst, int channel, int texId);
    void updateSceneSamplers(VkApp& app);
    void ensureSceneSamplers(VkApp& app);
    static void hdrBarrier(VkCommandBuffer cmd, VkApp& app);
    void initSss(VkApp& app);
    void releaseSss();
    // Volumetric fog. The depth copy is shared with the SSS/glass passes, so it is a frame step of its own
    // (copySceneDepth) rather than something buried inside renderSssBlur's glass/SSS gate.
    static constexpr int kFogSlices = 64;
    void copySceneDepth(VkCommandBuffer cmd, VkApp& app);
    void initFog(VkApp& app);
    void releaseFog();
    void ensureFogTargets(VkCommandBuffer cmd, VkApp& app);
    void freeFogTargets();
    void renderFog(VkCommandBuffer cmd, VkApp& app);
    void writeTonemapUbo(float ox, float oy, float sx, float sy, float lsb);
    void drawTonemapRegion(VkCommandBuffer cmd, VkApp& app, uint32_t fb, const VkRect2D& region, bool clear);
    static float tonemapLsb(VkFormat f);
    void ensureNoClearFbs(VkApp& app);
    static Mat4 eyeVP(const View& v);
    static VkRect2D eyeRegion(const View& v, VkExtent2D ext, int eye);
    void initShadow(VkApp& app);
    void renderShadowCubes(VkCommandBuffer cmd, const entt::registry& reg);
    void initSunShadow();
    void renderSunCascades(VkCommandBuffer cmd, const entt::registry& reg, const CameraView& camera);
    void makeComputePass(const void* spv, uint32_t len, const std::vector<VkDescriptorSetLayoutBinding>& binds,
                         uint32_t pcSize, EnvPass& out, uint32_t maxSets = 1);
    void writeEnvSet(VkDescriptorSet set);

    // Sky. The procedural path renders an equirect and then hands it to the same cube/irradiance chain an HDRI
    // goes through, so background, reflections, irradiance and fog in-scatter all read one image.
    static constexpr uint32_t kSkyEqW = 1024, kSkyEqH = 512;
    void initSky(VkApp& app);
    void releaseSky();
    void buildEnvCubes(VkApp& app);
    void buildProceduralSky(VkApp& app, entt::entity envEnt, const Sky& sky, const SunLight& sun);
    void writeSkySets();
    void drawSky(VkCommandBuffer cmd);
    static uint32_t skySignature(const Sky& sky, const SunLight& sun);

    struct UiTarget {
        VkRenderPass rp = VK_NULL_HANDLE;
        VkFramebuffer fb = VK_NULL_HANDLE;
    };

    VkDevice m_dev = VK_NULL_HANDLE;
    VkPhysicalDevice m_pdev = VK_NULL_HANDLE;
    VkRenderPass m_rp = VK_NULL_HANDLE;
    VkApp* m_app = nullptr; // for waitAll() on rare all-slot descriptor updates / buffer frees

    VkBuffer m_vpUbuf[kRing] = {};
    VkDeviceMemory m_vpMem[kRing] = {};
    VkDescriptorSetLayout m_dsl = VK_NULL_HANDLE;
    std::vector<VkDescriptorPool> m_meshPools;
    int m_poolCap = 0, m_poolUsed = 0;
    VkPipelineLayout m_pl = VK_NULL_HANDLE;
    VkPipeline m_pipe = VK_NULL_HANDLE;
    VkPipeline m_pipeBlend = VK_NULL_HANDLE;
    VkPipeline m_pipeBlendCull = VK_NULL_HANDLE;

    VkDescriptorSetLayout m_tmDsl = VK_NULL_HANDLE;
    VkDescriptorPool m_tmPool = VK_NULL_HANDLE;
    VkDescriptorSet m_tmSet[kRing] = {};
    VkPipelineLayout m_tmPl = VK_NULL_HANDLE;
    VkPipeline m_tmPipe = VK_NULL_HANDLE;
    VkBuffer m_tmUbuf[kRing] = {};
    VkDeviceMemory m_tmMem[kRing] = {};
    VkImageView m_tmSrcView = VK_NULL_HANDLE;
    VkImageView m_tmFogView = VK_NULL_HANDLE; // the fog target bound into the tonemap sets (recreated on resize)

    static constexpr int kTexChannels = 5;

    std::vector<GpuMesh> m_geoms;
    std::vector<InstancedMesh> m_insts;
    std::vector<GpuTexture> m_texs;
    std::unordered_map<entt::entity, int> m_entInst;
    std::unordered_map<entt::entity, int> m_entTex;
    std::unordered_map<entt::entity, entt::entity> m_texResolve;
    std::unordered_map<entt::entity, int> m_entGeom;
    std::unordered_set<entt::entity> m_geomWarned, m_texWarned;
    std::vector<int> m_freeInst, m_freeTex;
    std::unordered_map<entt::entity, UiTarget> m_uiTargs;
    std::vector<entt::entity> m_freeUiTargs;
    GpuTexture m_white;
    GpuTexture m_neutralNrm;
    VkSampler m_texSampler = VK_NULL_HANDLE;

    GpuTexture m_envPre, m_envIrr;
    VkImage m_envEqImg = VK_NULL_HANDLE;
    VkImageView m_envEqView = VK_NULL_HANDLE; // not owned: the HDRI's own view, or m_skyEq's
    float m_envEqLumCap = 0.0f;               // half-float overflow cap of that equirect (0 = none)
    entt::entity m_envEnt = entt::null;
    entt::entity m_envEqEnt = entt::null;
    uint32_t m_envEqW = 0, m_envEqH = 0;
    std::vector<VkImageView> m_envPreMips;
    VkImageView m_envIrrArr = VK_NULL_HANDLE;
    VkSampler m_eqSampler = VK_NULL_HANDLE, m_cubeSampler = VK_NULL_HANDLE;
    EnvPass m_pcCube, m_pcPref, m_pcIrr;
    VkDescriptorImageInfo m_envSpecInfo{}, m_envIrrInfo{};
    bool m_envReady = false;

    // Sky background + procedural equirect (see the sky methods above)
    VkPipeline m_skyPipe = VK_NULL_HANDLE;
    VkPipelineLayout m_skyPl = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_skyDsl = VK_NULL_HANDLE;
    VkDescriptorPool m_skyPool = VK_NULL_HANDLE;
    VkDescriptorSet m_skySet[kRing] = {};
    GpuTexture m_skyEq;
    EnvPass m_pcSky;
    SkyPc m_skyPc{};
    SkyBgPc m_skyBg{}; // refreshed every frame: the analytic disc follows the sun between rebuilds
    uint32_t m_skySig = 0;
    int m_skyMode = 0, m_skyModeApplied = 0; // mode this frame / mode the built cubes came from
    bool m_skyProcedural = false;

    CameraView m_camView{};
    V3 m_frustumNormal[6]{};
    float m_frustumDistance[6]{};
    float m_exposure = 1.0f;
    float m_interpAlpha = 1.0f; // soft-body prev→curr mix (1 = latest tick state)
    int m_slot = 0;             // current async ring slot (setSlot from GraphicsServer::beginFrame)
    VkBuffer m_lightsUbuf[kRing] = {};
    VkDeviceMemory m_lightsMem[kRing] = {};

    EnvPass m_sss;
    VkDescriptorSet m_sssSet[2] = {};
    float m_sssDepthScale = 0.01f;
    float m_sssDepthReject = 2.0f;
    VkSampler m_sceneColorSampler = VK_NULL_HANDLE;
    VkSampler m_depthCopySampler = VK_NULL_HANDLE;
    VkImageView m_sssSceneView = VK_NULL_HANDLE;
    VkImageView m_sssTempView = VK_NULL_HANDLE;
    VkImageView m_sssDepthView = VK_NULL_HANDLE;
    VkImageView m_sssDepthCopyView = VK_NULL_HANDLE;
    VkImageView m_sssDiffuseView = VK_NULL_HANDLE;
    VkImageView m_sssWeightView = VK_NULL_HANDLE;
    VkImageView m_sssPostView = VK_NULL_HANDLE;
    bool m_hasSss = false;
    bool m_hasGlass = false;
    bool m_hasTrans = false;
    // Volumetric fog: the froxel volume (prefix-integrated in-scatter + transmittance) and its full-res
    // upsample target, both recreated with the scene buffers. Samplers are created once.
    EnvPass m_fogInj, m_fogUp;
    VkDescriptorSet m_fogInjSet[kRing] = {}, m_fogUpSet[kRing] = {};
    VkImage m_fogVol = VK_NULL_HANDLE, m_fogImg = VK_NULL_HANDLE;
    VkDeviceMemory m_fogVolMem = VK_NULL_HANDLE, m_fogImgMem = VK_NULL_HANDLE;
    VkImageView m_fogVolView = VK_NULL_HANDLE, m_fogImgView = VK_NULL_HANDLE;
    VkSampler m_fogVolSampler = VK_NULL_HANDLE, m_fogImgSampler = VK_NULL_HANDLE;
    uint32_t m_fogGridW = 0, m_fogGridH = 0, m_fogImgW = 0, m_fogImgH = 0;
    float m_fogDensity = 0.02f, m_fogG = 0.3f, m_fogResScale = 2.0f, m_fogSunMul = 1.0f, m_fogLightMul = 1.0f;
    float m_fogAmbient = 1.0f;
    float m_fogAlbedo[3] = {0.80f, 0.85f, 0.90f};
    bool m_hasFog = false;
    uint32_t m_fogFrame = 0;
    bool m_samplersDirty = true;
    VkImageView m_hdrView = VK_NULL_HANDLE;
    bool m_hdrFirst = true;

    VkRenderPass m_noClearRp = VK_NULL_HANDLE;
    std::vector<VkFramebuffer> m_noClearFbs;
    VkExtent2D m_noClearExt{};
    bool m_xrReady = false;
    VkFormat m_xrFmt = VK_FORMAT_UNDEFINED;
    VkRenderPass m_xrRp = VK_NULL_HANDLE;
    VkPipeline m_xrPipe = VK_NULL_HANDLE;
    VkBuffer m_xrTmUbuf[kRing] = {};
    VkDeviceMemory m_xrTmMem[kRing] = {};
    VkDescriptorSet m_xrSet[kRing] = {};
    std::vector<std::vector<VkImageView>> m_xrViews;
    std::vector<std::vector<VkFramebuffer>> m_xrFbs;
    VkExtent2D m_xrExt[2]{};
    VkImage m_shadowCube = VK_NULL_HANDLE, m_shadowDepth = VK_NULL_HANDLE;
    VkDeviceMemory m_shadowCubeMem = VK_NULL_HANDLE, m_shadowDepthMem = VK_NULL_HANDLE;
    VkImageView m_shadowSampleView = VK_NULL_HANDLE;
    VkImageView m_shadowColorFace[kMaxLights * 6] = {};
    VkImageView m_shadowDepthFace[6] = {};
    VkFramebuffer m_shadowFb[kMaxLights * 6] = {};
    VkRenderPass m_shadowRp = VK_NULL_HANDLE;
    VkPipeline m_shadowPipe = VK_NULL_HANDLE;
    VkPipelineLayout m_shadowPl = VK_NULL_HANDLE;
    VkSampler m_shadowSampler = VK_NULL_HANDLE;
    VkDescriptorImageInfo m_shadowInfo{};
    uint32_t m_shadowSize = 256;
    float m_shadowRange = 30.0f;

    VkImage m_sunShadow = VK_NULL_HANDLE, m_sunDepth = VK_NULL_HANDLE;
    VkDeviceMemory m_sunShadowMem = VK_NULL_HANDLE, m_sunDepthMem = VK_NULL_HANDLE;
    VkImageView m_sunSampleView = VK_NULL_HANDLE;
    VkImageView m_sunLayer[kSunCascades] = {};
    VkImageView m_sunDepthLayer[kSunCascades] = {};
    VkFramebuffer m_sunFb[kSunCascades] = {};
    VkPipeline m_sunPipe = VK_NULL_HANDLE;
    VkSampler m_sunShadowSampler = VK_NULL_HANDLE;
    VkDescriptorImageInfo m_sunShadowInfo{};
    VkBuffer m_sunUbuf[kRing] = {};
    VkDeviceMemory m_sunMem[kRing] = {};
    uint32_t m_sunShadowSize = 2048;
};
