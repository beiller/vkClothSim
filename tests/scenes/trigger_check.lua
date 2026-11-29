-- trigger (sensor) volumes: KinematicBody.sensor fires _on_trigger_enter/_on_trigger_exit on the
-- zone's script when a body crosses the boundary; no collision response. The zone floats above the
-- ground: coplanar faces against solid geometry produce phantom zero-depth contacts.
local function box(name, pos, half, comp, fields)
    local shape = scene.entity()
    scene.replace(shape, "BoxShape", { half = half })
    local col = scene.entity()
    scene.replace(col, "Collider", { shape = shape })
    local e = scene.entity(name)
    scene.replace(e, "Transform", { pos = pos })
    fields.colliders = { col }
    scene.replace(e, comp, fields)
    return e
end

local tick = 0
local ball, zoneInst

function _on_ready(self)
    box("ground", { 0, -0.5, 0 }, { 6, 0.5, 6 }, "KinematicBody", {})
    local zone = scene.get_entity("zone")
    local shape = scene.entity()
    scene.replace(shape, "BoxShape", { half = { 1, 0.8, 1 } }) -- y in [0.5, 2.1]: clear of the ground
    local col = scene.entity()
    scene.replace(col, "Collider", { shape = shape })
    scene.replace(zone, "Transform", { pos = { 0, 1.3, 0 } })
    scene.replace(zone, "KinematicBody", { colliders = { col }, sensor = true })
    zoneInst = scene.attach_script(zone, "trigger_zone")
    local sshape = scene.entity()
    scene.replace(sshape, "SphereShape", { radius = 0.3 })
    local scol = scene.entity()
    scene.replace(scol, "Collider", { shape = sshape })
    ball = scene.entity("ball")
    scene.replace(ball, "Transform", { pos = { -2, 1, 0 } })
    scene.replace(ball, "RigidBody", { mass = 1, colliders = { scol } })
end

function _physics(self, dt)
    tick = tick + 1
    if tick == 2 then -- bodies exist after the first project()
        scene.set("ball.RigidBody.impulse", { 8, 0, 0 }) -- v = 8 m/s along +x; crosses in ~tick 21, out ~tick 100
    end
    if tick == 15 then
        t.check("no enter before the ball reaches the zone", zoneInst.entered == nil)
    end
    if tick == 60 then
        t.check("enter fired as the ball crossed in", zoneInst.entered ~= nil)
        t.check("enter names the ball", zoneInst.entered == ball)
        t.check("no exit yet (ball still inside)", zoneInst.exited == nil)
    end
    if tick == 150 then
        t.check("exit fired as the ball crossed out", zoneInst.exited ~= nil)
        t.eq("exactly one enter", zoneInst.enterCount, 1)
        t.eq("exactly one exit", zoneInst.exitCount, 1)
    end
    if tick == 300 then -- ball has landed and rests on the solid (non-sensor) ground
        t.eq("solid ground contact raises no trigger events", zoneInst.enterCount + zoneInst.exitCount, 2)
        t.done()
    end
end
