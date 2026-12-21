local ruins = require("scenes/ruins")

local function hash2(x, z)
    local value = math.sin(x * 127.1 + z * 311.7) * 43758.5453
    return value - math.floor(value)
end

local function noise2(x, z)
    local ix, iz = math.floor(x), math.floor(z)
    local fx, fz = x - ix, z - iz
    local ux = fx * fx * (3 - 2 * fx)
    local uz = fz * fz * (3 - 2 * fz)
    local a = hash2(ix, iz)
    local b = hash2(ix + 1, iz)
    local c = hash2(ix, iz + 1)
    local d = hash2(ix + 1, iz + 1)
    local ab = a + (b - a) * ux
    local cd = c + (d - c) * ux
    return ab + (cd - ab) * uz
end

local function hill(x, z, cx, cz, rx, rz)
    local dx, dz = (x - cx) / rx, (z - cz) / rz
    return math.exp(-(dx * dx + dz * dz) * 1.4)
end

local function terrainHeight(x, z)
    local plainMask = math.max(0, math.min(1, (20 - z) / 70))
    local height = -1.2 + 0.06 * math.max(0, -z)
    local amplitude = 2.2 * plainMask
    local frequency = 0.025
    for octave = 1, 5 do
        height = height + amplitude * (noise2(x * frequency + octave * 13.7, z * frequency - octave * 7.9) - 0.5)
        amplitude = amplitude * 0.5
        frequency = frequency * 2.1
    end
    height = height + 8 * hill(x, z, -90, -75, 80, 65)
    height = height + 12 * hill(x, z, 100, -105, 90, 75)
    local slope = math.min(1, math.max(0, (-z - 5) / 200))
    height = height + 60 * slope * slope * (3 - 2 * slope)
    height = height + 40 * hill(x, z, 20, -330, 400, 160)
    local dx, dz = (x - 95) / 215, (z + 450) / 175
    local distance = dx * dx + dz * dz
    if distance < 9 then
        local detail = (noise2(x * 0.11 + 9, z * 0.11 - 3) - 0.5) * 1.5
        detail = detail + (noise2(x * 0.23 - 4, z * 0.23 + 8) - 0.5) * 0.6
        height = height + 340 * math.exp(-distance * 1.45)
        height = height + detail * math.exp(-distance * 1.4)
    end
    return height
end

local ERODE_SPAN = 800
local ERODE_CW, ERODE_CH = 513, 513
local heightField = {}

local function sampleHeight(x, z)
    local spacing = ERODE_SPAN / (ERODE_CW - 1)
    local fx = math.min(ERODE_CW - 2, math.max(0, (x + ERODE_SPAN / 2) / spacing))
    local fz = math.min(ERODE_CH - 2, math.max(0, (z + ERODE_SPAN / 2) / spacing))
    local gx, gz = math.floor(fx), math.floor(fz)
    local tx, tz = fx - gx, fz - gz
    local col, row = gx + 1, gz + 1
    local a = heightField[row * ERODE_CW + col - ERODE_CW] + (heightField[row * ERODE_CW + col + 1 - ERODE_CW] - heightField[row * ERODE_CW + col - ERODE_CW]) * tx
    local b = heightField[(row + 1) * ERODE_CW + col - ERODE_CW] + (heightField[(row + 1) * ERODE_CW + col + 1 - ERODE_CW] - heightField[(row + 1) * ERODE_CW + col - ERODE_CW]) * tx
    return a + (b - a) * tz
end

local function ridgedDetail(x, z)
    local height, amplitude, frequency = 0, 16, 0.006
    for octave = 1, 4 do
        local ridge = 1 - math.abs(noise2(x * frequency + octave * 31.3, z * frequency - octave * 17.7) * 2 - 1)
        height = height + amplitude * ridge * ridge
        amplitude = amplitude * 0.45
        frequency = frequency * 2.3
    end
    return height
end

local function erodePair(heights, delta, a, b, talus)
    local difference = heights[a] - heights[b]
    if difference > talus then
        local amount = (difference - talus) * 0.25
        delta[a] = delta[a] - amount
        delta[b] = delta[b] + amount
    elseif difference < -talus then
        local amount = (-difference - talus) * 0.25
        delta[a] = delta[a] + amount
        delta[b] = delta[b] - amount
    end
end

local function erodeHeights(heights, cw, ch, talus, passes)
    local delta = {}
    for i = 1, cw * ch do
        delta[i] = 0
    end
    for _ = 1, passes do
        for gy = 1, ch do
            for gx = 1, cw do
                local i = (gy - 1) * cw + gx
                if gx < cw then
                    erodePair(heights, delta, i, i + 1, talus)
                end
                if gy < ch then
                    erodePair(heights, delta, i, i + cw, talus)
                end
            end
        end
        for i = 1, cw * ch do
            heights[i] = heights[i] + delta[i]
            delta[i] = 0
        end
    end
end

local function makeTerrain()
    local cw, ch, span = 1025, 1025, ERODE_SPAN
    local geometry = mesh.plane({ cw = cw, ch = ch, span = span })
    local heights = {}
    for gy = 1, ERODE_CH do
        for gx = 1, ERODE_CW do
            local x = -ERODE_SPAN / 2 + ERODE_SPAN * (gx - 1) / (ERODE_CW - 1)
            local z = -ERODE_SPAN / 2 + ERODE_SPAN * (gy - 1) / (ERODE_CH - 1)
            local mountainMask = math.min(1, math.max(0, (-z - 30) / 150))
            heights[(gy - 1) * ERODE_CW + gx] = terrainHeight(x, z) + ridgedDetail(x, z) * mountainMask
        end
    end
    erodeHeights(heights, ERODE_CW, ERODE_CH, 2.2, 8)
    heightField = heights
    local spacing = span / (cw - 1)
    local meshHeights = {}
    for gy = 0, ch - 1 do
        for gx = 0, cw - 1 do
            local vertex = gy * cw + gx
            local x = -span / 2 + span * gx / (cw - 1)
            local z = -span / 2 + span * gy / (ch - 1)
            meshHeights[vertex] = sampleHeight(x, z)
            geometry.pos[3 * vertex + 2] = meshHeights[vertex]
        end
    end
    for gy = 0, ch - 1 do
        for gx = 0, cw - 1 do
            local vertex = gy * cw + gx
            local left, right = math.max(gx - 1, 0), math.min(gx + 1, cw - 1)
            local back, front = math.max(gy - 1, 0), math.min(gy + 1, ch - 1)
            local dx = (meshHeights[gy * cw + right] - meshHeights[gy * cw + left]) / ((right - left) * spacing)
            local dz = (meshHeights[front * cw + gx] - meshHeights[back * cw + gx]) / ((front - back) * spacing)
            local inverseLength = 1 / math.sqrt(dx * dx + 1 + dz * dz)
            geometry.nrm[3 * vertex + 1] = -dx * inverseLength
            geometry.nrm[3 * vertex + 2] = inverseLength
            geometry.nrm[3 * vertex + 3] = -dz * inverseLength
        end
    end
    local terrainIndices, mountainIndices = {}, {}
    for f = 1, #geometry.idx, 3 do
        local a, b, c = geometry.idx[f], geometry.idx[f + 1], geometry.idx[f + 2]
        local height = (geometry.pos[3 * a + 2] + geometry.pos[3 * b + 2] + geometry.pos[3 * c + 2]) / 3
        local z = (geometry.pos[3 * a + 3] + geometry.pos[3 * b + 3] + geometry.pos[3 * c + 3]) / 3
        local target = (z < -150 and height > 25) and mountainIndices or terrainIndices
        target[#target + 1] = a
        target[#target + 1] = b
        target[#target + 1] = c
    end
    geometry.idx = terrainIndices
    return geometry, { pos = geometry.pos, nrm = geometry.nrm, uv = geometry.uv, idx = mountainIndices }
end

local function addGeometry(name, geometry)
    local entity = scene.entity(name)
    scene.replace(entity, "Geometry", geometry)
    return entity
end

local function place(name, geometry, material, position, scale)
    local entity = scene.entity(name)
    scene.replace(entity, "Transform", {
        pos = position,
        quat = { 0, 0, 0, 1 },
        scale = scale or { 1, 1, 1 }
    })
    scene.replace(entity, "Renderable", { geom = geometry })
    scene.replace(entity, "MaterialRef", { material = scene.get_entity(material) })
end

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

local function quatMul(a, b)
    return {
        a[4] * b[1] + a[1] * b[4] + a[2] * b[3] - a[3] * b[2],
        a[4] * b[2] + a[2] * b[4] + a[3] * b[1] - a[1] * b[3],
        a[4] * b[3] + a[3] * b[4] + a[1] * b[2] - a[2] * b[1],
        a[4] * b[4] - a[1] * b[1] - a[2] * b[2] - a[3] * b[3]
    }
end

local function loadSpruceLibrary()
    local raw = graphics.gltf("local/trees/realistic_hd_black_spruce_1038.glb")
    prepareNodes(raw)
    local library = scene.spawn(raw)
    for _, entity in pairs(library) do
        if scene.has(entity, "Material") then
            local material = scene.component(entity, "Material")
            material.roughness = 1.0
            if material.alphaMode == 2 then
                material.alphaMode = 1
                material.alphaCutoff = 0.5
            end
        end
    end
    return library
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

local SPRUCE_UPRIGHT = { -0.7071068, 0, 0, 0.7071068 }

local function scatterForest(library)
    math.randomseed(7319)
    local trees = {}
    for _ = 1, 200 do
        local x = -250 + math.random() * 500
        local z = 125 - math.random() * 250
        local height = sampleHeight(x, z)
        if height < 190 then
            local scale = 0.5 + math.random() * 1.3
            if math.random() < 0.08 then
                scale = scale * 1.7
            end
            trees[#trees + 1] = {
                x = x,
                y = height,
                z = z,
                q = math.qaxis({ 0, 1, 0 }, math.random() * 2 * math.pi),
                scale = scale * 6
            }
        end
    end
    local part = 0
    for key, entity in pairs(library) do
        if scene.has(entity, "Geometry") then
            local poses = {}
            for _, tree in ipairs(trees) do
                appendPose(poses, tree.x, tree.y, tree.z, quatMul(tree.q, SPRUCE_UPRIGHT), tree.scale)
            end
            local materialRef = scene.component(entity, "MaterialRef")
            scene.instance(entity, {
                poses = poses,
                name = string.format("forest_spruce_%d", part),
                material = (materialRef and materialRef.material) or entity
            })
            part = part + 1
        end
    end
end

local function loadSimpleGlbLibrary(path)
    local raw = graphics.gltf(path)
    prepareNodes(raw)
    return scene.spawn(raw)
end

local function scatterGrass()
    local library = loadSimpleGlbLibrary("local/adventure1/grass.glb")
    local geometry = library["Plane.001"]
    if not geometry then
        return
    end
    math.randomseed(991)
    local poses = {}
    for _ = 1, 500000 do
        local x = (-500 + math.random() * 1000) * 0.75
        local z = (150 - math.random() * 400) * 0.75
        local height = sampleHeight(x, z)
        local scale = 3 + math.random() * 10.0
        local q = math.qaxis({ 0, 1, 0 }, math.random() * 2 * math.pi)
        appendPose(poses, x, height, z, q, scale)
    end
    local materialRef = scene.component(geometry, "MaterialRef")
    if materialRef and materialRef.material then
        local material = scene.component(materialRef.material, "Material")
        material.baseColor = { 0.55, 0.85, 0.25 }
        material.roughness = 1.0
        material.alphaCutoff = 0.15
        material.ssssWeight = { 0.6, 0.7, 0.3 }
        material.ssssScale = 0.2
        material.ssssSplit = 0.4
    end
    scene.instance(geometry, {
        poses = poses,
        name = "foreground_grass",
        noShadow = true,
        material = materialRef and materialRef.material
    })
end


local function scatterFlower()
    local library = loadSimpleGlbLibrary("local/adventure1/flower1.glb")
    local geometry = library["Plane.002"]
    if not geometry then
        return
    end
    math.randomseed(912341)
    local clusters = {}
    for _ = 1, 96 do
        clusters[#clusters + 1] = {
            x = (-500 + math.random() * 1000) * 0.75,
            z = (150 - math.random() * 400) * 0.75,
            radius = 8 + math.random() * 18
        }
    end
    local poses = {}
    for _ = 1, 10000 do
        local cluster = clusters[math.random(#clusters)]
        local angle = math.random() * 2 * math.pi
        local distance = cluster.radius * math.random() ^ 2
        local x = cluster.x + math.cos(angle) * distance
        local z = cluster.z + math.sin(angle) * distance
        local height = sampleHeight(x, z)
        local scale = 1.2 + math.random() * 10.0
        local q = math.qaxis({ 0, 1, 0 }, math.random() * 2 * math.pi)
        appendPose(poses, x, height, z, q, scale)
    end
    local materialRef = scene.component(geometry, "MaterialRef")
    if materialRef and materialRef.material then
        local material = scene.component(materialRef.material, "Material")
        -- material.baseColor = { 0.55, 0.85, 0.25 }
        material.roughness = 1.0
        material.alphaCutoff = 0.15
        material.ssssWeight = { 0.6, 0.7, 0.3 }
        material.ssssScale = 0.2
        material.ssssSplit = 0.4
    end
    scene.instance(geometry, {
        poses = poses,
        name = "foreground_flowers",
        -- noShadow = true,
        material = materialRef and materialRef.material
    })
end

local function addTerrainCollider()
    local shape = scene.entity("terrain_heightfield")
    scene.replace(shape, "HeightFieldShape", {
        heights = heightField,
        sampleCount = ERODE_CW,
        offset = { -ERODE_SPAN / 2, 0, -ERODE_SPAN / 2 },
        scale = {
            ERODE_SPAN / (ERODE_CW - 1),
            1,
            ERODE_SPAN / (ERODE_CH - 1)
        }
    })
    local col = scene.entity("terrain_collider")
    scene.replace(col, "Collider", { shape = shape })
    scene.replace(scene.get_entity("mountains"), "KinematicBody", { colliders = { col } })
end

local function addMountainBalls()
    local radius = 2.0
    local geometry = addGeometry("mountain_ball_geometry", mesh.sphere({ radius = radius, subdiv = 3 }))
    local material = scene.entity("mat_mountain_ball")
    scene.replace(material, "Material", {
        baseColor = { 0.85, 0.28, 0.08 },
        roughness = 0.35
    })
    local shape = scene.entity("mountain_ball_shape")
    scene.replace(shape, "SphereShape", { radius = radius })
    local col = scene.entity("mountain_ball_collider")
    scene.replace(col, "Collider", { shape = shape })
    local starts = {
        { -12, -45 },
        { 10, -70 },
        { -4, -95 },
        { 18, -120 }
    }
    for i, start in ipairs(starts) do
        local x, z = start[1], start[2]
        local name = "mountain_ball_" .. i
        place(name, geometry, "mat_mountain_ball", { x, sampleHeight(x, z) + radius + 1.0, z })
        scene.replace(scene.get_entity(name), "RigidBody", {
            mass = 10.0,
            friction = 0.8,
            restitution = 0.1,
            damping = 0.02,
            colliders = { col }
        })
    end
end

function _on_ready(self)
    local groundGeometry = addGeometry("ground_geometry", mesh.plane({ cw = 2, ch = 2, span = 20000 }))
    place("ground", groundGeometry, "mat_ground", { 0, -3, 0 })

    local terrainGeometry, mountainGeometry = makeTerrain()
    local terrainEntity = addGeometry("terrain_geometry", terrainGeometry)
    place("mountains", terrainEntity, "mat_terrain", { 0, 0, 0 })
    scene.component(scene.get_entity("mountains"), "Renderable").noShadow = true
    local mountainEntity = addGeometry("mountain_geometry", mountainGeometry)
    place("background_mountain", mountainEntity, "mat_mountain", { 0, 0, 0 })
    addTerrainCollider()
    addMountainBalls()

    for _, pt in ipairs({ { 95, -450 }, { 95, -440 }, { 100, -450 }, { 0, -200 }, { 0, 0 } }) do
        print("SH", pt[1], pt[2], sampleHeight(pt[1], pt[2]))
    end
    scatterForest(loadSpruceLibrary())
    scatterGrass()
    scatterFlower()
    local collisionOptions = {
        resolution = 10000,
        maxRecursionDepth = 2
    }   
    ruins.build(sampleHeight, collisionOptions)
end

local accum = 0.0
function _animate(self, dt)
    accum = accum + dt
    if accum > 1.0 then
        print(engine.performance_metrics())
        accum = 0.0
    end
end
