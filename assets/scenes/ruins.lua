local M = {}
local colliders = require("scenes/colliders")

local STONE_PIVOT_X = 7.45
local STONE_PIVOT_Z = -0.16

local function prepareNodes(nodes)
    for _, node in pairs(nodes) do
        node.Renderable = nil
        node.Parent = nil
        if node.Transform then
            node.Transform.pos = { 0, 0, 0 }
            node.Transform.quat = { 0, 0, 0, 1 }
            node.Transform.scale = { 1, 1, 1 }
        end
    end
end

local function loadLibrary()
    local raw = graphics.gltf("local/adventure1/ruins_lib.glb")
    prepareNodes(raw)
    return scene.spawn(raw)
end

local function appendPose(poses, x, y, z, q, scale)
    poses[#poses + 1] = x
    poses[#poses + 1] = y
    poses[#poses + 1] = z
    poses[#poses + 1] = q[1]
    poses[#poses + 1] = q[2]
    poses[#poses + 1] = q[3]
    poses[#poses + 1] = q[4]
    poses[#poses + 1] = scale
    poses[#poses + 1] = scale
    poses[#poses + 1] = scale
end

local function yaw(angle)
    return math.qaxis({ 0, 1, 0 }, angle)
end

local function addCollisionInstances(geometry, poses, name, material, collisionOptions)
    local root = scene.entity(name .. "_collision")
    scene.replace(root, "Transform", {
        pos = { 0, 0, 0 },
        quat = { 0, 0, 0, 1 },
        scale = { 1, 1, 1 }
    })
    local index = 0
    for i = 1, #poses, 10 do
        index = index + 1
        local child = scene.entity(string.format("%s_collision_%d", name, index))
        scene.replace(child, "Transform", {
            pos = { poses[i], poses[i + 1], poses[i + 2] },
            quat = { poses[i + 3], poses[i + 4], poses[i + 5], poses[i + 6] },
            scale = { poses[i + 7], poses[i + 8], poses[i + 9] }
        })
        scene.replace(child, "Renderable", { geom = geometry, visible = false, noShadow = true })
        if material then -- a null material ref is nil in handle mode
            scene.replace(child, "MaterialRef", { material = material })
        end
        scene.replace(child, "Parent", { e = root })
    end
    local colliderOptions = {}
    for key, value in pairs(collisionOptions or {}) do
        colliderOptions[key] = value
    end
    if colliderOptions.report == nil then
        colliderOptions.report = false
    end
    local result = colliders.add(root, colliderOptions)
    print(string.format("RUINS_COLLIDERS %s hulls=%d boxes=%d skipped=%d", name, result.hulls,
                        result.boxes, #result.skipped))
    return result
end

local function instancePiece(library, key, poses, name, noShadow, collisionOptions)
    local geometry = library[key]
    if not geometry or #poses == 0 then
        return
    end
    local materialRef = geometry:get_component("MaterialRef")
    local material = materialRef and materialRef.material
    scene.instance(geometry, {
        poses = poses,
        name = name,
        noShadow = noShadow,
        material = material
    })
    addCollisionInstances(geometry, poses, name, material, collisionOptions)
end

function M.build(heightAt, collisionOptions)
    local library = loadLibrary()
    local function addPiece(key, poses, name, noShadow)
        instancePiece(library, key, poses, name, noShadow, collisionOptions)
    end
    local originX, originZ = 0, 28

    local function add(poses, x, z, scale, angle, options)
        options = options or {}
        local pivotX, pivotZ = options.pivotX or 0, options.pivotZ or 0
        local c, s = math.cos(angle), math.sin(angle)
        local px = originX + x - scale * (c * pivotX - s * pivotZ)
        local pz = originZ + z - scale * (s * pivotX + c * pivotZ)
        appendPose(poses, px, heightAt(px, pz) + (options.lift or 0), pz, yaw(angle), scale)
    end

    local archPoses = {}
    add(archPoses, 0, 0, 4.0, 0)
    addPiece("arch1", archPoses, "ruins_arch")

    local pillarPoses = {}
    add(pillarPoses, -8, 1, 3.0, 0.08)
    add(pillarPoses, 8, 1, 3.0, -0.08)
    add(pillarPoses, -8, 10, 2.7, 0.25)
    add(pillarPoses, 8, 10, 2.7, -0.2)
    addPiece("pillar1", pillarPoses, "ruins_pillars")

    local wallAPoses = {}
    add(wallAPoses, -5, -17, 3.0, 0)
    add(wallAPoses, 5, -17, 3.0, 0.08)
    add(wallAPoses, 9, -14, 2.8, math.pi / 2 - 0.08)
    add(wallAPoses, 6, -7, 2.4, -0.15)
    addPiece("wall1", wallAPoses, "ruins_walls_a")

    local wallBPoses = {}
    add(wallBPoses, -9, -14, 2.8, math.pi / 2)
    add(wallBPoses, -9, -10, 2.5, math.pi / 2 + 0.12)
    add(wallBPoses, -6, -7, 2.4, 0.12)
    addPiece("wall2", wallBPoses, "ruins_walls_b")

    local sideBuildingPoses = {}
    add(sideBuildingPoses, 17, -10, 2.5, 0)
    add(sideBuildingPoses, 13, -6, 2.3, math.pi / 2)
    add(sideBuildingPoses, 16, -1, 2.0, 0.25)
    addPiece("wall2", sideBuildingPoses, "ruins_side_building", true)

    local slabAPoses = {}
    for i = 0, 3 do
        local column, row = i % 2, math.floor(i / 2)
        add(slabAPoses, (column - 0.5) * 5.0, -13 + row * 4.0, 3.4, (i % 2) * 0.05, { lift = 0.2 })
    end
    addPiece("slab1", slabAPoses, "ruins_slabs_a", true)

    local slabBPoses = {}
    for i = 0, 3 do
        local column, row = i % 2, math.floor(i / 2)
        add(slabBPoses, (column - 0.5) * 5.5, 7 + row * 5.5, 3.0, (i % 2) * 0.08, { lift = 0.15 })
    end
    addPiece("slab2", slabBPoses, "ruins_slabs_b", true)

    local stoneAPoses, stoneBPoses = {}, {}
    local rubble = {
        { -10, -6, 1.8, 0.2 },
        { 10, -5, 1.6, -0.35 },
        { -4, -18, 1.4, 0.7 },
        { 5, -16, 1.5, -0.5 },
        { 12, 5, 1.3, 0.4 }
    }
    for i, piece in ipairs(rubble) do
        local target = i % 2 == 0 and stoneAPoses or stoneBPoses
        add(target, piece[1], piece[2], piece[3], piece[4],
            { pivotX = STONE_PIVOT_X, pivotZ = STONE_PIVOT_Z })
    end
    addPiece("stone1", stoneAPoses, "ruins_rubble_a", true)
    addPiece("stone2", stoneBPoses, "ruins_rubble_b", true)
end

return M
