-- Fog knobs: the scene "set" path reaches RenderSettings (a wrong field name there fails the load), the
-- untouched knobs keep the defaults the shaders were tuned against, and a scene.set write survives. Rendering
-- cannot be asserted headless; assets/scenes/fog.json is the visual case.
--
-- The assertions run on the first physics tick, not _on_ready: the json applies "set" after the objects (and
-- their scripts) exist, so an _on_ready probe still sees component defaults.

local checked = false

function _physics()
    if checked then
        return
    end
    checked = true
    t.eq("fog enabled through set", scene.get("settings.RenderSettings.fogEnable"), 1)
    t.eq("density through set", scene.get("settings.RenderSettings.fogDensity"), 0.05)
    t.eq("g through set", scene.get("settings.RenderSettings.fogG"), -0.25)
    t.eq("resolution scale through set", scene.get("settings.RenderSettings.fogResolutionScale"), 4)
    -- defaults: off, so every scene written before the pass exists renders exactly as it did
    t.eq("albedo r default", scene.get("settings.RenderSettings.fogAlbedo")[1], 0.80)
    t.eq("albedo b default", scene.get("settings.RenderSettings.fogAlbedo")[3], 0.90)
    t.eq("sun mul default", scene.get("settings.RenderSettings.fogSunMul"), 1)
    t.eq("light mul default", scene.get("settings.RenderSettings.fogLightMul"), 1)
    -- dome in-scatter defaults on: at 0 a sun-shadowed column has nothing to scatter and renders black
    t.eq("ambient default", scene.get("settings.RenderSettings.fogAmbient"), 1)
    scene.set("settings.RenderSettings.fogAmbient", 0.25)
    t.eq("ambient write back", scene.get("settings.RenderSettings.fogAmbient"), 0.25)
    scene.set("settings.RenderSettings.fogDensity", 0.125)
    t.eq("density write back", scene.get("settings.RenderSettings.fogDensity"), 0.125)
    t.done()
end
