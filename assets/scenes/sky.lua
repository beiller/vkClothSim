-- sky test: ground and a few solids for the procedural atmosphere to light (env, sun, camera and UI in sky.json)

local function place(geom, mat, name, pos)
    local e = scene.entity(name)
    scene.replace(e, "Transform", { pos = pos })
    scene.replace(e, "Renderable", { geom = geom })
    scene.replace(e, "MaterialRef", { material = scene.get_entity(mat) })
end

function _on_ready(self)
    local ground = scene.entity()
    scene.replace(ground, "Geometry", mesh.plane({ cw = 4, ch = 4, span = 6000 }))
    place(ground, "ground_mat", "ground", { 0, -1, 0 })

    local ball = scene.entity()
    scene.replace(ball, "Geometry", mesh.sphere({ subdiv = 4, radius = 0.7 }))
    place(ball, "ball_mat", "diffuse ball", { -1.8, -0.3, 0 })
    place(ball, "metal_mat", "metal ball", { 1.8, -0.3, 0 })

    local crate = scene.entity()
    scene.replace(crate, "Geometry", mesh.box({ 0.6, 0.6, 0.6 }))
    place(crate, "ball_mat", "crate", { 0, -0.4, -1.2 })
end
