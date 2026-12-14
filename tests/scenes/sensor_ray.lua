-- Does physics.raycast hit sensor bodies today? Two identical spheres, one KinematicBody{sensor=true} and one
-- not; the casts run after the bodies exist (a body emplaced in _on_ready is not in the world that frame - which
-- is how this first read as "sensors are ignored").

local TICKS = 0

local function sphere(name, pos, sensor)
    local shp = scene.entity()
    scene.replace(shp, "SphereShape", { radius = 0.45 })
    local col = scene.entity()
    scene.replace(col, "Collider", { shape = shp })
    local e = scene.entity(name)
    scene.replace(e, "Transform", { pos = pos })
    scene.replace(e, "KinematicBody", { colliders = { col }, sensor = sensor })
    return e
end

function _on_ready(self)
    sphere("solid", { 0, 1, -3 }, false)
    sphere("trigger", { 3, 1, -3 }, true)
end

function _physics(self, dt)
    TICKS = TICKS + 1
    if TICKS ~= 5 then
        return
    end

    local solid = physics.raycast({ 0, 1, -8 }, { 0, 0, 1 }, 8)
    local sensor = physics.raycast({ 3, 1, -8 }, { 0, 0, 1 }, 8)
    print(string.format("RAYCHK solid=%s (dist %s)", tostring(solid ~= nil),
                        solid and string.format("%.2f", solid.dist) or "-"))
    print(string.format("RAYCHK sensor=%s (dist %s)", tostring(sensor ~= nil),
                        sensor and string.format("%.2f", sensor.dist) or "-"))

    -- expected today: both hit. A trigger volume is an overlap region, so a trace should pass through it.
    t.check("solid sphere is hit by a raycast", solid ~= nil)
    t.check("sensor sphere is NOT hit by a raycast", sensor == nil,
            sensor and string.format("hit at dist %.2f", sensor.dist) or "no hit")
    t.done()
end
