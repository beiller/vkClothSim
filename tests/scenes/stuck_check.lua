-- Character movement / stuck-recovery check for char_ctrl's capsule-sweep locomotion:
--   A : a wall taller than a step must stop the capsule at its face, never let it cross;
--   A2: walking diagonally into that wall must slide along it, not stop dead;
--   B : a low box must still be walked onto (the sweep gate must not disable step-up);
--   C : teleporting inside a collider must not leave the character there (target probe + un-stick);
--   D : a volume that appears around the character must not trap it (un-stick / penetration recovery);
--   E : the real shack bbox collider (the reported case): walked into, never entered, still walked around;
--   F : a wall set at an angle - how the shacks sit now - is slid along rather than walked into and stalled;
--   G : pressed into an inside corner it stops there cleanly: no embedding, no un-stick fireworks.
-- Phases run on accumulated sim time: the physics hook's dt is the real frame delta (~4 ms headless).

-- The rig controller lives with the game assets, not in the test scene dir. require() is the engine's
-- asset-module loader and cannot reach that directory, so it comes in by path (the suite runs from the
-- repo root; loadfile returns nil rather than throwing when the path is wrong, hence the explicit error).
local function loadCtrl()
    local f = loadfile("assets/local/adventure1/char_ctrl.lua")
    if not f then
        error("assets/local/adventure1/char_ctrl.lua not found from the working directory")
    end
    return f()
end

local colliders = require("scenes/colliders")

local WALL_FACE, WALL_TOP = 5, 5     -- tall wall occupies x in [5,7], z in [-4,4]
local STEP_TOP, STEP_EDGE = 0.3, -6.5 -- low box: top y=0.3, near edge at z=-6.5
local SHACK_POS = { 0, 0, -14 }      -- real art: its bbox collider is ~4.9 x 5.9 m and 4.6 m tall
local ANG_YAW = math.rad(18)         -- the shacks are placed at a slight angle; that is what broke the old slide
local RADIUS, DROP = 0.35, 0.8

local ctrl, phase, tPhase, maxX, zStart, teleported = nil, 1, 0, -1e9, 0, false
local maxY, minZ, xStart, probe = -1e9, 1e9, 0, nil
local airT, ejects0 = 0, 0

-- Is the capsule inside anything at its current pose? Returns the deepest overlap (0 when free). Resting contact on
-- a surface is not "inside" - a solver keeps a few mm at most - so only real overlaps count. This is the assertion
-- that matters for every phase: the character may be stopped, it may slide, but it must never end up embedded. The
-- character's own bodies are excluded - the probe capsule sits exactly inside them.
local function embedded()
    local p = physics.penetration(probe, scene.get_pose(ctrl.rb).pos, { ctrl.rb, ctrl.ghost })
    if not p then
        return 0
    end
    return p[1].depth -- deepest first
end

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
    box("wall", { 6, WALL_TOP / 2, 0 }, { 1, WALL_TOP / 2, 4 })
    box("step", { 0, STEP_TOP / 2, -8 }, { 1.5, STEP_TOP / 2, 1.5 })

    -- F: a wall set at an angle, which is how the shacks are placed now. G: an inside corner to be pressed into.
    -- Both far off to the side so nothing else is in the way when the character slides a few metres along them.
    box("angwall", { 28, 1.5, -24 }, { 0.25, 1.5, 10 }, math.qaxis({ 0, 1, 0 }, ANG_YAW))
    box("cornerA", { 0, 1.5, -36 }, { 8, 1.5, 0.25 })
    box("cornerB", { -8, 1.5, -28.5 }, { 0.25, 1.5, 8 })

    -- A shape to ask "is the capsule inside anything right now?" with: the queries take a shape, not a body.
    probe = scene.entity()
    scene.replace(probe, "CapsuleShape", { radius = RADIUS, halfLen = 0.45 })

    local ok, cc = pcall(loadCtrl)
    t.check("char_ctrl loads", ok, tostring(cc))
    if not ok then
        t.done()
        return
    end
    ctrl = cc.new({ pos = { 0, DROP, 0 }, mass = 70 })

    -- Real art, not a stand-in: this bbox collider is exactly what the stuck report was about. Loaded with
    -- the compat loader (what scenes use) and given a box collider, same as the game does for props.
    local shack = scene.entity("shack")
    graphics.gltf(shack, "local/adventure1/shack1.glb")
    scene.replace(shack, "Transform", { pos = SHACK_POS })
    local r = colliders.add(shack, { bboxOnly = true })
    t.check("shack got a box collider", r.boxes >= 1, string.format("boxes=%d", r.boxes))
end

function _physics(self, dt)
    if not ctrl then
        return
    end
    tPhase = tPhase + dt

    if phase == 1 then -- A: run head-on into the tall wall
        local r = ctrl.update(dt, { 1, 0 }, false, true)
        maxX = math.max(maxX, scene.get_pose(ctrl.rb).pos[1])
        if tPhase > 3 then
            print(string.format("STUCKCHK A maxX=%.3f (face %.2f, allowed %.3f)", maxX, WALL_FACE,
                                WALL_FACE - RADIUS))
            t.check("A: capsule never crossed the wall face", maxX < WALL_FACE - RADIUS + 0.05,
                    string.format("maxX=%.3f", maxX))
            ctrl.teleport({ 0, DROP, -3 })
            zStart = -3
            phase, tPhase = 2, 0
        end
    elseif phase == 2 then -- A2: drive diagonally into the same wall
        ctrl.update(dt, { 1, 0.7 }, false, true)
        local q = scene.get_pose(ctrl.rb).pos
        if math.abs(q[3]) < 3.5 then -- only while still beside the wall: past its end, +X is open space
            maxX = math.max(maxX, q[1])
        end
        if tPhase > 3 then
            print(string.format("STUCKCHK A2 pos=%.3f,%.3f ztravel=%.3f (started at z=%.2f)",
                                q[1], q[3], q[3] - zStart, zStart))
            t.check("A2: diagonal approach slides along the wall", q[3] - zStart > 1.0,
                    string.format("ztravel=%.2f", q[3] - zStart))
            t.check("A2: sliding never crossed the wall face", maxX < WALL_FACE - RADIUS + 0.05,
                    string.format("maxX=%.3f", maxX))
            ctrl.teleport({ 0, DROP, -5 })
            phase, tPhase = 3, 0
        end
    elseif phase == 3 then -- B: walk onto the low box
        ctrl.update(dt, { 0, -1 }, false, false)
        local q = scene.get_pose(ctrl.rb).pos
        maxY, minZ = math.max(maxY, q[2]), math.min(minZ, q[3])
        if math.floor(tPhase * 4) > math.floor((tPhase - dt) * 4) then
            print(string.format("STUCKCHK B t=%.2f pos=%.2f,%.3f,%.2f", tPhase, q[1], q[2], q[3]))
        end
        if tPhase > 4 then
            print(string.format("STUCKCHK B maxY=%.3f (standing on the box = %.2f), minZ=%.2f (edge %.2f)",
                                maxY, STEP_TOP + DROP, minZ, STEP_EDGE))
            -- It walks on, across and off the far side inside one phase: what must hold is that it got up
            t.check("B: low box is walked onto", maxY > STEP_TOP + DROP - 0.15 and minZ < STEP_EDGE,
                    string.format("maxY=%.2f minZ=%.2f", maxY, minZ))
            ctrl.teleport({ 6, DROP, 0 }) -- straight into the wall
            teleported = true
            phase, tPhase = 4, 0
        end
    elseif phase == 4 then -- C: held against the wall from a teleport into it
        ctrl.update(dt, { 1, 0 }, false, false)
        if tPhase > 4 then
            local q = scene.get_pose(ctrl.rb).pos
            local inside = q[1] > WALL_FACE and q[1] < WALL_FACE + 2 and math.abs(q[3]) < 4
            print(string.format("STUCKCHK C pos=%.3f,%.3f,%.3f inside=%s", q[1], q[2], q[3], tostring(inside)))
            t.check("C: not left inside the wall after teleport + un-stick", teleported and not inside,
                    string.format("pos=%.2f,%.2f,%.2f", q[1], q[2], q[3]))
            ctrl.teleport({ -12, DROP, 6 })
            phase, tPhase = 5, 0
        end
    elseif phase == 5 then -- D: a volume appears around the character (it was shoved inside geometry)
        ctrl.update(dt, { 1, 0 }, false, false)
        if tPhase > 0.5 then
            box("trap", { -12, 2.5, 6 }, { 1, 2.5, 4 }) -- swallows the capsule where it stands
            phase, tPhase = 6, 0
        end
    elseif phase == 6 then
        ctrl.update(dt, { 1, 0 }, false, false)
        if tPhase > 3 then
            local q = scene.get_pose(ctrl.rb).pos
            local inside = math.abs(q[1] + 12) < 1 and math.abs(q[3] - 6) < 4
            print(string.format("STUCKCHK D pos=%.3f,%.3f,%.3f inside=%s", q[1], q[2], q[3], tostring(inside)))
            t.check("D: escapes a volume that closed around it", not inside,
                    string.format("pos=%.2f,%.2f,%.2f", q[1], q[2], q[3]))
            ctrl.teleport({ 0, DROP, -10 }) -- in front of the shack's +Z face (its box reaches z = -11.2)
            xStart, minZ = scene.get_pose(ctrl.rb).pos[1], 1e9
            phase, tPhase = 7, 0
        end
    elseif phase == 7 then -- E: walk into the real shack collider
        ctrl.update(dt, { 0, -1 }, false, true)
        local q = scene.get_pose(ctrl.rb).pos
        minZ = math.min(minZ, q[3])
        if tPhase > 3 then
            print(string.format("STUCKCHK E minZ=%.3f (box face z=-11.18: skin stop = -10.80, inside < -11.18)",
                                minZ))
            -- Crossing the face is the bug: inside a 4.6 m solid box nothing pushes the capsule back out
            t.check("E: never walks into the shack collider", minZ > -11.0, string.format("minZ=%.2f", minZ))
            phase, tPhase = 8, 0
        end
    elseif phase == 8 then -- E2: and it still gets around it
        ctrl.update(dt, { 1, -0.3 }, false, true)
        local q = scene.get_pose(ctrl.rb).pos
        if tPhase > 3 then
            print(string.format("STUCKCHK E2 pos=%.3f,%.3f (walked %.2f m along the shack)",
                                q[1], q[3], q[1] - xStart))
            t.check("E2: walks around the shack instead of sticking to it", q[1] - xStart > 2.0 and minZ > -11.0,
                    string.format("xtravel=%.2f minZ=%.2f", q[1] - xStart, minZ))
            ctrl.teleport({ 24, DROP, -24 }) -- facing the angled wall's broad face
            zStart, airT, ejects0 = -24, 0, ctrl.ejects or 0
            phase, tPhase = 9, 0
        end
    elseif phase == 9 then -- F: walk into a wall set at an angle (how the shacks sit now): slide down it
        local r = ctrl.update(dt, { 1, 0 }, false, true)
        local q = scene.get_pose(ctrl.rb).pos
        maxX = math.max(maxX, q[1])
        if not r.grounded then
            airT = airT + dt
        end
        if tPhase > 3 then
            local slide, depth = math.abs(zStart - q[3]), embedded()
            print(string.format("STUCKCHK F pos=%.3f,%.3f slide=%.3f (wall yawed %.0f deg) air=%.2f ejects=%d overlap=%.4f",
                                q[1], q[3], slide, math.deg(ANG_YAW), airT, ctrl.ejects or 0, depth))
            t.check("F: angled wall is slid along, not walked into and stopped", slide > 2.0,
                    string.format("slide=%.2f m", slide))
            t.check("F: never ends up inside the angled wall", depth < 0.05, string.format("overlap %.3f m", depth))
            t.check("F: sliding a wall does not trigger un-stick", (ctrl.ejects or 0) == ejects0,
                    string.format("%d ejects", (ctrl.ejects or 0) - ejects0))
            t.check("F: stayed on the floor while sliding", airT < 0.25, string.format("%.2f s airborne", airT))
            ctrl.teleport({ -3, DROP, -28 }) -- into the inside corner between cornerA and cornerB
            xStart, zStart, ejects0 = -3, -28, ctrl.ejects or 0
            phase, tPhase = 10, 0
        end
    elseif phase == 10 then -- G: pressed into a plain inside corner: stop there, cleanly
        ctrl.update(dt, { -1, -1 }, false, true)
        local q = scene.get_pose(ctrl.rb).pos
        if tPhase > 3 then
            local travelled = math.sqrt((q[1] - xStart) ^ 2 + (q[3] - zStart) ^ 2)
            local depth = embedded()
            print(string.format("STUCKCHK G pos=%.3f,%.3f travelled=%.2f ejects=%d overlap=%.4f", q[1], q[3],
                                travelled, ctrl.ejects or 0, depth))
            t.check("G: reached the corner rather than stopping short of it", travelled > 4.0,
                    string.format("%.2f m", travelled))
            t.check("G: never ends up inside the corner walls", depth < 0.05, string.format("overlap %.3f m", depth))
            t.check("G: a corner that cannot be slid does not trigger un-stick", (ctrl.ejects or 0) == ejects0,
                    string.format("%d ejects", (ctrl.ejects or 0) - ejects0))
            t.done()
            phase = 11
        end
    end
end
