-- physics.shape_cast / physics.penetration: the queries char_ctrl drives locomotion with.
-- What has to hold for move-and-slide to work off them:
--   * the sweep stops at the shape's real radius, not at its centre;
--   * it returns the surface normal, including off a face that is angled to the axes (rotated shack);
--   * it returns every body touched, so a floor contact at fraction 0 cannot hide the wall further along;
--   * sensor volumes are swept through, never treated as geometry;
--   * penetration still answers when the shape is inside geometry, where every sweep reports fraction 0.

local TICKS = 0
local R, HL = 0.35, 0.45 -- the character capsule dimensions these queries will be driven with
local wallA, caps = nil, nil

local function box(name, pos, half, quat)
    local shp = scene.entity()
    scene.replace(shp, "BoxShape", { half = half })
    local col = scene.entity()
    scene.replace(col, "Collider", { shape = shp })
    local e = scene.entity(name)
    scene.replace(e, "Transform", { pos = pos, quat = quat or { 1, 0, 0, 0 } })
    scene.replace(e, "KinematicBody", { colliders = { col } })
    return e
end

function _on_ready(self)
    box("ground", { 0, -1, 0 }, { 40, 1, 40 })
    -- wall face at x = 1.8; the yawed one is a stand-in for the angled shacks
    wallA = box("wallA", { 2, 1, 0 }, { 0.2, 1, 2 })
    box("wallB", { 2, 1, -6 }, { 0.2, 1, 2 }, math.qaxis({ 0, 1, 0 }, math.rad(20)))

    local sph = scene.entity()
    scene.replace(sph, "SphereShape", { radius = 0.45 })
    local scol = scene.entity()
    scene.replace(scol, "Collider", { shape = sph })
    local trig = scene.entity("trigger")
    scene.replace(trig, "Transform", { pos = { 1, 1, -3 } })
    scene.replace(trig, "KinematicBody", { colliders = { scol }, sensor = true })

    -- A bare shape entity: the sweep queries need a shape, not a body. This is what the character passes
    -- (its own capsule), so the sweep uses exactly the volume the physics body has.
    caps = scene.entity()
    scene.replace(caps, "CapsuleShape", { radius = R, halfLen = HL })
end

function _physics(self, dt)
    TICKS = TICKS + 1
    if TICKS ~= 5 then
        return
    end

    -- 1. straight at the axis-aligned wall: contact when the capsule surface reaches x = 1.8, i.e. centre at 1.45
    local hits = physics.shape_cast(caps, { 0, 1, 0 }, { 1, 0, 0 }, 3)
    local stop = hits and hits[1].fraction * 3 or -1
    print(string.format("SWEEP wallA fraction=%s stop_x=%s nx=%s", hits and string.format("%.3f", hits[1].fraction) or "-",
                        string.format("%.3f", stop), hits and string.format("%.3f", hits[1].normal[1]) or "-"))
    t.check("sweep stops at the capsule surface, not its centre", math.abs(stop - (1.8 - R)) < 0.05,
            string.format("stopped at x=%.3f, expected %.3f", stop, 1.8 - R))
    t.check("sweep normal faces back at the shape", hits and hits[1].normal[1] < -0.9,
            hits and string.format("nx=%.3f", hits[1].normal[1]) or "no hit")
    t.check("sweep reports the obstacle's entity", hits and hits[1].entity == wallA)

    -- 2. angled face: the normal must come back tilted ~20 deg, which is what makes sliding work there
    local b = physics.shape_cast(caps, { 0, 1, -6 }, { 1, 0, 0 }, 3)
    print(string.format("SWEEP wallB nx=%s nz=%s", b and string.format("%.3f", b[1].normal[1]) or "-",
                        b and string.format("%.3f", b[1].normal[3]) or "-"))
    t.check("angled wall returns an angled normal", b and b[1].normal[1] < -0.85 and math.abs(b[1].normal[3]) > 0.2,
            b and string.format("n=(%.2f,%.2f)", b[1].normal[1], b[1].normal[3]) or "no hit")

    -- 3. a trigger volume is not geometry
    t.check("sensor volume is swept through", physics.shape_cast(caps, { 0, 1, -3 }, { 1, 0, 0 }, 3) == nil)
    -- 4. nothing above us
    t.check("free sweep returns nothing", physics.shape_cast(caps, { 0, 3, 0 }, { 0, 1, 0 }, 5) == nil)

    -- 5. grazing the floor must not hide the wall: all hits are returned, nearest first
    local graze = physics.shape_cast(caps, { -2, HL + R, 0 }, { 1, 0, 0 }, 3.5)
    local sawWall, ordered, floorAt0 = false, true, nil
    for i = 1, graze and #graze or 0 do
        if graze[i].entity == wallA then
            sawWall = true
        end
        if graze[i].normal[2] > 0.9 and graze[i].fraction < 0.01 then
            floorAt0 = graze[i].depth
        end
        if i > 1 and graze[i].fraction < graze[i - 1].fraction then
            ordered = false
        end
    end
    print(string.format("SWEEP grazing floor: n=%s wall_seen=%s floor_depth=%s", tostring(graze and #graze or 0),
                        tostring(sawWall), floorAt0 and string.format("%.5f", floorAt0) or "none"))
    t.check("a sweep that grazes the floor still reports the wall beyond it", sawWall,
            "wall missing from " .. tostring(graze and #graze or 0) .. " hits")
    t.check("hits come back nearest first", ordered)

    -- 6. inside geometry: the only query that still tells us anything
    local pen = physics.penetration(caps, { 2, 1, 0 })
    print(string.format("PENETRATE inside wallA depth=%s dir=(%s,%s)", pen and string.format("%.3f", pen[1].depth) or "-",
                        pen and string.format("%.2f", pen[1].dir[1]) or "-",
                        pen and string.format("%.2f", pen[1].dir[3]) or "-"))
    t.check("overlap inside a wall reports push-out", pen and pen[1].depth > 0.1 and math.abs(pen[1].dir[1]) > 0.9,
            pen and string.format("depth=%.3f dir.x=%.2f", pen[1].depth, pen[1].dir[1]) or "no overlap")
    t.check("a free pose reports no overlap", physics.penetration(caps, { 0, 3, 0 }) == nil)

    t.done()
end
