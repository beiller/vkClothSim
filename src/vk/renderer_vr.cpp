#include "assets.hpp"
#include "ecs.hpp"
#include "tonemap_frag_spv.hpp"
#include "tonemap_vert_spv.hpp"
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
        renderSunCascades(cmd, reg, cv);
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
