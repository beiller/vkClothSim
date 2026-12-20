#include "env_cube_spv.hpp"
#include "env_irradiance_spv.hpp"
#include "env_prefilter_spv.hpp"
#include "sky_bg_frag_spv.hpp"
#include "sky_bg_vert_spv.hpp"
#include "sky_equirect_spv.hpp"
#include "vk/renderer.hpp"
#include "vk/vkapp.hpp"
#include "vk/vkutil.hpp"
#include <cstring>

void Renderer::makeComputePass(const void* spv, uint32_t len, const std::vector<VkDescriptorSetLayoutBinding>& binds,
                               uint32_t pcSize, EnvPass& out, uint32_t maxSets) {
    vkMakeDslPool(m_dev, binds, maxSets, out.dsl, out.pool);
    out.pl = pcSize > 0 ? vkMakePipelineLayoutPC(m_dev, out.dsl, VK_SHADER_STAGE_COMPUTE_BIT, pcSize)
                        : vkMakePipelineLayout(m_dev, out.dsl);
    out.pipe = makeComputePipeline(m_dev, spv, len, out.pl);
    VkDescriptorSetAllocateInfo sa{};
    sa.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    sa.descriptorPool = out.pool;
    sa.descriptorSetCount = 1;
    sa.pSetLayouts = &out.dsl;
    VK(vkAllocateDescriptorSets(m_dev, &sa, &out.set));
}

void Renderer::writeEnvSet(VkDescriptorSet set) {
    WriteDescs w;
    w.image(set, 9, m_envSpecInfo);
    w.image(set, 10, m_envIrrInfo);
    w.update(m_dev);
}

namespace {
// FNV over the raw bits of a float: two identical parameter sets must produce an identical signature, and any
// change - however small - must produce a different one, because it gates a rebuild.
void mixFloat(uint32_t& h, float v) {
    uint32_t u;
    std::memcpy(&u, &v, 4);
    h = (h ^ u) * 16777619u;
}
} // namespace

// Sky.luminance is deliberately absent: it is the background pass's exposure, a push constant, and changing it
// must not cost an environment rebuild.
uint32_t Renderer::skySignature(const Sky& sky, const SunLight& sun) {
    uint32_t h = 2166136261u;
    mixFloat(h, sky.turbidity);
    mixFloat(h, sky.groundAlbedo);
    mixFloat(h, sky.haze);
    mixFloat(h, sky.sunDisc);
    mixFloat(h, sky.starMul);
    mixFloat(h, sun.dir.x);
    mixFloat(h, sun.dir.y);
    mixFloat(h, sun.dir.z);
    mixFloat(h, sun.color.x * sun.intensity);
    mixFloat(h, sun.color.y * sun.intensity);
    mixFloat(h, sun.color.z * sun.intensity);
    mixFloat(h, sun.angularRadius);
    return h;
}

void Renderer::buildProceduralSky(VkApp& app, entt::entity envEnt, const Sky& sky, const SunLight& sun) {
    m_envEnt = envEnt; // envIntensity() reads the Environment off this entity
    if (m_skyEq.img == VK_NULL_HANDLE)
        vkMakeImage2DFmt(m_dev, m_pdev, kSkyEqW, kSkyEqH, VK_FORMAT_R16G16B16A16_SFLOAT,
                         VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, m_skyEq.img, m_skyEq.mem,
                         m_skyEq.view);
    m_skyPc = {};
    std::memcpy(m_skyPc.sunDir, &sun.dir, 12);
    m_skyPc.turbidity = sky.turbidity;
    const V3 tint = sun.color * sun.intensity;
    std::memcpy(m_skyPc.sunColor, &tint, 12);
    m_skyPc.angularRadius = sun.angularRadius;
    m_skyPc.groundAlbedo = sky.groundAlbedo;
    m_skyPc.haze = sky.haze;
    m_skyPc.sunDiscMul = sky.sunDisc;
    m_skyPc.starMul = sky.starMul;
    m_skyPc.eqW = (int)kSkyEqW;
    m_skyPc.eqH = (int)kSkyEqH;

    m_envEqImg = m_skyEq.img;
    m_envEqView = m_skyEq.view;
    m_envEqW = kSkyEqW;
    m_envEqH = kSkyEqH;
    m_envEqLumCap = 0.0f; // the shader's own ceiling keeps every texel inside half float
    buildEnvCubes(app);
    m_envEqEnt = entt::null;
    m_skyModeApplied = m_skyMode;
}

void Renderer::buildEnvironment(VkApp& app, entt::entity envEnt, entt::entity eqTex) {
    m_envEnt = envEnt;
    if (!m_skyProcedural && m_envReady && m_envEqEnt == eqTex)
        return;
    releaseEnv();
    if (eqTex == entt::null) {
        m_skyModeApplied = m_skyMode;
        return;
    }
    const int eqId = textureId(eqTex);
    if (eqId < 0) {
        std::fprintf(stderr, "3dsim: environment texture not uploaded\n");
        return;
    }
    const GpuTexture& eq = m_texs[(size_t)eqId];
    m_envEqImg = eq.img;
    m_envEqView = eq.view;
    m_envEqW = eq.w;
    m_envEqH = eq.h;
    m_envEqLumCap = eq.lumCap;
    buildEnvCubes(app);
    m_envEqEnt = eqTex;
    m_skyModeApplied = m_skyMode;
}

// One equirect (HDRI or freshly rendered sky) in, the whole lighting environment out: prefiltered specular cube,
// irradiance cube, and - when procedural - the sky pass that fills the source image first.
void Renderer::buildEnvCubes(VkApp& app) {
    releaseEnv();
    const uint32_t cubeSize = 256;
    const uint32_t mips = 5;

    vkMakeCubeImage(m_dev, m_pdev, cubeSize, mips, m_envPre.img, m_envPre.mem, m_envPre.view);
    vkMakeCubeImage(m_dev, m_pdev, cubeSize, 1, m_envIrr.img, m_envIrr.mem, m_envIrr.view);
    m_envPreMips.resize(mips);
    for (uint32_t m = 0; m < mips; ++m)
        vkMakeSubresourceView(m_dev, m_envPre.img, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_FORMAT_R16G16B16A16_SFLOAT,
                              VK_IMAGE_ASPECT_COLOR_BIT, m, 0, 6, m_envPreMips[m]);
    vkMakeSubresourceView(m_dev, m_envIrr.img, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_FORMAT_R16G16B16A16_SFLOAT,
                          VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 6, m_envIrrArr);

    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(m_pdev, &props);
    const float maxAniso = props.limits.maxSamplerAnisotropy;
    vkMakeSamplerEx(m_dev, m_pdev, VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, false, 0.0f,
                    1.0f, m_eqSampler);
    vkMakeSamplerEx(m_dev, m_pdev, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, true,
                    (float)(mips - 1), maxAniso, m_cubeSampler);

    m_envSpecInfo = {m_cubeSampler, m_envPre.view, VK_IMAGE_LAYOUT_GENERAL};
    m_envIrrInfo = {m_cubeSampler, m_envIrr.view, VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorImageInfo eqInfo{m_eqSampler, m_envEqView, VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorImageInfo preSam{m_cubeSampler, m_envPre.view, VK_IMAGE_LAYOUT_GENERAL};
    // store through CUBE views (the same views the glass samples): on this driver the 2D_ARRAY view's layer mapping
    // differs from the CUBE view's, mixing scrambles the faces
    VkImageView prefMipView[5] = {};
    for (uint32_t m = 0; m < mips; ++m)
        vkMakeSubresourceView(m_dev, m_envPre.img, VK_IMAGE_VIEW_TYPE_CUBE, VK_FORMAT_R16G16B16A16_SFLOAT,
                              VK_IMAGE_ASPECT_COLOR_BIT, m, 0, 6, prefMipView[m]);
    const VkDescriptorImageInfo preImg{VK_NULL_HANDLE, prefMipView[0], VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorImageInfo irrImg{VK_NULL_HANDLE, m_envIrr.view, VK_IMAGE_LAYOUT_GENERAL};

    const std::vector<VkDescriptorSetLayoutBinding> cubeBinds = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT},
    };
    const std::vector<VkDescriptorSetLayoutBinding> skyBinds = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT},
    };
    if (m_skyProcedural)
        makeComputePass(sky_equirect_spv, sky_equirect_spv_len / 4, skyBinds, (uint32_t)sizeof(SkyPc), m_pcSky);
    makeComputePass(env_cube_spv, env_cube_spv_len / 4, cubeBinds, 8, m_pcCube);
    makeComputePass(env_prefilter_spv, env_prefilter_spv_len / 4, cubeBinds, 8, m_pcPref, 5);
    makeComputePass(env_irradiance_spv, env_irradiance_spv_len / 4, cubeBinds, 4, m_pcIrr);

    WriteDescs wd;
    if (m_skyProcedural)
        wd.image(m_pcSky.set, 0, {VK_NULL_HANDLE, m_skyEq.view, VK_IMAGE_LAYOUT_GENERAL},
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
    wd.image(m_pcCube.set, 0, eqInfo);
    wd.image(m_pcCube.set, 1, preImg, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
    wd.image(m_pcPref.set, 0, preSam);
    wd.image(m_pcPref.set, 1, preImg, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
    // one descriptor set per prefilter mip: a set must not be re-updated between dispatches
    VkDescriptorSet prefSet[5];
    prefSet[0] = m_pcPref.set;
    {
        const VkDescriptorSetLayout sl[4] = {m_pcPref.dsl, m_pcPref.dsl, m_pcPref.dsl, m_pcPref.dsl};
        VkDescriptorSetAllocateInfo sa{};
        sa.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        sa.descriptorPool = m_pcPref.pool;
        sa.descriptorSetCount = 4;
        sa.pSetLayouts = sl;
        VK(vkAllocateDescriptorSets(m_dev, &sa, prefSet + 1));
    }
    for (uint32_t m = 1; m < mips; ++m) {
        wd.image(prefSet[m], 0, preSam);
        wd.image(prefSet[m], 1, {VK_NULL_HANDLE, prefMipView[m], VK_IMAGE_LAYOUT_GENERAL},
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
    }
    wd.image(m_pcIrr.set, 0, preSam);
    wd.image(m_pcIrr.set, 1, irrImg, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
    wd.update(m_dev);

    // One-shot work outside the frame window: submit it immediately. In async mode a plain submit() would
    // batch this into m_batch, which the next beginFrame() clears before it is ever submitted - scene load
    // happens before (or between) frames, so the environment would silently stay unbuilt and IBL dead.
    app.setBlocking(true);
    VkCommandBuffer cmd = app.beginCommands();

    if (m_skyProcedural) {
        vkImgBarrier(cmd, m_skyEq.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0,
                     VK_ACCESS_SHADER_WRITE_BIT, 1);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_pcSky.pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_pcSky.pl, 0, 1, &m_pcSky.set, 0, nullptr);
        vkCmdPushConstants(cmd, m_pcSky.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(SkyPc), &m_skyPc);
        vkCmdDispatch(cmd, (kSkyEqW + 7) / 8, (kSkyEqH + 7) / 8, 1);
        vkImgBarrier(cmd, m_skyEq.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                     VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, 1);
    }

    vkImgBarrier(cmd, m_envEqImg, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, 0,
                 VK_ACCESS_SHADER_READ_BIT, 1, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    for (int i = 0; i < 2; ++i)
        vkImgBarrier(cmd, (i == 0) ? m_envPre.img : m_envIrr.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                     (i == 0) ? mips : 1, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                     6);

    const uint32_t groups = (cubeSize + 7) / 8;
    const int pcSize = (int)cubeSize;
    // the equirect's half-float overflow cap, computed when the texture was uploaded
    const struct {
        int32_t size;
        float cap;
    } cubePc{(int32_t)cubeSize, m_envEqLumCap};

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_pcCube.pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_pcCube.pl, 0, 1, &m_pcCube.set, 0, nullptr);
    vkCmdPushConstants(cmd, m_pcCube.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, &cubePc);
    vkCmdDispatch(cmd, groups, groups, 6);
    vkImgBarrier(cmd, m_envPre.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                 VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, mips,
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 6);

    for (uint32_t mip = 1; mip < mips; ++mip) {
        const uint32_t size = cubeSize >> mip;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_pcPref.pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_pcPref.pl, 0, 1, &prefSet[mip], 0, nullptr);
        const int pcPref[2] = {(int)mip, (int)size};
        vkCmdPushConstants(cmd, m_pcPref.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pcPref);
        vkCmdDispatch(cmd, (size + 7) / 8, (size + 7) / 8, 6);
        vkImgBarrier(cmd, m_envPre.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                     VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, mips,
                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 6);
    }

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_pcIrr.pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_pcIrr.pl, 0, 1, &m_pcIrr.set, 0, nullptr);
    vkCmdPushConstants(cmd, m_pcIrr.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, &pcSize);
    vkCmdDispatch(cmd, groups, groups, 6);
    vkImgBarrier(cmd, m_envIrr.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                 VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, 1,
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 6);
    app.submit(cmd); // blocking: completes before we return, so the cube is ready for the first frame
    app.setBlocking(false);

    m_envReady = true;
    // Rare path: wait for in-flight frames, then refresh every slot's env binding.
    if (m_app)
        m_app->waitAll();
    for (auto& inst : m_insts)
        for (int sl = 0; sl < kRing; ++sl)
            writeEnvSet(inst.set[sl]);
    writeSkySets(); // the background samples the equirect, which just changed identity
}

void Renderer::writeSkySets() {
    if (m_skyPool == VK_NULL_HANDLE)
        return;
    WriteDescs w;
    const VkDescriptorImageInfo eq{m_eqSampler, m_envEqView, VK_IMAGE_LAYOUT_GENERAL};
    for (int s = 0; s < kRing; ++s) {
        w.buffer(m_skySet[s], 3, {m_vpUbuf[s], 0, sizeof(ViewUbo)});
        w.image(m_skySet[s], 0, eq);
    }
    w.update(m_dev);
}

// The background is drawn inside the scene render pass (so fog and SSS see it in sceneColor) with depth test and
// write off: it goes first, and every mesh then draws over it normally. Four colour attachments because that is
// what the pass has; the sky writes none of the subsurface buffers.
void Renderer::initSky(VkApp& app) {
    const std::vector<VkDescriptorSetLayoutBinding> binds = {
        {3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
    };
    vkMakeDslPool(m_dev, binds, kRing, m_skyDsl, m_skyPool);
    m_skyPl = vkMakePipelineLayoutPC(m_dev, m_skyDsl, VK_SHADER_STAGE_FRAGMENT_BIT, (uint32_t)sizeof(SkyBgPc));
    m_skyPipe = makeGraphicsPipeline(m_dev, app.sceneRenderPass(), sky_bg_vert_spv, sky_bg_vert_spv_len / 4,
                                     sky_bg_frag_spv, sky_bg_frag_spv_len / 4, m_skyPl, false, false, false, 4);
    for (int s = 0; s < kRing; ++s) {
        VkDescriptorSetAllocateInfo sa{};
        sa.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        sa.descriptorPool = m_skyPool;
        sa.descriptorSetCount = 1;
        sa.pSetLayouts = &m_skyDsl;
        VK(vkAllocateDescriptorSets(m_dev, &sa, &m_skySet[s]));
    }
}

void Renderer::releaseSky() {
    if (m_dev == VK_NULL_HANDLE)
        return;
    vkFreeImage2D(m_dev, m_skyEq.img, m_skyEq.mem, m_skyEq.view);
    m_skyEq = {};
    vkFree(m_dev, &m_skyPipe, vkDestroyPipeline);
    vkFree(m_dev, &m_skyPl, vkDestroyPipelineLayout);
    vkFree(m_dev, &m_skyDsl, vkDestroyDescriptorSetLayout);
    if (m_skyPool != VK_NULL_HANDLE)
        vkDestroyDescriptorPool(m_dev, m_skyPool, nullptr);
    m_skyPool = VK_NULL_HANDLE;
}

void Renderer::drawSky(VkCommandBuffer cmd) {
    if (m_skyMode == 0 || !m_envReady)
        return;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_skyPipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_skyPl, 0, 1, &m_skySet[m_slot], 0, nullptr);
    vkCmdPushConstants(cmd, m_skyPl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(SkyBgPc), &m_skyBg);
    vkCmdDraw(cmd, 3, 1, 0, 0);
}

void Renderer::syncEnvironments(VkApp& app, entt::registry& reg) {
    entt::entity sunEnt = entt::null;
    for (auto [e, s] : reg.view<SunLight>().each())
        if (s.on >= 0.5f && s.intensity > 0.0f) {
            sunEnt = e;
            break;
        }
    // A scene can ask for a sky and have no sun: fall back to SunLight's own defaults rather than a black dome.
    const SunLight day{};
    const SunLight& sun = sunEnt != entt::null ? reg.get<SunLight>(sunEnt) : day;
    for (auto [e, env] : reg.view<Environment>().each()) {
        const Sky* sky = reg.try_get<Sky>(e);
        m_skyMode = sky ? sky->mode : 0;
        const bool proc = sky && m_skyMode == 2;
        m_skyBg = {};
        std::memcpy(m_skyBg.sunDir, &sun.dir, 12);
        const V3 tint = sun.color * sun.intensity;
        std::memcpy(m_skyBg.sunColor, &tint, 12);
        m_skyBg.angularRadius = sun.angularRadius;
        // Only a procedural sky needs a drawn disc: an HDRI already has its own sun in it.
        m_skyBg.sunDiscMul = proc ? sky->sunDisc : 0.0f;
        m_skyBg.exposure = sky ? sky->luminance : 1.0f;
        if (!proc) {
            m_skyProcedural = false;
            buildEnvironment(app, e, resolveTex(reg, env.tex));
            continue;
        }
        // Only a procedural sky regenerates its source; an HDRI is authored, so nothing to re-render.
        m_skyProcedural = true;
        const uint32_t sig = skySignature(*sky, sun);
        if (sig != m_skySig || !m_envReady || m_skyModeApplied != m_skyMode) {
            m_skySig = sig;
            buildProceduralSky(app, e, *sky, sun);
        }
        return;
    }
}

float Renderer::envIntensity(const entt::registry& reg) const {
    if (m_envEnt != entt::null)
        if (const auto* e = reg.try_get<Environment>(m_envEnt))
            return e->intensity;
    return 1.0f;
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
