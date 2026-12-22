#pragma once
#include "physics/physics_server.hpp"
#include "script/scene_script.hpp"
#include "vk/graphics_server.hpp"
#include "xr/xr_backend.hpp"
#include <cstdio>
#include <entt/entt.hpp>
#include <memory>
#include <string>

class VkApp;

struct PhaseMs {
    float poll = 0.0f;  // events, render-extent changes, scene loads
    float cpu = 0.0f;   // scripts + sim glue (jolt/skel/soft taken out)
    float stall = 0.0f; // parked on the slot fence: the GPU is behind the CPU
    float jolt = 0.0f;
    float skel = 0.0f;
    float sim = 0.0f;     // soft-body CPU
    float render = 0.0f;  // CPU render/UI phase, including preparation and submission
    float acquire = 0.0f; // swapchain image acquisition
    float present = 0.0f; // vkQueuePresentKHR
    float wait = 0.0f;    // blocked on the display: xrWaitFrame or the vsync pacing sleep
    float other = 0.0f;   // frame time not covered by the phases above
    float gpu = 0.0f;     // separate GPU span from timestamp queries (VKSIM_PROFILE)

    float workedMs() const {
        return poll + cpu + stall + jolt + skel + sim + render + acquire + present + wait;
    }
    float accountedMs() const { return workedMs() + other; }
    PhaseMs averaged(float divisor) const {
        PhaseMs r = *this;
        r.poll /= divisor;
        r.cpu /= divisor;
        r.stall /= divisor;
        r.jolt /= divisor;
        r.skel /= divisor;
        r.sim /= divisor;
        r.render /= divisor;
        r.acquire /= divisor;
        r.present /= divisor;
        r.wait /= divisor;
        r.other /= divisor;
        r.gpu /= divisor;
        return r;
    }
};

struct ScriptMs {
    float ready = 0.0f, animate = 0.0f, physics = 0.0f, trigger = 0.0f, ui = 0.0f;
    bool enabled = false;
    void reset() { ready = animate = physics = trigger = ui = 0.0f; }
};

struct Engine {
    entt::registry reg;
    VkApp* app = nullptr;
    PhysicsServer physics;
    GraphicsServer graphics;
    std::unique_ptr<IXrBackend> xr;
    SceneScript script;
    bool hasDevice = false;
    bool hasWindow = false;
    float fps = 0.0f;
    float frameMs = 0.0f;
    float lastFrameMs = 0.0f;
    float maxFrameMs = 0.0f;
    int gpuFrames = 0;
    int draws = 0, shadowDraws = 0, instances = 0, shadowInstances = 0, entities = 0;
    PhaseMs phase;
    ScriptMs scriptMs;
    bool showDemo = false;
    int uiSeq = 0;
    bool xrSession = false;
    bool legacyEntities = false;
    std::string pendingScene;
    std::string scenePath;
    std::string loadError;
    std::string perfText;
};

inline void writePerfText(Engine& w) {
    char buf[1024];
    char gpu[64];
    const float fps = w.fps > 1.0f ? w.fps : 1.0f;
    const float frameMs = w.frameMs > 0.0f ? w.frameMs : (w.lastFrameMs > 0.0f ? w.lastFrameMs : 1000.0f / fps);
    if (w.gpuFrames > 0)
        std::snprintf(gpu, sizeof(gpu), "%6.1f ms (separate)", w.phase.gpu);
    else
        std::snprintf(gpu, sizeof(gpu), "-- (set VKSIM_PROFILE=1)");
    std::snprintf(buf, sizeof(buf),
                  "%.1f fps  %.1f ms avg | last %.1f max %.1f\n"
                  "poll  %6.1f\n"
                  "cpu   %6.1f\n"
                  "stall %6.1f\n"
                  "jolt  %6.1f\n"
                  "skel  %6.1f\n"
                  "sim   %6.1f\n"
                  "rec   %6.1f\n"
                  "present %5.1f\n"
                  "wait  %6.1f\n"
                  "acq   %6.1f\n"
                  "other %6.1f\n"
                  "sum   %6.1f / %.1f ms\n"
                  "gpu   %s\n"
                  "draws %d+%d inst %d+%d ent %d",
                  w.fps, frameMs, w.lastFrameMs, w.maxFrameMs, w.phase.poll, w.phase.cpu, w.phase.stall, w.phase.jolt,
                  w.phase.skel, w.phase.sim, w.phase.render, w.phase.present, w.phase.wait, w.phase.acquire,
                  w.phase.other, w.phase.accountedMs(), frameMs, gpu, w.draws, w.shadowDraws, w.instances,
                  w.shadowInstances, w.entities);
    w.perfText = buf;
}
