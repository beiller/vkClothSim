-- collider placement check: colliders.lua must decompose a loaded glTF and drop the hulls where the art actually
-- is - offset from the world origin, through a Parent chain, under a non-unit scale. Raycasts prove placement
-- rather than mere existence: hulls left at the model's origin would let a ray at the rock's own x/z reach the
-- ground plane untouched.

local colliders = require("scenes/colliders")

local ROCK_POS = { 4, 0, 0 } -- deliberately away from the origin
local ROCK_SCALE = 2.0
local SHACK_POS = { -8, 0, 0 } -- far enough from the rock that the two raycasts cannot confuse each other
local COMPAT_POS = { -20, 0, 0 } -- same model, compat form; far enough left that the shack's control ray misses it
local tick = 0
local checked = false

-- The model's root, found by walking up from a mesh node. "the first spawned entity without a Parent" is not it:
-- a glTF table also carries Parent-less material and texture nodes, so that test lands on whichever pairs() hands
-- over last - which is how this test once spent ten minutes decomposing nothing inside a script error loop.
local function modelRoot(spawned)
    local e
    for _, ent in pairs(spawned) do
        if scene.component(ent, "Geometry") then
            e = ent
            break
        end
    end
    for _ = 1, 32 do -- depth cap: a malformed chain must not hang the scene
        local p = e and scene.component(e, "Parent")
        if not p or not p.e then
            break
        end
        e = p.e
    end
    return e
end

function _on_ready(self)
    local ground = scene.entity("ground")
    scene.replace(ground, "Transform", { pos = { 0, -1, 0 } })
    local gShape = scene.entity()
    scene.replace(gShape, "BoxShape", { half = { 60, 1, 60 } })
    local gCol = scene.entity()
    scene.replace(gCol, "Collider", { shape = gShape })
    scene.replace(ground, "KinematicBody", { colliders = { gCol } })

    local ok, model = pcall(graphics.gltf, "local/adventure1/rock1.glb")
    t.check("gltf parsed", ok, tostring(model))
    if not ok then
        t.done()
        return
    end
    local spawned = scene.spawn(model)
    -- rock1 nests its mesh one level down, which is exactly the chain poseIn has to flatten
    local root = modelRoot(spawned)
    t.check("model root found", root ~= nil)
    if not root then
        t.done()
        return
    end
    scene.replace(root, "Transform", { pos = ROCK_POS, scale = { ROCK_SCALE, ROCK_SCALE, ROCK_SCALE } })

    local r = colliders.add(root, { maxHulls = 4 })
    print(string.format("COLCHK hulls=%d boxes=%d refused=%d", r.hulls, r.boxes, #r.skipped))
    t.check("rock decomposed into hulls", r.hulls >= 2, "hulls=" .. r.hulls)

    local kb = scene.component(root, "KinematicBody")
    t.check("static body carries the colliders", kb ~= nil and #kb.colliders == r.colliders,
            tostring(kb and #kb.colliders))

    -- bboxOnly: no CoACD at all, one box per mesh node. shack1 is exactly what this mode exists for - single-sided
    -- baked shells that decomposition will never accept - and it also proves the mode still costs no decomposition
    local okS, shack = pcall(graphics.gltf, "local/adventure1/shack1.glb")
    t.check("shack parsed", okS, tostring(shack))
    if okS then
        local sRoot = modelRoot(scene.spawn(shack)) -- a single-node model: here the root *is* the mesh node
        t.check("shack root found", sRoot ~= nil)
        scene.replace(sRoot, "Transform", { pos = SHACK_POS })
        local r2 = colliders.add(sRoot, { bboxOnly = true })
        print(string.format("COLCHK shack hulls=%d boxes=%d", r2.hulls, r2.boxes))
        t.check("bboxOnly runs no decomposition", r2.hulls == 0, "hulls=" .. r2.hulls)
        -- exactly one box per drawn node: a doubled-up collider list is easy to introduce and invisible in a frame
        local nMesh = #scene.find_components("Renderable", sRoot)
        t.check("one box per mesh node", r2.boxes == nMesh and nMesh >= 1,
                string.format("boxes=%d meshes=%d", r2.boxes, nMesh))
    end

    -- The compat loader (graphics.gltf(e, path), which is what scenes actually use) wires a model differently:
    -- Geometry lands on an unnamed resource entity behind Renderable.geom, so a module that looks only for
    -- Geometry under the root finds nothing and silently produces no colliders at all.
    local prop = scene.entity("compatShack")
    graphics.gltf(prop, "local/adventure1/shack1.glb")
    scene.replace(prop, "Transform", { pos = COMPAT_POS })
    local r3 = colliders.add(prop, { bboxOnly = true })
    print(string.format("COLCHK compat boxes=%d colliders=%d", r3.boxes, r3.colliders))
    t.check("compat-loaded model gets a collider", r3.boxes >= 1 and r3.colliders >= 1,
            string.format("boxes=%d colliders=%d", r3.boxes, r3.colliders))
end

function _physics(self, dt)
    tick = tick + 1
    if tick < 5 or checked then
        return
    end
    checked = true

    -- straight down through the rock: must stop on a hull well above the ground plane's top face (y = 0)
    local onRock = physics.raycast({ ROCK_POS[1], 6, ROCK_POS[3] }, { 0, -1, 0 }, 12)
    print(string.format("COLCHK rockHit=%s y=%s", tostring(onRock ~= nil),
                        onRock and string.format("%.3f", onRock.pos[2]) or "-"))
    t.check("ray hits the rock's hulls", onRock ~= nil and onRock.pos[2] > 0.3,
            onRock and string.format("y=%.3f", onRock.pos[2]) or "no hit")

    -- control: the same ray far from the model must reach the ground, so the check above cannot pass by accident
    local onGround = physics.raycast({ 40, 6, 0 }, { 0, -1, 0 }, 12)
    t.check("control ray reaches the ground", onGround ~= nil and math.abs(onGround.pos[2]) < 0.2,
            onGround and string.format("y=%.3f", onGround.pos[2]) or "no hit")

    -- and nothing may have landed at the model's origin: a hull left unflattened would sit there
    local atOrigin = physics.raycast({ 0, 6, 0 }, { 0, -1, 0 }, 12)
    t.check("no collider stranded at the origin", atOrigin ~= nil and math.abs(atOrigin.pos[2]) < 0.2,
            atOrigin and string.format("y=%.3f", atOrigin.pos[2]) or "no hit")

    -- the bboxOnly box must stand where the shack stands: through its footprint a ray stops high (the roof is
    -- ~4.6 m of geometry), while one clear of the footprint still reaches the ground
    local onShack = physics.raycast({ SHACK_POS[1], 8, SHACK_POS[3] }, { 0, -1, 0 }, 20)
    print(string.format("COLCHK shackHit=%s y=%s", tostring(onShack ~= nil),
                        onShack and string.format("%.3f", onShack.pos[2]) or "-"))
    t.check("bboxOnly box blocks the shack footprint", onShack ~= nil and onShack.pos[2] > 1.5,
            onShack and string.format("y=%.3f", onShack.pos[2]) or "no hit")
    local beside = physics.raycast({ SHACK_POS[1] - 6, 8, SHACK_POS[3] }, { 0, -1, 0 }, 20)
    t.check("ground stays open beside the shack", beside ~= nil and math.abs(beside.pos[2]) < 0.2,
            beside and string.format("y=%.3f", beside.pos[2]) or "no hit")

    -- the compat-loaded model must collide in its own footprint too
    local onCompat = physics.raycast({ COMPAT_POS[1], 8, COMPAT_POS[3] }, { 0, -1, 0 }, 20)
    t.check("compat model collides where it stands", onCompat ~= nil and onCompat.pos[2] > 1.5,
            onCompat and string.format("y=%.3f", onCompat.pos[2]) or "no hit")

    t.done()
end
