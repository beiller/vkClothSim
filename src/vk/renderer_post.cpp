#include "assets.hpp"
#include "ecs.hpp"
#include "fog_inject_spv.hpp"
#include "fog_upsample_spv.hpp"
#include "sss_blur_spv.hpp"
#include "ui.hpp"
#include "util.hpp"
#include "vk/renderer.hpp"
#include "vk/ubos.hpp"
#include "vk/vkapp.hpp"
#include "vk/vkutil.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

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
float Renderer::tonemapLsb(VkFormat f) {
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
