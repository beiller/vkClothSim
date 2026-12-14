-- Does a SENSOR volume block the new movement probes? A char_factory hitbox is a sensor sphere of radius
-- 0.45 that follows a character's hand; here it is simply parked in front of the walking capsule, as it is
-- around a dead enemy's hand. If physics.raycast reports sensors, the gate treats it as a wall.
local ctrl = nil
local tick = 0

local function box(name, pos, half)
    local shp = scene.entity()
    scene.replace(shp, "BoxShape", { half = half })
    local col = scene.entity()
    scene.replace(col, "Collider", { shape = shp })
    local e = scene.entity(name)
    scene.replace(e, "Transform", { pos = pos })
    scene.replace(e, "KinematicBody", { colliders = { col } })
end

function _on_ready(self)
    box("ground", { 0, -1, 0 }, { 40, 1, 40 })
    local ok, cc = pcall(function() return assert(loadfile("assets/local/adventure1/char_ctrl.lua"))() end)
    t.check("char_ctrl loads", ok, tostring(cc))
    if not ok then
        t.done()
        return
    end
    ctrl = cc.new({ pos = { 0, 0.8, 6 }, mass = 70 })

    -- the sensor, exactly as hitbox.lua builds it: a sphere on its own entity, KinematicBody.sensor = true
    local shp = scene.entity()
    scene.replace(shp, "SphereShape", { radius = 0.45 })
    local col = scene.entity()
    scene.replace(col, "Collider", { shape = shp })
    local sensor = scene.entity("sensorHitbox")
    scene.replace(sensor, "Transform", { pos = { 0, 0.7, 4.2 } }) -- 1.8 m ahead, at chest height
    scene.replace(sensor, "KinematicBody", { colliders = { col }, sensor = true })
end

function _physics(self, dt)
    if not ctrl then
        return
    end
    tick = tick + 1
    ctrl.update(dt, { 0, -1 }, false, false) -- walk straight at it: a sensor must not stop anyone
    if tick % 60 == 0 then
        print(string.format("SENSORDBG t=%d z=%.2f", tick, scene.get_pose(ctrl.rb).pos[3]))
    end
    if tick == 1200 then -- ~5 s of sim: the physics hook runs at 240 Hz, 4 ticks per virtual frame
        local z = scene.get_pose(ctrl.rb).pos[3]
        -- started at z=6 walking -Z at 2 m/s; the sensor spans z=3.75..4.65, so a character that walks
        -- through it (correct: an overlap region is not geometry) ends up well behind it
        print(string.format("SENSORDBG final z=%.2f (sensor spans z=3.75..4.65)", z))
        t.check("a sensor volume does not block movement", z < 0.0, string.format("z=%.2f", z))
        t.done()
    end
end
