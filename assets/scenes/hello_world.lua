-- hello world: the scene json is blank (one object with this script attached); the camera,
-- light, textured spinning cube and UI are all created here in lua.

local uib = require("ui")

-- script variables, bindable via "hello.LuaScript.<var>"
spin_speed = 1.0

-- executed once, when the script is ready
function _on_ready(self)
    -- the fly camera: active=true is what makes it THE camera
    local camera = scene.entity("cam")
    camera:emplace("Transform", { pos = { 0, 1.2, 4 } })
    camera:emplace("Camera", { fovDeg = 50, active = true })
    camera:attach_script("scenes/camera") -- attaches the "fly camera movement" script which gives "look" and "wasd + qe" kb movement

    -- attach the VR controller script (enables movement and pointing with a VR controller setup)
    local vr = scene.entity("vr")
    vr:attach_script("scenes/vr_controller")

    local light = scene.entity("light")
    light:emplace("Transform", { pos = { 0, 3, 4 } })
    light:emplace("PointLight", { color = { 1, 1, 1 }, intensity = 60, radius = 0.5 })

    -- the textured cube: geometry entity -> renderable ref, texture entity -> material ref
    local tex = graphics.load_texture("cloth_albedo.png", "cube_tex")
    local mat = scene.entity("mat_cube")
    mat:emplace("Material", { baseColor = { 1, 1, 1 }, metallic = 0.1, roughness = 0.4, tex = tex })

    self.cube = scene.entity("cube")
    self.cube:emplace("Transform", { pos = { 0, 0, 0 } })
    local g = scene.entity()
    g:emplace("Geometry", mesh.box({ 0.5, 0.5, 0.5 }))
    self.cube:emplace("Renderable", { geom = g })
    self.cube:emplace("MaterialRef", { material = mat })

    -- the ui: one window, a text line, a spin-speed slider, and the scene editor
    local win = uib.make_window("hello world", 320, 200, { 0, 1.5, 2.8 })
    local tab = uib.tab(win, "scene")
    uib.text(tab, "a spinning cube - everything created in lua")
    uib.bind_slider(tab, "spin speed (rad/s)", "hello.LuaScript.spin_speed", 0, 10.0, "%.2f")
    uib.bind_slider(tab, "cube metallic", "mat_cube.Material.metallic", 0, 1.0, "%.2f")
    uib.bind_slider(tab, "cube refraction", "mat_cube.Material.refraction", 0, 1.0, "%.2f")
    uib.bind_slider(tab, "cube ior", "mat_cube.Material.ior", 1.0, 3.0, "%.2f")
    uib.bind_slider(tab, "cube roughness", "mat_cube.Material.roughness", 0, 1.0, "%.2f")
    uib.editor(uib.tab(win, "editor"))
end

-- runs every graphics frame
function _animate(self, dt)
    local speed = spin_speed
    local pose = self.cube:get_pose()
    self.cube:set_pose(pose.pos, math.qmul(math.qaxis({ 0.5, 0.5, 0 }, speed * dt), pose.quat))
end

