#include "ui.hpp"

#include "reflect.hpp"
#include "url.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <imgui_impl_vulkan.h>
#include <unordered_map>
#include "stb_image.h"
#include "io/assets.hpp"

namespace {
struct UiCtx {
    ImGuiContext* ctx = nullptr;
    V2 px{};
    VkRenderPass rp = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
};

UiHandles g_h;
std::unordered_map<entt::entity, UiCtx> g_ctxs;
UiTheme g_theme;                                     // default for contexts created after ui.theme(o)
std::unordered_map<entt::entity, UiTheme> g_themes;   // per-canvas overrides: ui.theme(o, canvas)
std::function<void(const std::string&, entt::entity)> g_buttonHook;
std::function<void(const std::string&, entt::entity)> g_changeHook;
bool g_demoOpen = false;
bool g_uiItemActive = false; // any context with an active item this frame (set in uiFrame)

// UIButton.icon cache: asset-relative PNG -> VkImage -> ImGui texture id (0 = load failed, the button
// falls back to label-only). Uploaded once per path through a staging buffer + one-shot command.
struct UiIcon {
    VkImage img = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0;
    ImTextureID id = 0;
};
std::unordered_map<std::string, UiIcon> g_icons;

ImTextureID uiLoadIcon(const std::string& path) {
    const auto it = g_icons.find(path);
    if (it != g_icons.end())
        return it->second.id;
    UiIcon ic{};
    int w = 0, h = 0, comp = 0;
    unsigned char* px = stbi_load((assetsRoot() + "/" + path).c_str(), &w, &h, &comp, 4);
    if (!px) {
        std::fprintf(stderr, "3dsim: ui icon load failed: %s\n", path.c_str());
        g_icons[path] = ic;
        return 0;
    }
    const VkDevice dev = g_h.dev;
    const size_t bytes = (size_t)w * h * 4;
    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R8G8B8A8_UNORM;
    ici.extent = { (uint32_t)w, (uint32_t)h, 1 };
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    vkCreateImage(dev, &ici, nullptr, &ic.img);
    VkMemoryRequirements mr{};
    vkGetImageMemoryRequirements(dev, ic.img, &mr);
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(g_h.pdev, &mp);
    uint32_t memType = ~0u; // device-local preferred (staged through a buffer anyway)
    for (uint32_t i = 0; i < mp.memoryTypeCount && memType == ~0u; ++i)
        if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            memType = i;
    for (uint32_t i = 0; i < mp.memoryTypeCount && memType == ~0u; ++i)
        if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
            memType = i;
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = memType;
    vkAllocateMemory(dev, &ai, nullptr, &ic.mem);
    vkBindImageMemory(dev, ic.img, ic.mem, 0);

    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = bytes;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkBuffer staging = VK_NULL_HANDLE;
    vkCreateBuffer(dev, &bci, nullptr, &staging);
    VkMemoryRequirements smr{};
    vkGetBufferMemoryRequirements(dev, staging, &smr);
    VkMemoryAllocateInfo sai{};
    sai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    sai.allocationSize = smr.size;
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((smr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
            sai.memoryTypeIndex = i;
            break;
        }
    VkDeviceMemory smem = VK_NULL_HANDLE;
    vkAllocateMemory(dev, &sai, nullptr, &smem);
    vkBindBufferMemory(dev, staging, smem, 0);
    void* mapped = nullptr;
    vkMapMemory(dev, smem, 0, bytes, 0, &mapped);
    std::memcpy(mapped, px, bytes);
    vkUnmapMemory(dev, smem);
    stbi_image_free(px);

    VkCommandPoolCreateInfo cpi{};
    cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpi.queueFamilyIndex = g_h.queueFamily;
    VkCommandPool pool = VK_NULL_HANDLE;
    vkCreateCommandPool(dev, &cpi, nullptr, &pool);
    VkCommandBufferAllocateInfo capi{};
    capi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    capi.commandPool = pool;
    capi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    capi.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    vkAllocateCommandBuffers(dev, &capi, &cmd);
    VkCommandBufferBeginInfo bgi{};
    bgi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    vkBeginCommandBuffer(cmd, &bgi);
    auto barrier = [&](VkImageLayout from, VkImageLayout to, VkAccessFlags dstAccess,
                       VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = from;
        b.newLayout = to;
        b.srcAccessMask = 0;
        b.dstAccessMask = dstAccess;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = ic.img;
        b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
    };
    barrier(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy region{};
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.imageOffset = { 0, 0, 0 };
    region.imageExtent = { (uint32_t)w, (uint32_t)h, 1 };
    vkCmdCopyBufferToImage(cmd, staging, ic.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    barrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    vkEndCommandBuffer(cmd);
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    vkQueueSubmit(g_h.queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(g_h.queue);
    vkDestroyCommandPool(dev, pool, nullptr); // frees cmd too
    vkDestroyBuffer(dev, staging, nullptr);
    vkFreeMemory(dev, smem, nullptr);

    VkImageViewCreateInfo vci{};
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = ic.img;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = VK_FORMAT_R8G8B8A8_UNORM;
    vci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCreateImageView(dev, &vci, nullptr, &ic.view);
    ic.w = (uint32_t)w;
    ic.h = (uint32_t)h;
    ic.id = (ImTextureID)(uintptr_t)ImGui_ImplVulkan_AddTexture(ic.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    g_icons[path] = ic;
    return ic.id;
}

void fireChange(const std::string& url, bool changed, entt::entity e) {
    if (changed && !url.empty() && g_changeHook)
        g_changeHook(url, e);
}

entt::entity canvasWindow(const entt::registry& reg, entt::entity canvas) {
    for (auto [e, w] : reg.view<UIWindow>().each())
        if (w.canvas == canvas)
            return e;
    return entt::null;
}

struct BindLink {
    UrlRef r;
    bool live = false;
    bool write = false;
    bool disabled = false;
};

bool bindResolve(const entt::registry& reg, const Bind* b, BindLink& l) {
    if (!b)
        return true;
    std::string err;
    if (!resolveUrl(reg, b->url, l.r, err))
        return false;
    l.live = static_cast<BindDir>(b->dir) != BindDir::Write;
    l.write = static_cast<BindDir>(b->dir) != BindDir::Read;
    l.disabled = static_cast<BindDir>(b->dir) == BindDir::Read;
    return true;
}

void bindSyncIn(const BindLink& l, void* value, std::size_t bytes) {
    if (l.live)
        std::memcpy(value, l.r.base, bytes);
}

void bindWriteBack(const BindLink& l, const void* value, bool changed, std::size_t bytes) {
    if (l.write && changed)
        std::memcpy(l.r.base, value, bytes);
}

void drawBoundText(const entt::registry& reg, const UrlRef& r) {
    if (!r.field)
        return;
    const char* p = (const char*)r.base;
    char buf[32];
    switch (r.field->kind) {
    case FieldKind::Ref: {
        const entt::entity target = *(const entt::entity*)p;
        const auto* n = reg.try_get<Name>(target);
        ImGui::TextUnformatted(n ? n->id.c_str() : "<none>");
        return;
    }
    case FieldKind::Str:
        ImGui::TextUnformatted(((const std::string*)p)->c_str());
        return;
    case FieldKind::StrArr:
        std::snprintf(buf, sizeof buf, "%zu elems", ((const std::vector<std::string>*)p)->size());
        break;
    case FieldKind::FloatArr:
        std::snprintf(buf, sizeof buf, "%zu elems", ((const std::vector<float>*)p)->size());
        break;
    case FieldKind::UIntArr:
        std::snprintf(buf, sizeof buf, "%zu elems", ((const std::vector<uint32_t>*)p)->size());
        break;
    case FieldKind::EntArr:
        std::snprintf(buf, sizeof buf, "%zu elems", ((const std::vector<entt::entity>*)p)->size());
        break;
    case FieldKind::SliderF:
        std::snprintf(buf, sizeof buf, "%.2f", *(const float*)p);
        break;
    case FieldKind::SliderI:
        std::snprintf(buf, sizeof buf, "%d", *(const int*)p);
        break;
    case FieldKind::Checkbox:
        std::snprintf(buf, sizeof buf, "%s", *(const bool*)p ? "on" : "off");
        break;
    case FieldKind::Color:
    case FieldKind::DragV3: {
        const auto* v = (const float*)p;
        std::snprintf(buf, sizeof buf, "%.2f %.2f %.2f", v[0], v[1], v[2]);
        break;
    }
    case FieldKind::Vec2: {
        const auto* v = (const float*)p;
        std::snprintf(buf, sizeof buf, "%.2f %.2f", v[0], v[1]);
        break;
    }
    case FieldKind::Quat:
        return;
    }
    ImGui::TextUnformatted(buf);
}
}

void uiSetButtonHook(std::function<void(const std::string&, entt::entity)> fn) {
    g_buttonHook = std::move(fn);
}

void uiSetChangeHook(std::function<void(const std::string&, entt::entity)> fn) {
    g_changeHook = std::move(fn);
}

bool uiMouseItemActive() {
    return g_uiItemActive;
}

void uiInit(const UiHandles& h) {
    g_h = h;
}

void uiShutdown() {
    for (auto& [e, c] : g_ctxs) {
        (void)e;
        ImGui::SetCurrentContext(c.ctx);
        ImGui_ImplVulkan_Shutdown();
        ImGui::DestroyContext();
        c.ctx = nullptr;
    }
    g_ctxs.clear();
    g_themes.clear();
}

namespace {
// the theme a context should start with: its own override if ui.theme(o, canvas) set one
const UiTheme& themeFor(entt::entity canvas) {
    const auto it = g_themes.find(canvas);
    return it != g_themes.end() ? it->second : g_theme;
}

// a cell fill brightened toward white by k (0 = unchanged): hover and active are the same hue, just lifted,
// so a toolbar theme supplies one colour instead of three that have to be kept in step by hand
static ImVec4 lift(const float c[4], float k) {
    return ImVec4{c[0] + (1.0f - c[0]) * k, c[1] + (1.0f - c[1]) * k, c[2] + (1.0f - c[2]) * k, c[3]};
}

// style + font for a freshly created context: ImGui keeps both per-context, so this runs once per canvas
void applyTheme(const UiTheme& t, ImGuiStyle& st, ImGuiIO& io) {
    st.WindowRounding = t.rounding;
    // cells keep their own (smaller) radius: a 14px panel corner beside a 14px cell corner reads as blobs
    const float frame = t.frame < 0.0f ? t.rounding : t.frame;
    st.FrameRounding = st.GrabRounding = st.ScrollbarRounding = frame;
    if (t.hasBg)
        st.Colors[ImGuiCol_WindowBg] = ImVec4(t.bg[0], t.bg[1], t.bg[2], t.bg[3]);
    if (t.hasPalette) {
        st.Colors[ImGuiCol_Border] = ImVec4(t.border[0], t.border[1], t.border[2], t.border[3]);
        // ImGui has no slot for "outline of the cell the player picked", so the accent rides CheckMark: a
        // toolbar has no checkboxes, and the button draw reads it back out of the style. One palette, one place
        st.Colors[ImGuiCol_CheckMark] = ImVec4(t.accent[0], t.accent[1], t.accent[2], t.accent[3]);
        st.Colors[ImGuiCol_Button] = ImVec4(t.btn[0], t.btn[1], t.btn[2], t.btn[3]);
        st.Colors[ImGuiCol_ButtonHovered] = lift(t.btn, 0.22f);
        st.Colors[ImGuiCol_ButtonActive] = lift(t.btn, 0.40f);
    }
    if (t.font.empty())
        return;
    const std::string file = assetsRoot() + "/" + t.font;
    if (!io.Fonts->AddFontFromFileTTF(file.c_str(), t.fontPx))
        std::fprintf(stderr, "3dsim: ui: font not loaded: %s\n", file.c_str());
}

// the panel frame: a crisp hairline at the edge with two wider, fainter strokes just inside it for the glow.
// Inward only - the canvas texture *is* the panel, so anything outside the rect would be clipped away
void strokePanel(ImDrawList* dl, const ImVec2& p0, const ImVec2& p1, const UiTheme& t) {
    if (t.borderPx <= 0.0f || t.border[3] <= 0.0f)
        return;
    const auto col = [&](float aMul) {
        return IM_COL32((int)(t.border[0] * 255.0f), (int)(t.border[1] * 255.0f), (int)(t.border[2] * 255.0f),
                        (int)(t.border[3] * aMul * 255.0f));
    };
    const struct { float inset, w, a; } passes[] = {{6.0f, 8.0f, 0.06f}, {2.5f, 4.0f, 0.13f},
                                                    {t.borderPx * 0.5f, t.borderPx, 1.0f}};
    for (const auto& q : passes)
        dl->AddRect(ImVec2{p0.x + q.inset, p0.y + q.inset}, ImVec2{p1.x - q.inset, p1.y - q.inset}, col(q.a),
                    std::max(0.0f, t.rounding - q.inset), 0, q.w);
}
}

void uiSetTheme(const UiTheme& t, entt::entity canvas) {
    if (canvas == entt::null)
        g_theme = t;
    else
        g_themes[canvas] = t;
}

void uiEnsureContext(const entt::registry& reg, entt::entity canvas, VkRenderPass rp, VkFramebuffer fb) {
    const entt::entity win = canvasWindow(reg, canvas);
    const V2 px = win != entt::null ? reg.get<UIWindow>(win).size : V2{320.0f, 200.0f};
    auto& c = g_ctxs[canvas];
    if (c.ctx)
        return;
    c.ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(c.ctx);
    ImGui::StyleColorsDark();
    applyTheme(themeFor(canvas), ImGui::GetStyle(), ImGui::GetIO());
    c.px = px;
    c.rp = rp;
    c.fb = fb;
    ImGui_ImplVulkan_InitInfo ii{};
    ii.ApiVersion = VK_API_VERSION_1_1;
    ii.Instance = g_h.inst;
    ii.PhysicalDevice = g_h.pdev;
    ii.Device = g_h.dev;
    ii.QueueFamily = g_h.queueFamily;
    ii.Queue = g_h.queue;
    ii.DescriptorPoolSize = 64;
    ii.MinImageCount = (uint32_t)std::max(2, g_h.imageCount);
    ii.ImageCount = (uint32_t)std::max(2, g_h.imageCount);
    ii.PipelineInfoMain.RenderPass = rp;
    ii.PipelineInfoMain.Subpass = 0;
    ii.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    ii.CheckVkResultFn = [](VkResult err) {
        if (err != VK_SUCCESS)
            std::printf("ImGui VK err %d\n", (int)err);
    };
    ImGui_ImplVulkan_Init(&ii);
}

void uiFrame(entt::registry& reg, const std::vector<UiFeed>& feeds) {
    g_uiItemActive = false;
    std::unordered_map<entt::entity, std::vector<entt::entity>> kids;
    for (auto [c, wg, p] : reg.view<UIWidget, Parent>().each()) {
        (void)wg;
        kids[p.e].push_back(c);
    }
    auto orderKids = [&](entt::entity parent) {
        auto it = kids.find(parent);
        if (it == kids.end())
            return std::vector<entt::entity>{};
        auto v = it->second;
        std::ranges::sort(
            v, [&](entt::entity a, entt::entity b) { return reg.get<UIWidget>(a).order < reg.get<UIWidget>(b).order; });
        return v;
    };
    std::function<void(entt::entity)> drawWidget;
    std::function<void(entt::entity)> drawKids;
    drawWidget = [&](entt::entity e) {
        ImGui::PushID((int)e);
        BindLink l;
        const bool draw = bindResolve(reg, reg.try_get<Bind>(e), l);
        if (draw) {
            if (auto* gp = reg.try_get<UIGroup>(e)) {
                // layout marker only: everything between the pair becomes one item in the flow
                if (gp->close)
                    ImGui::EndGroup();
                else
                    ImGui::BeginGroup();
            } else if (auto* m = reg.try_get<UISame>(e)) {
                // layout marker only: pull the next item onto this row (-1 = default item spacing)
                ImGui::SameLine(0.0f, m->gap > 0.0f ? m->gap : -1.0f);
            } else if (auto* s = reg.try_get<UISliderF>(e)) {
                bindSyncIn(l, &s->value, sizeof s->value);
                if (l.disabled)
                    ImGui::BeginDisabled();
                const bool changed = ImGui::SliderFloat(s->label.c_str(), &s->value, s->lo, s->hi, s->fmt.c_str());
                if (l.disabled)
                    ImGui::EndDisabled();
                bindWriteBack(l, &s->value, changed, sizeof s->value);
                fireChange(s->change_url, changed, e);
            } else if (auto* s = reg.try_get<UISliderI>(e)) {
                bindSyncIn(l, &s->value, sizeof s->value);
                if (l.disabled)
                    ImGui::BeginDisabled();
                const bool changed = ImGui::SliderInt(s->label.c_str(), &s->value, s->lo, s->hi);
                if (l.disabled)
                    ImGui::EndDisabled();
                bindWriteBack(l, &s->value, changed, sizeof s->value);
                fireChange(s->change_url, changed, e);
            } else if (auto* c = reg.try_get<UICheckbox>(e)) {
                bindSyncIn(l, &c->value, sizeof c->value);
                if (l.disabled)
                    ImGui::BeginDisabled();
                const bool changed = ImGui::Checkbox(c->label.c_str(), &c->value);
                if (l.disabled)
                    ImGui::EndDisabled();
                bindWriteBack(l, &c->value, changed, sizeof c->value);
                fireChange(c->change_url, changed, e);
            } else if (auto* c = reg.try_get<UIColorEdit>(e)) {
                bindSyncIn(l, c->value, sizeof c->value);
                if (l.disabled)
                    ImGui::BeginDisabled();
                const bool changed = ImGui::ColorEdit3(c->label.c_str(), c->value);
                if (l.disabled)
                    ImGui::EndDisabled();
                bindWriteBack(l, c->value, changed, sizeof c->value);
                fireChange(c->change_url, changed, e);
            } else if (auto* d = reg.try_get<UIDragV3>(e)) {
                bindSyncIn(l, d->value, sizeof d->value);
                if (l.disabled)
                    ImGui::BeginDisabled();
                const bool changed = ImGui::DragFloat3(d->label.c_str(), d->value, d->speed);
                if (l.disabled)
                    ImGui::EndDisabled();
                bindWriteBack(l, d->value, changed, sizeof d->value);
                fireChange(d->change_url, changed, e);
            } else if (auto* t = reg.try_get<UIText>(e)) {
                if (reg.try_get<Bind>(e))
                    drawBoundText(reg, l.r);
                else
                    ImGui::TextUnformatted(t->label.c_str());
                // w reserves a fixed box: an empty pad rides on the same line, so what follows starts at the same
                // x whether this line is "100/100" or "9/100"
                if (t->w > 0.0f) {
                    const float pad = t->w - ImGui::GetItemRectSize().x;
                    if (pad > 0.0f) {
                        ImGui::SameLine(0.0f, 0.0f);
                        ImGui::Dummy(ImVec2(pad, 0.0f));
                    }
                }
            } else if (auto* im = reg.try_get<UIImage>(e)) {
                // a bare glyph: Dummy reserves its box in the flow, then the draw list paints over that box,
                // centred on the text line so it sits beside a number rather than above or below it
                const ImTextureID tex = im->src.empty() ? 0 : uiLoadIcon(im->src);
                const UiIcon& ic = g_icons[im->src];
                const float ih = im->h > 0.0f ? im->h : (ic.h > 0 ? (float)ic.h : 16.0f);
                const float iw = im->w > 0.0f ? im->w : (ic.h > 0 ? (float)ic.w * (ih / (float)ic.h) : ih);
                ImGui::AlignTextToFramePadding();
                const ImVec2 p = ImGui::GetCursorScreenPos(); // before Dummy: after it, the cursor has moved on
                ImGui::Dummy(ImVec2(iw, ImGui::GetTextLineHeight()));
                if (tex)
                    ImGui::GetWindowDrawList()->AddImage(
                        tex, ImVec2{p.x, p.y + (ImGui::GetTextLineHeight() - ih) * 0.5f},
                        ImVec2{p.x + iw, p.y + (ImGui::GetTextLineHeight() + ih) * 0.5f}, ImVec2{0.0f, 1.0f},
                        ImVec2{1.0f, 0.0f});
            } else if (auto* b = reg.try_get<UIButton>(e)) {
                bool clicked = false;
                const ImTextureID icon = b->icon.empty() ? 0 : uiLoadIcon(b->icon);
                ImGui::BeginDisabled(!b->enabled); // an inert button still occupies its place in the row
                if (icon) {
                    // icon + label composite: transparent hit region, manual button background, then the
                    // image and text over it (ImGui::Button cannot host an image inside its rect). The
                    // PNG's alpha blends over the button color, so transparency just works.
                    const UiIcon& ic = g_icons[b->icon];
                    const ImVec2 pad = ImGui::GetStyle().FramePadding;
                    const ImVec2 tsz = ImGui::CalcTextSize(b->label.c_str());
                    // a sized cell is an icon well: the glyph fills it (minus padding) rather than sitting at
                    // text height, which is what lets a toolbar read as icons instead of shrunken labels
                    const float ih = b->h > 0.0f ? std::max(8.0f, b->h - 2.0f * pad.y) : 24.0f;
                    const float iw = ic.h ? (float)ic.w * (ih / (float)ic.h) : ih;
                    const ImVec2 fit{ tsz.x + iw + 3.0f * pad.x, std::max(tsz.y, ih) + 2.0f * pad.y };
                    // an explicit size keeps a toolbar uniform; the content then centres inside it
                    const ImVec2 sz{ b->w > 0.0f ? b->w : fit.x, b->h > 0.0f ? b->h : fit.y };
                    ImGui::InvisibleButton(b->label.c_str(), sz);
                    clicked = ImGui::IsItemClicked();
                    const bool hov = !b->enabled ? false : ImGui::IsItemHovered();
                    const bool act = !b->enabled ? false : ImGui::IsItemActive();
                    ImDrawList* dl = ImGui::GetWindowDrawList();
                    const ImVec2 p0 = ImGui::GetItemRectMin(), p1 = ImGui::GetItemRectMax();
                    const float rad = ImGui::GetStyle().FrameRounding;
                    dl->AddRectFilled(p0, p1,
                                      ImGui::GetColorU32(act ? ImGuiCol_ButtonActive
                                                             : hov ? ImGuiCol_ButtonHovered
                                                                   : ImGuiCol_Button),
                                      rad);
                    // cell hairline whenever the theme's border colour is visible: a game palette draws the
                    // grid, and an editor theme that sets one gets it too, which is not a bad look
                    const ImU32 hair = ImGui::GetColorU32(ImGuiCol_Border);
                    if (hair >> 24 != 0)
                        dl->AddRect(p0, p1, hair, rad, 0, 1.0f);
                    if (b->selected) // the active cell of a row: outline only, so the icon stays readable
                        dl->AddRect(p0, p1, ImGui::GetColorU32(ImGuiCol_CheckMark), rad, 0, 1.6f);
                    const float cy = (p0.y + p1.y) * 0.5f;
                    const float x0 = p0.x + std::max(pad.x, (sz.x - fit.x) * 0.5f);
                    // V-flipped uvs: stb loads top-down, Vulkan images are bottom-up
                    dl->AddImage(icon, ImVec2{ x0, cy - ih * 0.5f },
                                 ImVec2{ x0 + iw, cy + ih * 0.5f }, ImVec2{ 0.0f, 1.0f },
                                 ImVec2{ 1.0f, 0.0f });
                    dl->AddText(ImVec2{ x0 + pad.x + iw, cy - tsz.y * 0.5f },
                                ImGui::GetColorU32(b->enabled ? ImGuiCol_Text : ImGuiCol_TextDisabled),
                                b->label.c_str());
                    if (!b->badge.empty()) { // a count belongs to the cell, not to a widget beside it
                        const ImVec2 bs = ImGui::CalcTextSize(b->badge.c_str());
                        dl->AddText(ImVec2{ p1.x - bs.x - 4.0f, p1.y - bs.y - 2.0f },
                                    ImGui::GetColorU32(ImGuiCol_CheckMark), b->badge.c_str());
                    }
                } else {
                    clicked = ImGui::Button(b->label.c_str(), ImVec2(b->w, b->h));
                }
                ImGui::EndDisabled();
                if (clicked && g_buttonHook)
                    g_buttonHook(b->target_url, e);
                // the hook may have destroyed this widget (e.g. a tab rebuild): re-fetch before writing back
                if (auto* b2 = reg.try_get<UIButton>(e))
                    b2->pressed = ImGui::IsItemActive();
            } else if (auto* sec = reg.try_get<UISection>(e)) {
                if (sec->collapsible) {
                    if (ImGui::CollapsingHeader(sec->label.c_str()))
                        drawKids(e);
                } else {
                    ImGui::SeparatorText(sec->label.c_str());
                    drawKids(e);
                }
            }
        }
        ImGui::PopID();
    };
    drawKids = [&](entt::entity parent) {
        const auto v = orderKids(parent);
        for (entt::entity e : v)
            if (!reg.try_get<UITab>(e))
                drawWidget(e);
        bool barOpen = false;
        for (entt::entity e : v) {
            const auto* tab = reg.try_get<UITab>(e);
            if (!tab)
                continue;
            if (!barOpen) {
                ImGui::BeginTabBar("##tabs");
                barOpen = true;
            }
            if (ImGui::BeginTabItem(tab->label.c_str())) {
                drawKids(e);
                ImGui::EndTabItem();
            }
        }
        if (barOpen)
            ImGui::EndTabBar();
    };
    for (const UiFeed& f : feeds) {
        auto it = g_ctxs.find(f.canvas);
        if (it == g_ctxs.end())
            continue;
        UiCtx& c = it->second;
        ImGui::SetCurrentContext(c.ctx);
        ImGui::GetIO().DisplaySize = ImVec2(c.px.x, c.px.y);
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, f.down);
        if (f.wheel != 0.0f)
            ImGui::GetIO().AddMouseWheelEvent(0.0f, f.wheel);
        ImGui::GetIO().AddMousePosEvent(f.pos.x, f.pos.y);
        ImGui_ImplVulkan_NewFrame();
        ImGui::NewFrame();
        const entt::entity win = canvasWindow(reg, f.canvas);
        if (win != entt::null) {
            const UIWindow& cfg = reg.get<UIWindow>(win);
            ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
            ImGui::SetNextWindowSize(ImVec2(c.px.x, c.px.y), ImGuiCond_Always);
            ImGui::Begin(cfg.title.c_str(), nullptr, cfg.flags);
            drawKids(win);
            const ImVec2 wp = ImGui::GetWindowPos(), wsz = ImGui::GetWindowSize();
            strokePanel(ImGui::GetWindowDrawList(), wp, ImVec2{wp.x + wsz.x, wp.y + wsz.y}, themeFor(f.canvas));
            ImGui::End();
        }
        if (f.demo)
            ImGui::ShowDemoWindow(&g_demoOpen);
        ImGui::Render();
        // per-context: is a widget being pressed/dragged in this canvas right now?
        g_uiItemActive |= ImGui::IsAnyItemActive();
    }
}

void uiRender(entt::entity canvas, VkCommandBuffer cmd) {
    auto it = g_ctxs.find(canvas);
    if (it == g_ctxs.end())
        return;
    UiCtx& c = it->second;
    if (!c.fb || !c.rp || !g_h.canvasImage(canvas))
        return;
    ImGui::SetCurrentContext(c.ctx);
    VkImageMemoryBarrier bar{};
    bar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    bar.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    bar.dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    bar.srcQueueFamilyIndex = bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    bar.image = g_h.canvasImage(canvas);
    bar.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    bar.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &bar);
    VkClearValue bcv = {{0.0f, 0.0f, 0.0f, 0.0f}};
    VkRenderPassBeginInfo bpb{};
    bpb.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    bpb.renderPass = c.rp;
    bpb.framebuffer = c.fb;
    bpb.renderArea = {{0, 0}, {(uint32_t)c.px.x, (uint32_t)c.px.y}};
    bpb.clearValueCount = 1;
    bpb.pClearValues = &bcv;
    vkCmdBeginRenderPass(cmd, &bpb, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport vpt{0, (float)c.px.y, (float)c.px.x, -(float)c.px.y, 0, 1};
    vkCmdSetViewport(cmd, 0, 1, &vpt);
    VkRect2D sc{0, 0, (uint32_t)c.px.x, (uint32_t)c.px.y};
    vkCmdSetScissor(cmd, 0, 1, &sc);
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmd);
    vkCmdEndRenderPass(cmd);
    bar.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    bar.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    bar.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                          0, nullptr, 0, nullptr, 1, &bar);
}
