-- fog showcase: a receding row of spheres and boxes so the in-scatter veil can be read against a
-- known distance ramp, plus two tall slabs that catch the lamp shafts (env, sun, lamps and UI are
-- in fog.json; density/g/albedo/sunMul/lightMul all live on the ImGui panel)

local function geom(t)
    local g = scene.entity()
    scene.replace(g, "Geometry", t)
    return g
end

local function put(g, pos)
    local e = scene.entity()
    scene.replace(e, "Transform", { pos = pos })
    scene.replace(e, "Renderable", { geom = g })
    scene.replace(e, "MaterialRef", { material = scene.get_entity("white") })
end

function _on_ready(self)
    local ground = geom(mesh.box({ 60, 1, 120 }))
    put(ground, { 0, -1, -40 })

    local ball = geom(mesh.sphere({ subdiv = 4, radius = 1.2 }))
    local crate = geom(mesh.box({ 2, 2, 2 }))
    for i = 0, 7 do
        local z = -6 - i * 9
        put(ball, { -3.5, 0.2, z })
        put(crate, { 3.5, 1, z })
    end

    -- slabs straddling the lamps: bright faces show where the lamps light the fog
    local slab = geom(mesh.box({ 0.4, 6, 14 }))
    put(slab, { -2.5, 2, -8 })
    put(slab, { 2.5, 2, -18 })
end
