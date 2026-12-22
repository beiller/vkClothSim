-- colliders: give a loaded model collision in place, from its own meshes (plain module - it creates shape and
-- collider entities only, never visuals). Point it at a spawned glTF and every mesh node under it is decomposed
-- into convex hulls (physics.convex_decompose / VHACD) that are dropped where the art actually is.
--
-- Why the offsets are flattened by hand: physics reads a Collider's own Transform as body-local
-- (RigidScene::colliderDescs), so it does not walk the Parent chain the way the renderer does. A mesh node buried
-- three levels down therefore has to arrive here with its chain composed into one body-local pose, or its collider
-- lands on the model's origin.
--
-- Scale is folded into the hull vertices rather than left in the transform: that stays correct through chains
-- that scale and rotate, and leaves Jolt free to apply the body's own scale to the whole compound.

local M = {}

-- Decomposition is by far the expensive part (seconds per mesh), and this codebase shares one Geometry entity
-- across every instance of a model, so hulls are memoised per mesh entity: 60 rocks cost one decomposition.
-- The cache lives as long as the Lua state, which is as long as the scene.
local hullCache = {}

function M.reset() hullCache = {} end

local function qid() return { 0, 0, 0, 1 } end

-- local pose of `e` in `root`'s frame: {pos, quat} plus the component-wise scale accumulated on the way down
-- (which the caller bakes into the hull points). Nil when e is not under root.
local function poseIn(root, e)
    local chain = {}
    local cur = e
    while cur and cur ~= root do
        local t = cur:get_component("Transform") or { pos = { 0, 0, 0 }, quat = qid(), scale = { 1, 1, 1 } }
        chain[#chain + 1] = { pos = t.pos or { 0, 0, 0 }, quat = t.quat or qid(), scale = t.scale or { 1, 1, 1 } }
        local p = cur:get_component("Parent")
        cur = p and p.e
        if cur == nil then return nil end -- reached the world root without meeting `root`
    end
    -- fold top-down: TRS composition, so scale applies before the rotation of its own node
    local pos, quat, scl = { 0, 0, 0 }, qid(), { 1, 1, 1 }
    for i = #chain, 1, -1 do
        local n = chain[i]
        pos = math.vadd(pos, math.qrot(quat, { n.pos[1] * scl[1], n.pos[2] * scl[2], n.pos[3] * scl[3] }))
        quat = math.qmul(quat, n.quat)
        scl = { scl[1] * n.scale[1], scl[2] * n.scale[2], scl[3] * n.scale[3] }
    end
    return { pos = pos, quat = quat, scale = scl }
end

-- a skinned mesh is posed by its skeleton every frame, so a static hull built from its bind pose would be wrong
-- the moment it animates; skip anything under a Skeleton
local function isSkinned(root, e)
    local cur = e
    while cur and cur ~= root do
        if cur:get_component("Skeleton") then return true end
        local p = cur:get_component("Parent")
        cur = p and p.e
    end
    return false
end

local function aabbOf(pos)
    local lo, hi = { 1e30, 1e30, 1e30 }, { -1e30, -1e30, -1e30 }
    for i = 1, #pos, 3 do
        for c = 1, 3 do
            local v = pos[i + c - 1]
            if v < lo[c] then lo[c] = v end
            if v > hi[c] then hi[c] = v end
        end
    end
    return lo, hi
end

-- Spawn one shape + collider pair under `root`'s body at the pose `p`. kind = "hull" | "box".
local function place(p, kind, data)
    local shape = scene.entity()
    if kind == "hull" then
        scene.replace(shape, "ConvexHullShape", { points = data })
    else
        scene.replace(shape, "BoxShape", { half = data })
    end
    local col = scene.entity()
    scene.replace(col, "Collider", { shape = shape })
    scene.replace(col, "Transform", { pos = p.pos, quat = p.quat })
    return col
end

-- Grow a running XZ bound (in root-local space) by one placed collider: its pose and half-extents. scatter.lua
-- wants this - a hand-placed building has to tell the field how much ground it claims, and the only place that
-- knows the art's extents is here. Rotated colliders contribute their turned corners, not their axes.
local function foldXZ(f, pos, quat, hx, hz)
    for _, s in ipairs({ { -1, -1 }, { 1, -1 }, { 1, 1 }, { -1, 1 } }) do
        local c = math.qrot(quat, { s[1] * hx, 0, s[2] * hz })
        local x, z = pos[1] + c[1], pos[3] + c[3]
        if x < f.minx then f.minx = x end
        if x > f.maxx then f.maxx = x end
        if z < f.minz then f.minz = z end
        if z > f.maxz then f.maxz = z end
    end
end

-- Which entity holds the mesh data for a drawn node. The two ways this engine loads a glTF differ here: the table
-- form (graphics.gltf(path) + scene.spawn) puts Geometry on the parented node itself, while the compat form
-- (graphics.gltf(node, path)) keeps Geometry on an unnamed resource entity and hangs a Renderable off the node -
-- so find_components("Geometry", root) alone finds nothing at all for compat-loaded models. Colliders follow what
-- is drawn, which means resolving Renderable.geom, and taking the pose from the node that sits in the hierarchy.
local function meshOf(node)
    if node:get_component("Geometry") then
        return node
    end
    local r = node:get_component("Renderable")
    local g = r and r.geom
    if g and g:get_component("Geometry") then -- a null geom ref is nil in handle mode
        return g
    end
end

-- Give every mesh under `root` a collider, attached to a body on root itself. opts:
--   maxHulls (8) / maxVertsPerHull (64) / threshold (0.05) - VHACD knobs, see physics.convex_decompose
--   resolution (100000), fillMode ("flood"/"raycast"/"surface"), shrinkWrap (true),
--   maxRecursionDepth (10), minEdgeLength (2) - additional VHACD speed/quality controls
--   mass (0) - >0 makes root a RigidBody carrying the hulls; 0 keeps it a static KinematicBody
--   layer (1) - collision object layer for the body
--   filter (nil) - fn(entity) -> bool (the drawn node), to keep colliders out of e.g. window glass
--   boxFallback (false) - one AABB box around a mesh that yielded no hulls. Off by default: a box around a hollow
--     building blocks the inside too, so it is worse than no collider at all. Clean the mesh instead.
--   bboxOnly (false) - skip VHACD and take one AABB box per mesh node. Fast and topology-proof, but it is a solid
--     block: fine for rocks and crates, wrong for anything you expect to walk inside.
--   report (true) - print the summary line
-- Returns {colliders = n, hulls = n, boxes = n, skipped = {meshName...}, footprint = {minx, maxx, minz, maxz} | nil}.
-- footprint is the XZ bound of everything it just placed, in root-local metres (so a caller can register it as a
-- keep-out area for scatter.lua); nil when no collider was placed. The root's own scale is NOT folded in - Jolt
-- applies that to the body, so multiply by Transform.scale to get world extents.
function M.add(root, opts)
    opts = opts or {}
    local mass, layer = opts.mass or 0, opts.layer or 1
    local cols, hullCount, boxCount, skipped = {}, 0, 0, {}
    local foot = { minx = math.huge, maxx = -math.huge, minz = math.huge, maxz = -math.huge }

    -- every drawn node under root, whether its mesh sits on the node or behind Renderable.geom
    for _, node in ipairs(scene.find_components("Renderable", root)) do
        local meshEnt = meshOf(node)
        if meshEnt and not isSkinned(root, node) and (not opts.filter or opts.filter(node)) then
            local p = poseIn(root, node)
            local geo = meshEnt:get_component("Geometry")
            if p and geo and geo.pos then
                local s = p.scale
                -- bboxOnly exists to skip VHACD entirely: it is the slow part (seconds per mesh), so a caller who
                -- only wants a rough blocker never waits for decomposition
                local hulls = {}
                if not opts.bboxOnly then
                    -- keyed on the mesh entity's id plus the knobs that change the answer: instances of one shared
                    -- mesh decompose once, and a second call with different settings cannot reuse the wrong hulls
                    local meshId = type(meshEnt) == "userdata" and meshEnt.id or meshEnt
                    local key = table.concat({
                        meshId, opts.maxHulls or 8, opts.maxVertsPerHull or 64, opts.threshold or 0.05,
                        opts.resolution or 100000, opts.fillMode or "flood", tostring(opts.shrinkWrap ~= false),
                        opts.maxRecursionDepth or 10, opts.minEdgeLength or 2
                    }, ":")
                    hulls = hullCache[key]
                    if not hulls then
                        local decompOpts = {
                            resolution = opts.resolution,
                            fillMode = opts.fillMode,
                            shrinkWrap = opts.shrinkWrap,
                            maxRecursionDepth = opts.maxRecursionDepth,
                            minEdgeLength = opts.minEdgeLength
                        }
                        hulls = physics.convex_decompose(meshEnt, opts.maxHulls or 8, opts.maxVertsPerHull or 64,
                                                         opts.threshold or 0.05, decompOpts)
                        hullCache[key] = hulls -- empty is cached too: a doomed mesh is not retried per instance
                    end
                end
                for _, src in ipairs(hulls) do
                    -- copy before baking, or the cached list stops being in mesh space for the next instance
                    local h = { table.unpack(src) }
                    for i = 1, #h, 3 do
                        h[i], h[i + 1], h[i + 2] = h[i] * s[1], h[i + 1] * s[2], h[i + 2] * s[3]
                    end
                    cols[#cols + 1] = place(p, "hull", h)
                    hullCount = hullCount + 1
                    -- the hull's extent sits wherever its points are, not at the node origin
                    local hlo, hhi = aabbOf(h)
                    foldXZ(foot, math.vadd(p.pos, { (hlo[1] + hhi[1]) * 0.5, (hlo[2] + hhi[2]) * 0.5,
                                                    (hlo[3] + hhi[3]) * 0.5 }), p.quat,
                           (hhi[1] - hlo[1]) * 0.5, (hhi[3] - hlo[3]) * 0.5)
                end

                -- in bboxOnly the box is the whole collider; otherwise it only stands in where VHACD failed to
                -- produce hulls, and that case is worth naming rather than quietly shipping a mismatched collider
                if opts.bboxOnly or #hulls == 0 then
                    if not opts.bboxOnly then skipped[#skipped + 1] = scene.name(node) or "?" end
                    if opts.bboxOnly or opts.boxFallback then
                        local lo, hi = aabbOf(geo.pos)
                        -- a single-sided wall is flat: Jolt wants a non-degenerate box, so keep a skin of thickness
                        local half = { math.max((hi[1] - lo[1]) * 0.5 * s[1], 0.01),
                                       math.max((hi[2] - lo[2]) * 0.5 * s[2], 0.01),
                                       math.max((hi[3] - lo[3]) * 0.5 * s[3], 0.01) }
                        local mid = math.qrot(p.quat, { (lo[1] + hi[1]) * 0.5 * s[1],
                                                        (lo[2] + hi[2]) * 0.5 * s[2],
                                                        (lo[3] + hi[3]) * 0.5 * s[3] })
                        cols[#cols + 1] = place({ pos = math.vadd(p.pos, mid), quat = p.quat }, "box", half)
                        boxCount = boxCount + 1
                        foldXZ(foot, math.vadd(p.pos, mid), p.quat, half[1], half[3])
                    end
                end
            end
        end
    end

    local body = mass > 0 and "RigidBody" or "KinematicBody"
    local have = root:get_component(body)
    local all = {}
    for _, c in ipairs(have and have.colliders or {}) do all[#all + 1] = c end -- append, never clobber
    for _, c in ipairs(cols) do all[#all + 1] = c end
    if #all == 0 then
        -- scene.replace rejects a body with no colliders, and a script that errors in _on_ready is re-run every
        -- frame (only the first error is reported) - so an unhandled one here would decompose this model forever.
        -- Leave the entity exactly as it was and say why instead.
        if opts.report ~= false then
            print("colliders: nothing to collide with on " .. tostring(scene.name(root)) .. ", body left alone")
        end
        return { colliders = 0, hulls = hullCount, boxes = boxCount, skipped = skipped }
    end
    if mass > 0 then
        scene.replace(root, "RigidBody", { mass = mass, colliders = all, layer = layer })
    else
        scene.replace(root, "KinematicBody", { colliders = all, layer = layer })
    end

    if opts.report ~= false then
        print(string.format("colliders: %s -> %d hulls + %d boxes on %s%s", body, hullCount, boxCount,
                            tostring(scene.name(root)), #skipped > 0 and (", " .. #skipped .. " mesh(es) refused") or ""))
    end
    return { colliders = #all, hulls = hullCount, boxes = boxCount, skipped = skipped,
             footprint = foot.maxx > foot.minx and foot or nil }
end

return M
