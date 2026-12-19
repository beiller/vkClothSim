-- UV transform check: KHR_texture_transform on a glb textureInfo reaches Material.uvOffset/uvScale/uvRotation,
-- the vec2 fields round-trip through Lua and scene.set, a wrong-arity write is refused without corrupting the
-- value, and an animated rotation keeps moving. The shader applies uv' = uvOffset + rotate(uv / uvScale) to every
-- fetch of the material (see uvXform in mesh_frag.frag); UV_OFF=<n> pins the offset for a screenshot A/B.

local kRotation = 1.5707963267948966 -- authored in cube_uvxf.glb
local tick = 0
local matEnt = nil
local spinFrom = nil

-- materials are separate entities referenced by MaterialRef, not nodes in the model tree
local function materialUnder(root)
    for _, rend in ipairs(scene.find_components("Renderable", root)) do
        local ok, ref = pcall(scene.component, rend, "MaterialRef")
        if ok and ref and ref.material then
            return ref.material
        end
    end
    return nil
end

function _on_ready(self)
    local xfRoot = scene.entity("xform")
    scene.replace(xfRoot, "Transform", { pos = { 0.9, 0, 0 }, quat = { 0, 0, 0, 1 } })
    graphics.gltf(xfRoot, "scenes/models/cube_uvxf.glb")
    local plainRoot = scene.entity("plain")
    scene.replace(plainRoot, "Transform", { pos = { -0.9, 0, 0 }, quat = { 0, 0, 0, 1 } })
    graphics.gltf(plainRoot, "scenes/models/cube_test.glb")

    matEnt = materialUnder(xfRoot)
    t.check("authored uv transform found on the loaded material", matEnt ~= nil, tostring(matEnt))
    if not matEnt then
        t.done()
        return
    end
    local m = scene.component(matEnt, "Material")
    t.eq("KHR_texture_transform offset", m.uvOffset, { 0.25, 0.5 }, 1e-4)
    t.eq("KHR_texture_transform scale", m.uvScale, { 2, 4 }, 1e-4)
    t.eq("KHR_texture_transform rotation", m.uvRotation, kRotation, 1e-4)

    local plain = materialUnder(plainRoot)
    if plain then
        local p = scene.component(plain, "Material")
        t.eq("a material without the extension stays identity", { p.uvOffset[1], p.uvOffset[2], p.uvScale[1],
                                                                p.uvRotation }, { 0, 0, 1, 0 })
    end

    m.uvOffset = { -0.25, 0.75 }
    t.eq("vec2 write through the component view", scene.component(matEnt, "Material").uvOffset, { -0.25, 0.75 })
    scene.set(matEnt, "Material.uvOffset", { 0.1, 0.2 })
    t.eq("vec2 write through scene.set", scene.component(matEnt, "Material").uvOffset, { 0.1, 0.2 })

    -- a one-number write cannot address both components: it must be refused, and refuse without half-writing
    local ok = pcall(function()
        scene.component(matEnt, "Material").uvScale = { 3 }
    end)
    t.check("a wrong-arity vec2 write is refused", not ok, "accepted {3}")
    t.eq("the refused write left the value alone", scene.component(matEnt, "Material").uvScale, { 2, 4 }, 1e-4)

    local pinned = os.getenv("UV_OFF")
    if pinned then
        m.uvOffset = { tonumber(pinned), 0 } -- screenshot A/B: same scene, only the offset differs
        t.done()
        return
    end
    spinFrom = m.uvRotation
end

-- 240 Hz physics tick: it runs headless too (the render hook does not), and the value written is whatever
-- reaches the Model UBO on the next draw
function _physics(self, dt)
    if not matEnt or not spinFrom then
        return
    end
    tick = tick + 1
    local m = scene.component(matEnt, "Material")
    m.uvRotation = spinFrom + tick * dt * 0.5 -- texture animation is a plain field write per frame
    if tick == 120 then
        local now = scene.component(matEnt, "Material").uvRotation
        t.check("the rotation keeps advancing (texture animation)", now > spinFrom + 0.05 and now < spinFrom + 2,
                string.format("%.4f from %.4f", now, spinFrom))
        t.done()
    end
end
