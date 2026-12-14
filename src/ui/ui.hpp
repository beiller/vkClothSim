#pragma once
#include "ecs.hpp"
#include <functional>
#include <string>
#include <vector>
#include <vulkan/vulkan.h>
#include <imgui.h>

struct UiHandles {
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice pdev = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    VkQueue queue = VK_NULL_HANDLE;
    int imageCount = 2;
    std::function<VkImage(entt::entity)> canvasImage;
};

void uiInit(const UiHandles& h);
void uiShutdown();
void uiSetButtonHook(std::function<void(const std::string&, entt::entity)> fn);
void uiSetChangeHook(std::function<void(const std::string&, entt::entity)> fn);

// true while any UI context has an active item this frame (a widget is being pressed/dragged); stepMouse
// uses it to freeze MouseInput so scene scripts don't see clicks that were meant for a widget
bool uiMouseItemActive();

// Default look for canvas contexts created after the call. ImGui keeps its style and font atlas per context,
// and a context is created lazily per canvas, so the spec is stored here and applied at context creation:
// windows that already exist keep the look they were built with.
struct UiTheme {
    std::string font;             // ttf/otf path, assets-root relative; empty = ImGui's bitmap default
    float fontPx = 16.0f;         // rasterized size in canvas pixels (one bitmap is baked per size)
    float rounding = 0.0f;        // window corner radius in px (and cell radius unless `frame` is set)
    float frame = -1.0f;          // cell/field corner radius in px; -1 = follow `rounding`
    float borderPx = 0.0f;        // panel outline width in px; >0 also strokes the soft glow just inside it
    float bg[4] = {0, 0, 0, 1};   // window background rgba; alpha < 1 lets the scene show through the panel
    float border[4] = {0, 0, 0, 0};   // panel outline and cell hairline rgba (alpha 0 = no hairlines)
    float accent[4] = {0, 0, 0, 0};   // the active-cell outline and badge text ("this one is selected")
    float btn[4] = {0, 0, 0, 0};      // cell fill; hover/active are brightenings of the same colour
    bool hasBg = false;
    bool hasPalette = false;      // border/accent/btn came in together: a game toolbar rather than an editor
};
void uiSetTheme(const UiTheme&, entt::entity canvas = entt::null);

struct UiFeed {
    entt::entity canvas = entt::null;
    ImVec2 pos{-1.0f, -1.0f};
    bool down = false;
    float wheel = 0.0f;
    bool demo = false;
};

// canvas target (FBO) must exist (GraphicsServer::uiEnsureTarget); called after it
void uiEnsureContext(const entt::registry& reg, entt::entity canvas, VkRenderPass rp, VkFramebuffer fb);
void uiFrame(entt::registry& reg, const std::vector<UiFeed>& feeds);
void uiRender(entt::entity canvas, VkCommandBuffer cmd);
