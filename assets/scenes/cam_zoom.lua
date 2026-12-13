-- cam_zoom: mouse-wheel fov zoom, shared by the fly-cam (scenes/camera) and any scene that drives its
-- own camera. Up = tighter; clamped to the Camera slider range so a bound fovDeg slider stays in sync.

local M = {}

local kFovMin, kFovMax, kDegPerTick = 10.0, 120.0, 0.1

function M.apply(cameraEntity, wheel)
    if not wheel or wheel == 0 then
        return
    end
    local camc = scene.component(cameraEntity, "Camera")
    camc.fovDeg = math.max(kFovMin, math.min(kFovMax, camc.fovDeg - wheel * kDegPerTick))
end

return M
