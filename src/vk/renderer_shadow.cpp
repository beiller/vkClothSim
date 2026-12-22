#include "ecs.hpp"
#include "shadow_frag_spv.hpp"
#include "shadow_sun_frag_spv.hpp"
#include "shadow_vert_spv.hpp"
#include "vk/cube_views.hpp"
#include "vk/renderer.hpp"
#include "vk/vkapp.hpp"
#include "vk/vkutil.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

constexpr VkPipelineStageFlags kShadowSampleStages =
    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
constexpr VkPipelineStageFlags kShadowAttachmentStages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                                         VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                                         VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
constexpr VkAccessFlags kShadowAttachmentAccess = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                                  VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                                  VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

// Caster sphere vs one cube face: the 90-degree pyramid along the face's view axis, widened by the caster radius
// (x1.5 covers the square-pyramid corners and a sphere's silhouette) and clipped to the light's shadow range.
bool faceSeesSphere(const V3& c, float r, const V3& lightPos, float farP, const CubeFace& fc) {
    const V3 d = c - lightPos;
    if (glm::length(d) - r * 1.5f > farP)
        return false;
    const V3 fwd{-fc.back.x, -fc.back.y, -fc.back.z};
    const float along = glm::dot(d, fwd);
    const float side = std::max(std::abs(glm::dot(d, fc.right)), std::abs(glm::dot(d, fc.up)));
    return side <= std::max(along, 0.0f) + r * 1.5f;
}

// Caster sphere vs a sun cascade: the light-space box its ortho covers. The eye sits up-sun, so visible view depth
// runs from -farD (the far plane) to -0.5 (the near plane).
bool cascadeSeesSphere(const V3& c, float r, const V3& eye, const V3& sx, const V3& sy, const V3& ld, float half,
                       float farD) {
    const V3 rel = c - eye;
    const float x = glm::dot(sx, rel), y = glm::dot(sy, rel), z = glm::dot(ld, rel);
    if (std::abs(x) > half + r || std::abs(y) > half + r)
        return false;
    return z <= -0.5f + r && z >= -farD - r;
}

} // namespace

template <typename Cull> void Renderer::drawShadowCasters(VkCommandBuffer cmd, const entt::registry& reg, Cull&& cull) {
    for (auto [e, rend] : reg.view<Renderable>().each()) {
        if (!rend.visible || rend.noShadow)
            continue;
        const int inst = instOf(e);
        if (inst < 0)
            continue;
        InstancedMesh& im = m_insts[(size_t)inst];
        if (im.alphaMode == 2 || im.refraction > 0.0f)
            continue;
        if (im.bvh.nodes.empty()) {
            if (im.instCount == 1 && cull(im.cullCenter, im.boundR) == InstanceCullResult::Outside)
                continue;
            drawInstance(cmd, m_shadowPl, m_geoms[(size_t)im.geom], im.set[m_slot], im.instCount);
            continue;
        }
        drawVisibleInstances(cmd, m_shadowPl, im, im.set[m_slot], cull);
    }
}

void Renderer::initShadow(VkApp& app) {
    const uint32_t nLayers = kMaxLights * 6;
    vkMakeCubeArrayImage(m_dev, m_pdev, m_shadowSize, nLayers, VK_FORMAT_R32_SFLOAT, m_shadowCube, m_shadowCubeMem);
    vkMakeDepthCubeImage(m_dev, m_pdev, m_shadowSize, m_shadowDepth, m_shadowDepthMem);
    for (uint32_t l = 0; l < nLayers; ++l)
        vkMakeSubresourceView(m_dev, m_shadowCube, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R32_SFLOAT,
                              VK_IMAGE_ASPECT_COLOR_BIT, 0, l, 1, m_shadowColorFace[l]);
    for (uint32_t f = 0; f < 6; ++f)
        vkMakeSubresourceView(m_dev, m_shadowDepth, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_D32_SFLOAT,
                              VK_IMAGE_ASPECT_DEPTH_BIT, 0, f, 1, m_shadowDepthFace[f]);
    vkMakeSubresourceView(m_dev, m_shadowCube, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, VK_FORMAT_R32_SFLOAT,
                          VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, nLayers, m_shadowSampleView);
    vkMakeSamplerEx(m_dev, m_pdev, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, false,
                    0.0f, 1.0f, m_shadowSampler);
    m_shadowInfo = {m_shadowSampler, m_shadowSampleView, VK_IMAGE_LAYOUT_GENERAL};

    VkAttachmentDescription att[2]{};
    att[0].format = VK_FORMAT_R32_SFLOAT;
    att[0].samples = VK_SAMPLE_COUNT_1_BIT;
    att[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att[0].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
    att[1].format = VK_FORMAT_D32_SFLOAT;
    att[1].samples = VK_SAMPLE_COUNT_1_BIT;
    att[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference ref[2] = {{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
                                    {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL}};
    VkSubpassDescription sub{};
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref[0];
    sub.pDepthStencilAttachment = &ref[1];
    // Order shared shadow reads/writes across render passes and async frame submissions.
    VkSubpassDependency deps[2]{};
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = kShadowSampleStages | kShadowAttachmentStages;
    deps[0].dstStageMask = kShadowAttachmentStages;
    deps[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT | kShadowAttachmentAccess;
    deps[0].dstAccessMask = kShadowAttachmentAccess;
    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = kShadowAttachmentStages;
    deps[1].dstStageMask = kShadowSampleStages;
    deps[1].srcAccessMask = kShadowAttachmentAccess;
    deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    VkRenderPassCreateInfo rpc{};
    rpc.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpc.attachmentCount = 2;
    rpc.pAttachments = att;
    rpc.subpassCount = 1;
    rpc.pSubpasses = &sub;
    rpc.dependencyCount = 2;
    rpc.pDependencies = deps;
    VK(vkCreateRenderPass(m_dev, &rpc, nullptr, &m_shadowRp));

    for (uint32_t i = 0; i < kMaxLights; ++i)
        for (uint32_t f = 0; f < 6; ++f) {
            VkImageView atts[2] = {m_shadowColorFace[i * 6 + f], m_shadowDepthFace[f]};
            makeFramebuffer(m_dev, m_shadowRp, m_shadowSize, m_shadowSize, atts, 2, m_shadowFb[i * 6 + f]);
        }

    m_shadowPl = vkMakePipelineLayoutPC(m_dev, m_dsl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 80);
    m_shadowPipe = makeGraphicsPipeline(m_dev, m_shadowRp, shadow_vert_spv, shadow_vert_spv_len / 4, shadow_frag_spv,
                                        shadow_frag_spv_len / 4, m_shadowPl, true, false);

    // One-shot initialization must not be left in the async batch cleared by beginFrame().
    app.flushBatch();
    VK(vkQueueWaitIdle(app.queue()));
    app.setBlocking(true);
    VkCommandBuffer cmd = app.beginCommands();
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, nLayers};
    vkImgBarrier(cmd, m_shadowCube, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0,
                 VK_ACCESS_TRANSFER_WRITE_BIT, 1, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                 nLayers);
    const float farD = m_shadowRange + 1.0f;
    VkClearColorValue clear{{farD, farD, farD, 1.0f}};
    vkCmdClearColorImage(cmd, m_shadowCube, VK_IMAGE_LAYOUT_GENERAL, &clear, 1, &range);
    app.submit(cmd);
    app.setBlocking(false);
}

void Renderer::renderShadowCubes(VkCommandBuffer cmd, const entt::registry& reg) {
    struct SL {
        V3 pos;
        float nearP, farP, normalBias;
        bool castShadow;
    };
    SL sl[kMaxLights];
    int n = 0, shadowCount = 0;
    reg.view<WorldTransform, PointLight>().each([&](auto, const WorldTransform& wt, const PointLight& p) {
        if (n >= kMaxLights || p.on < 0.5f || p.intensity <= 0.0f)
            return;
        sl[n] = {wt.pos, std::max(p.shadowNear, 0.001f),
                 std::max(p.shadowFar, std::max(p.shadowNear, 0.001f) + 0.01f), p.shadowNormalBias, p.castShadow};
        if (p.castShadow)
            ++shadowCount;
        ++n;
    });
    if (shadowCount == 0)
        return;
    struct Pc {
        float viewProj[16];
        float lightPosBias[4];
    };
    VkViewport vp{0.0f, 0.0f, (float)m_shadowSize, (float)m_shadowSize, 0.0f, 1.0f};
    VkRect2D sc{0, 0, m_shadowSize, m_shadowSize};

    for (int i = 0; i < n; ++i) {
        const SL& L = sl[i];
        if (!L.castShadow)
            continue;
        const std::array<Mat4, 6> faceVp = cubeViewProj(L.pos, L.nearP, L.farP);
        const float farD = L.farP + 1.0f;

        for (uint32_t f = 0; f < 6; ++f) {
            const Mat4 vpLight = faceVp[f];

            Pc pc{};
            std::memcpy(pc.viewProj, &vpLight, 64);
            pc.lightPosBias[0] = L.pos.x;
            pc.lightPosBias[1] = L.pos.y;
            pc.lightPosBias[2] = L.pos.z;
            pc.lightPosBias[3] = L.normalBias;

            VkClearValue cv[2]{};
            cv[0].color = {farD, 0.0f, 0.0f, 1.0f};
            cv[1].depthStencil = {1.0f, 0};
            VkRenderPassBeginInfo rpb{};
            rpb.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            rpb.renderPass = m_shadowRp;
            rpb.framebuffer = m_shadowFb[i * 6 + f];
            rpb.renderArea = {{0, 0}, {m_shadowSize, m_shadowSize}};
            rpb.clearValueCount = 2;
            rpb.pClearValues = cv;
            vkCmdBeginRenderPass(cmd, &rpb, VK_SUBPASS_CONTENTS_INLINE);
            vkCmdSetViewport(cmd, 0, 1, &vp);
            vkCmdSetScissor(cmd, 0, 1, &sc);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_shadowPipe);
            vkCmdPushConstants(cmd, m_shadowPl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                               sizeof(Pc), &pc);
            drawShadowCasters(cmd, reg, [&](const V3& center, float radius) {
                return faceSeesSphere(center, radius, L.pos, L.farP, kCubeFaces[f])
                           ? InstanceCullResult::Partial
                           : InstanceCullResult::Outside;
            });
            vkCmdEndRenderPass(cmd);
        }
    }

    vkImgBarrier(cmd, m_shadowCube, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, 1,
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, kShadowSampleStages, 0,
                 (uint32_t)(n * 6));
}

void Renderer::initSunShadow() {
    // Four cascades use a 2D array view; cube compatibility requires at least six layers.
    vkMakeCubeArrayImage(m_dev, m_pdev, m_sunShadowSize, kSunCascades, VK_FORMAT_R32_SFLOAT, m_sunShadow,
                         m_sunShadowMem, false);
    vkMakeDepthCubeImage(m_dev, m_pdev, m_sunShadowSize, m_sunDepth, m_sunDepthMem, kSunCascades);
    for (uint32_t c = 0; c < kSunCascades; ++c) {
        vkMakeSubresourceView(m_dev, m_sunShadow, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R32_SFLOAT,
                              VK_IMAGE_ASPECT_COLOR_BIT, 0, c, 1, m_sunLayer[c]);
        vkMakeSubresourceView(m_dev, m_sunDepth, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_D32_SFLOAT, VK_IMAGE_ASPECT_DEPTH_BIT,
                              0, c, 1, m_sunDepthLayer[c]);
        const VkImageView atts[2] = {m_sunLayer[c], m_sunDepthLayer[c]};
        makeFramebuffer(m_dev, m_shadowRp, m_sunShadowSize, m_sunShadowSize, atts, 2, m_sunFb[c]);
    }
    vkMakeSubresourceView(m_dev, m_sunShadow, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_FORMAT_R32_SFLOAT,
                          VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, kSunCascades, m_sunSampleView);
    vkMakeSamplerEx(m_dev, m_pdev, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, false,
                    0.0f, 1.0f, m_sunShadowSampler);
    m_sunShadowInfo = {m_sunShadowSampler, m_sunSampleView, VK_IMAGE_LAYOUT_GENERAL};
    for (int s = 0; s < kRing; ++s)
        vkMakeBuffer(m_dev, m_pdev, m_sunUbuf[s], m_sunMem[s], sizeof(SunUbo), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                     nullptr);
    m_sunPipe = makeGraphicsPipeline(m_dev, m_shadowRp, shadow_vert_spv, shadow_vert_spv_len / 4, shadow_sun_frag_spv,
                                     shadow_sun_frag_spv_len / 4, m_shadowPl, true, false);
}

// One ortho slab per cascade, each fitted to the bounding sphere of a view-frustum slice. The split
// scheme blends uniform and logarithmic spacing so texel density stays near-constant across the
// chain; the slab centre is then quantized to the cascade's own texel grid in light space, which is
// what stops every shadow edge in the scene from shimmering as the camera moves.
void Renderer::renderSunCascades(VkCommandBuffer cmd, const entt::registry& reg, const CameraView& camera) {
    SunUbo u{};
    const SunLight* sun = nullptr;
    for (auto [e, s] : reg.view<SunLight>().each())
        if (s.on >= 0.5f && s.intensity > 0.0f) {
            sun = &s;
            break;
        }
    if (!sun) {
        vkWriteBuffer(m_dev, m_sunMem[m_slot], &u, sizeof(SunUbo));
        return;
    }
    const V3 travel = glm::length(sun->dir) > 1e-5f ? glm::normalize(sun->dir) : V3(0.0f, -1.0f, 0.0f);
    const V3 L = -travel; // towards the sun
    u.on = 1.0f;
    u.dir[0] = travel.x;
    u.dir[1] = travel.y;
    u.dir[2] = travel.z;
    for (int i = 0; i < 3; ++i)
        u.color[i] = sun->color[i] * sun->intensity;
    u.angularRadius = std::max(sun->angularRadius, 1e-4f);
    u.params[0] = sun->shadowNormalBias;
    u.params[1] = sun->shadowBiasBase;
    u.params[2] = std::max(sun->shadowSearchScale, 0.5f);
    u.params[3] = std::max(sun->shadowMaxRadius, 1.0f);
    u.params2[0] = (float)m_sunShadowSize;
    const float blend = std::clamp(sun->cascadeBlend, 0.0f, 0.5f);
    u.params2[1] = blend;

    const V3 up = std::abs(L.z) < 0.99f ? V3(0.0f, 0.0f, 1.0f) : V3(0.0f, 1.0f, 0.0f);
    const V3 sx = glm::normalize(glm::cross(up, L));
    const V3 sy = glm::normalize(glm::cross(L, sx));
    const Mat4 camInv = glm::inverse(camera.view);
    const float tanX[2] = {camera.tanL, camera.tanR};
    const float tanY[2] = {camera.tanD, camera.tanU};
    const float n0 = std::max(camera.zNear, 0.05f);
    const float farS = std::max(std::min(camera.zFar, sun->shadowRange), n0 + 1.0f);

    struct Pc {
        float viewProj[16];
        float lightDirBias[4];
    };
    VkViewport vp{0.0f, 0.0f, (float)m_sunShadowSize, (float)m_sunShadowSize, 0.0f, 1.0f};
    VkRect2D sc{0, 0, m_sunShadowSize, m_sunShadowSize};

    float splitPrev = n0;
    float previousBlendBand = 0.0f;
    for (int c = 0; c < kSunCascades; ++c) {
        const float q = (float)(c + 1) / (float)kSunCascades;
        const float split = 0.6f * (n0 + (farS - n0) * q) + 0.4f * (n0 * std::pow(farS / n0, q));
        const float fitNear = std::max(n0, splitPrev - previousBlendBand);
        V3 corners[8];
        int k = 0;
        for (float z : {fitNear, split})
            for (float tx : tanX)
                for (float ty : tanY)
                    corners[k++] = camera.pos + glm::vec3(camInv * V4(tx * z, ty * z, -z, 0.0f));
        V3 center(0.0f);
        float r = 0.0f;
        for (const V3& p : corners)
            center += p;
        center *= 0.125f;
        for (const V3& p : corners)
            r = std::max(r, glm::length(p - center));
        const float baseTexelWorld = 2.0f * r / (float)m_sunShadowSize;
        // Cover the center's half-texel snap without letting the sampled texel size drift from the ortho bounds.
        const float fitRadius = r + baseTexelWorld;
        const float texelWorld = 2.0f * fitRadius / (float)m_sunShadowSize;
        const float caster = fitRadius + 8.0f; // how far past the slice casters are still captured (tall geometry)
        const V3 ls(glm::dot(sx, center), glm::dot(sy, center), glm::dot(L, center));
        const V3 eye = sx * (std::round(ls.x / texelWorld) * texelWorld) +
                       sy * (std::round(ls.y / texelWorld) * texelWorld) + L * (ls.z + caster + fitRadius);
        const V4 tr{-glm::dot(sx, eye), -glm::dot(sy, eye), -glm::dot(L, eye), 1.0f};
        const Mat4 lightView(sx.x, sy.x, L.x, 0.0f, sx.y, sy.y, L.y, 0.0f, sx.z, sy.z, L.z, 0.0f, tr.x, tr.y, tr.z,
                             1.0f);
        const Mat4 lightVP = glm::ortho(-fitRadius, fitRadius, -fitRadius, fitRadius, 0.5f,
                                        caster + 2.0f * fitRadius + 1.0f) * lightView;

        std::memcpy(u.viewProj[c], &lightVP[0][0], sizeof(float) * 16);
        u.texelWorld[c] = texelWorld;
        u.splitFar[c] = split;
        previousBlendBand = blend > 0.0f ? std::max((split - splitPrev) * blend, 1e-4f) : 0.0f;
        splitPrev = split;

        Pc pc{};
        std::memcpy(pc.viewProj, &lightVP[0][0], 64);
        pc.lightDirBias[0] = L.x;
        pc.lightDirBias[1] = L.y;
        pc.lightDirBias[2] = L.z;
        pc.lightDirBias[3] = sun->shadowNormalBias;
        const float clearD = -glm::dot(center, L) + caster + fitRadius + 4.0f;

        VkClearValue cv[2]{};
        cv[0].color = {clearD, 0.0f, 0.0f, 1.0f};
        cv[1].depthStencil = {1.0f, 0};
        VkRenderPassBeginInfo rpb{};
        rpb.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpb.renderPass = m_shadowRp;
        rpb.framebuffer = m_sunFb[c];
        rpb.renderArea = {{0, 0}, {m_sunShadowSize, m_sunShadowSize}};
        rpb.clearValueCount = 2;
        rpb.pClearValues = cv;
        vkCmdBeginRenderPass(cmd, &rpb, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &sc);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_sunPipe);
        vkCmdPushConstants(cmd, m_shadowPl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Pc),
                           &pc);
        const float farD = caster + 2.0f * fitRadius + 1.0f;
        drawShadowCasters(cmd, reg, [&](const V3& center, float radius) {
            return cascadeSeesSphere(center, radius, eye, sx, sy, L, fitRadius, farD)
                       ? InstanceCullResult::Partial
                       : InstanceCullResult::Outside;
        });
        vkCmdEndRenderPass(cmd);
    }

    vkWriteBuffer(m_dev, m_sunMem[m_slot], &u, sizeof(SunUbo));
    vkImgBarrier(cmd, m_sunShadow, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, 1,
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, kShadowSampleStages, 0, kSunCascades);
}
