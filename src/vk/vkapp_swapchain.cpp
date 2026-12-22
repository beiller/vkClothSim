#include "vk/vkapp.hpp"
#include "options.hpp"

#include "vk/vkutil.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <vector>

void VkApp::setRenderExtent(VkExtent2D e) {
    if (e.width < 1)
        e.width = 1;
    if (e.height < 1)
        e.height = 1;
    m_pendingRenderExtent = e;
}

void VkApp::resizeBuffers() {
    if (m_pendingExtent.width != m_extent.width || m_pendingExtent.height != m_extent.height ||
        m_pendingRenderExtent.width != m_renderExtent.width || m_pendingRenderExtent.height != m_renderExtent.height)
        recreateSwapchain();
}

uint32_t VkApp::acquireNextImage() {
    for (;;) {
        uint32_t idx = 0;
        // finite timeout: a stuck acquire (e.g. mid-resize) must not block forever
        const VkResult r = vkAcquireNextImageKHR(m_dev, m_sc, 1000000000ull, VK_NULL_HANDLE, m_acqFence, &idx);
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_TIMEOUT) {
            // rebuild before the fence wait: a failed acquire never signaled that fence
            recreateSwapchain();
            continue;
        }
        vkCheck(r, "acquire");
        VK(vkWaitForFences(m_dev, 1, &m_acqFence, VK_TRUE, 30000000000ull));
        VK(vkResetFences(m_dev, 1, &m_acqFence));
        return idx;
    }
}


void VkApp::present(uint32_t idx, bool wait) {
    VkPresentInfoKHR pi{};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 0;
    pi.swapchainCount = 1;
    pi.pSwapchains = &m_sc;
    pi.pImageIndices = &idx;
    vkCheck(vkQueuePresentKHR(m_queue, &pi), "present");
    if (wait)
        VK(vkQueueWaitIdle(m_queue));
}

static const char* scfmtName(VkFormat f) {
    switch (f) {
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        return "A2B10G10R10_UNORM_PACK32 (10-bit)";
    case VK_FORMAT_B8G8R8A8_UNORM:
        return "B8G8R8A8_UNORM (8-bit)";
    default:
        return "other";
    }
}

void VkApp::recreateSwapchain() {
    VK(vkDeviceWaitIdle(m_dev));
    const bool first = m_sc == VK_NULL_HANDLE;
    destroySwapchainResources();

    VkSurfaceCapabilitiesKHR caps;
    VK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(m_pdev, m_surface, &caps));
    m_extent = caps.currentExtent;
    if (m_extent.width == 0xFFFFFFFF) {
        int w = 0, h = 0;
        glfwGetFramebufferSize(m_win, &w, &h);
        m_extent = {static_cast<uint32_t>(w), static_cast<uint32_t>(h)};
        if (w > 0 && h > 0)
            m_pendingExtent = m_extent;
    }
    if (m_extent.width == 0)
        m_extent.width = 1;
    if (m_extent.height == 0)
        m_extent.height = 1;
    if (m_pendingRenderExtent.width == 0 || m_pendingRenderExtent.height == 0)
        m_pendingRenderExtent = m_extent;
    m_renderExtent = m_pendingRenderExtent;

    uint32_t icnt = caps.minImageCount + 1;
    if (caps.maxImageCount && icnt > caps.maxImageCount)
        icnt = caps.maxImageCount;
    VkSwapchainCreateInfoKHR scc{};
    scc.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    scc.surface = m_surface;
    scc.minImageCount = icnt;
    scc.imageFormat = m_fmt.format;
    scc.imageColorSpace = m_fmt.colorSpace;
    scc.imageExtent = m_extent;
    scc.imageArrayLayers = 1;
    scc.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    scc.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    scc.preTransform = caps.currentTransform;
    scc.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
    if (engineOptions().noVsync) {
        uint32_t nModes = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(m_pdev, m_surface, &nModes, nullptr);
        std::vector<VkPresentModeKHR> modes(nModes);
        vkGetPhysicalDeviceSurfacePresentModesKHR(m_pdev, m_surface, &nModes, modes.data());
        const VkPresentModeKHR prefs[] = {VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR,
                                          VK_PRESENT_MODE_FIFO_RELAXED_KHR};
        for (VkPresentModeKHR p : prefs)
            if (std::ranges::find(modes, p) != modes.end()) {
                presentMode = p;
                break;
            }
        std::printf("3dsim: NO_VSYNC -> present mode %d (%d supported)\n", (int)presentMode, (int)nModes);
    }
    scc.presentMode = presentMode;
    m_presentMode = presentMode;
    scc.clipped = VK_TRUE;
    if (first && !m_fmtCands.empty()) {
        // Walk the preference ladder: a listed format can still be rejected at create time for this
        // extent/usage. Resizes keep the format that already worked (scc defaults above).
        bool made = false;
        for (const auto& f : m_fmtCands) {
            scc.imageFormat = f.format;
            scc.imageColorSpace = f.colorSpace;
            if (vkCreateSwapchainKHR(m_dev, &scc, nullptr, &m_sc) == VK_SUCCESS) {
                m_fmt = f;
                made = true;
                break;
            }
        }
        if (!made)
            VK(vkCreateSwapchainKHR(m_dev, &scc, nullptr, &m_sc)); // re-raise the last error loudly
    } else
        VK(vkCreateSwapchainKHR(m_dev, &scc, nullptr, &m_sc));
    m_scfmt = m_fmt.format;
    if (first)
        std::printf("3dsim: swapchain %s\n", scfmtName(m_scfmt));
    vkGetSwapchainImagesKHR(m_dev, m_sc, &icnt, nullptr);
    m_images.resize(icnt);
    vkGetSwapchainImagesKHR(m_dev, m_sc, &icnt, m_images.data());

    uint32_t mips = 1; // mip chain for the glass roughness blur (mip level = rough * 8)
    for (uint32_t s = std::max(m_renderExtent.width, m_renderExtent.height); s > 1; s >>= 1)
        ++mips;
    m_sceneColorMips = mips;

    createAttachment(m_renderExtent, VK_FORMAT_D32_SFLOAT,
                     VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                     VK_IMAGE_ASPECT_DEPTH_BIT, m_depth, m_depthMem, m_depthView);
    createAttachment(m_renderExtent, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                     VK_IMAGE_ASPECT_COLOR_BIT, m_depthCopy, m_depthCopyMem, m_depthCopyView);
    createAttachment(m_renderExtent, m_hdrFmt,
                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                         VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                     VK_IMAGE_ASPECT_COLOR_BIT, m_sceneColor, m_sceneColorMem, m_sceneColorView, mips);
    m_sceneColorAttView = makeImageView(m_dev, m_sceneColor, m_hdrFmt);
    createAttachment(m_renderExtent, m_hdrFmt, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                     VK_IMAGE_ASPECT_COLOR_BIT, m_sceneColorTemp, m_sceneColorTempMem, m_sceneColorTempView);
    createAttachment(m_renderExtent, m_hdrFmt,
                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                         VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                     VK_IMAGE_ASPECT_COLOR_BIT, m_sssDiffuse, m_sssDiffuseMem, m_sssDiffuseView, mips);
    createAttachment(m_renderExtent, m_hdrFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                     VK_IMAGE_ASPECT_COLOR_BIT, m_sssWeight, m_sssWeightMem, m_sssWeightView);
    createAttachment(m_renderExtent, m_hdrFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                     VK_IMAGE_ASPECT_COLOR_BIT, m_sssPost, m_sssPostMem, m_sssPostView);
    createAttachment(m_renderExtent, m_hdrFmt,
                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                     VK_IMAGE_ASPECT_COLOR_BIT, m_hdr, m_hdrMem, m_hdrView);

    VkImageView satts[5] = {m_sceneColorAttView, m_depthView, m_sssDiffuseView, m_sssWeightView, m_sssPostView};
    makeFramebuffer(m_dev, m_rpScene, m_renderExtent.width, m_renderExtent.height, satts, 5, m_sceneFb);

    VkImageView natts[5] = {m_hdrView, m_depthView, m_sssDiffuseView, m_sssWeightView, m_sssPostView};
    makeFramebuffer(m_dev, m_rpSceneNoClear, m_renderExtent.width, m_renderExtent.height, natts, 5, m_sceneFbNoClear);

    m_views.resize(icnt);
    m_fbs.resize(icnt);
    for (uint32_t i = 0; i < icnt; ++i) {
        m_views[i] = makeImageView(m_dev, m_images[i], m_fmt.format);
        makeFramebuffer(m_dev, m_rp, m_extent.width, m_extent.height, &m_views[i], 1, m_fbs[i]);
    }
}

void VkApp::destroySwapchainResources() {
    for (auto* fb : m_fbs)
        vkDestroyFramebuffer(m_dev, fb, nullptr);
    vkFree(m_dev, &m_sceneFb, vkDestroyFramebuffer);
    for (auto* v : m_views)
        vkDestroyImageView(m_dev, v, nullptr);
    vkFree(m_dev, &m_sc, vkDestroySwapchainKHR);
    vkFree(m_dev, &m_sceneFbNoClear, vkDestroyFramebuffer);
    vkDestroyImageView(m_dev, m_depthView, nullptr);
    vkDestroyImage(m_dev, m_depth, nullptr);
    vkFreeMemory(m_dev, m_depthMem, nullptr);
    vkDestroyImageView(m_dev, m_depthCopyView, nullptr);
    vkDestroyImage(m_dev, m_depthCopy, nullptr);
    vkFreeMemory(m_dev, m_depthCopyMem, nullptr);
    vkDestroyImageView(m_dev, m_sceneColorAttView, nullptr);
    vkDestroyImageView(m_dev, m_sceneColorView, nullptr);
    vkDestroyImage(m_dev, m_sceneColor, nullptr);
    vkFreeMemory(m_dev, m_sceneColorMem, nullptr);
    vkDestroyImageView(m_dev, m_sceneColorTempView, nullptr);
    vkDestroyImage(m_dev, m_sceneColorTemp, nullptr);
    vkFreeMemory(m_dev, m_sceneColorTempMem, nullptr);
    vkDestroyImageView(m_dev, m_sssDiffuseView, nullptr);
    vkDestroyImage(m_dev, m_sssDiffuse, nullptr);
    vkFreeMemory(m_dev, m_sssDiffuseMem, nullptr);
    vkDestroyImageView(m_dev, m_sssWeightView, nullptr);
    vkDestroyImage(m_dev, m_sssWeight, nullptr);
    vkFreeMemory(m_dev, m_sssWeightMem, nullptr);
    vkDestroyImageView(m_dev, m_sssPostView, nullptr);
    vkDestroyImage(m_dev, m_sssPost, nullptr);
    vkFreeMemory(m_dev, m_sssPostMem, nullptr);
    vkDestroyImageView(m_dev, m_hdrView, nullptr);
    vkDestroyImage(m_dev, m_hdr, nullptr);
    vkFreeMemory(m_dev, m_hdrMem, nullptr);
    m_fbs.clear();
    m_views.clear();
    m_sc = VK_NULL_HANDLE;
    m_depth = VK_NULL_HANDLE;
    m_depthMem = VK_NULL_HANDLE;
    m_depthView = VK_NULL_HANDLE;
    m_depthCopy = VK_NULL_HANDLE;
    m_depthCopyMem = VK_NULL_HANDLE;
    m_depthCopyView = VK_NULL_HANDLE;
    m_sceneFb = VK_NULL_HANDLE;
    m_sceneFbNoClear = VK_NULL_HANDLE;
    m_sceneColor = VK_NULL_HANDLE;
    m_sceneColorMem = VK_NULL_HANDLE;
    m_sceneColorAttView = VK_NULL_HANDLE;
    m_sceneColorView = VK_NULL_HANDLE;
    m_sceneColorTemp = VK_NULL_HANDLE;
    m_sceneColorTempMem = VK_NULL_HANDLE;
    m_sceneColorTempView = VK_NULL_HANDLE;
    m_sssDiffuse = VK_NULL_HANDLE;
    m_sssDiffuseMem = VK_NULL_HANDLE;
    m_sssDiffuseView = VK_NULL_HANDLE;
    m_sssWeight = VK_NULL_HANDLE;
    m_sssWeightMem = VK_NULL_HANDLE;
    m_sssWeightView = VK_NULL_HANDLE;
    m_sssPost = VK_NULL_HANDLE;
    m_sssPostMem = VK_NULL_HANDLE;
    m_sssPostView = VK_NULL_HANDLE;
    m_hdr = VK_NULL_HANDLE;
    m_hdrMem = VK_NULL_HANDLE;
    m_hdrView = VK_NULL_HANDLE;
}

void VkApp::createAttachment(VkExtent2D ext, VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlagBits aspect,
                             VkImage& img, VkDeviceMemory& mem, VkImageView& view, uint32_t mipLevels) {
    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.extent = {ext.width, ext.height, 1};
    ici.mipLevels = mipLevels;
    ici.arrayLayers = 1;
    ici.format = fmt;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ici.usage = usage;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VK(vkCreateImage(m_dev, &ici, nullptr, &img));
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(m_dev, img, &mr);
    VkMemoryAllocateInfo maa{};
    maa.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    maa.allocationSize = mr.size;
    maa.memoryTypeIndex = vkFindMemoryType(m_pdev, mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VK(vkAllocateMemory(m_dev, &maa, nullptr, &mem));
    VK(vkBindImageMemory(m_dev, img, mem, 0));
    VkImageViewCreateInfo vci{};
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = img;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = fmt;
    vci.subresourceRange = {aspect, 0, mipLevels, 0, 1};
    VK(vkCreateImageView(m_dev, &vci, nullptr, &view));
}
