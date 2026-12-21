#pragma once

#include <cstdio>
#include <cstdlib>

// Process-wide engine switches, parsed once from the environment.
struct EngineOptions {
    bool validate = false;        // VK_VALIDATE: enable Vulkan validation layers
    bool tenBitSwapchain = false; // VKSIM_SWAPCHAIN_10BIT: prefer a 10-bit swapchain (macOS)
    bool noVsync = false;         // NO_VSYNC: pick an immediate/mailbox present mode
    bool profile = false;         // VKSIM_PROFILE: print per-frame timing
    float hitchMs = 25.0f;        // VKSIM_HITCH_MS: profile-only hitch log threshold
    int width = 0, height = 0;    // VKSIM_SIZE "WxH": window size override
};

inline const EngineOptions& engineOptions() {
    static const EngineOptions o = [] {
        EngineOptions r;
        r.validate = std::getenv("VK_VALIDATE") != nullptr;
        r.tenBitSwapchain = std::getenv("VKSIM_SWAPCHAIN_10BIT") != nullptr;
        r.noVsync = std::getenv("NO_VSYNC") != nullptr;
        r.profile = std::getenv("VKSIM_PROFILE") != nullptr;
        if (const char* hitch = std::getenv("VKSIM_HITCH_MS")) {
            const float value = std::atof(hitch);
            if (value > 0.0f)
                r.hitchMs = value;
        }
        if (const char* sz = std::getenv("VKSIM_SIZE")) {
            int w = 0, h = 0;
            if (std::sscanf(sz, "%dx%d", &w, &h) == 2 && w > 0 && h > 0) {
                r.width = w;
                r.height = h;
            }
        }
        return r;
    }();
    return o;
}
