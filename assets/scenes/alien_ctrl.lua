-- alien ctrl: WASD/Shift/Space character controller over the char_ctrl module; LMB sword attack, RMB kick;
-- fly camera from scenes/camera.
local cc = require("scenes/char_ctrl")


camera_zoom = 0.0

local W, A, S_, D, SHIFT, SPACE = 87, 65, 83, 68, 340, 32
local kbH
local rbH -- capsule entity (spawned by char_ctrl.setup)

-- anim state machine: idle/walk/run/jump crossfade by player strength (relative weights, sum ~1 -
-- ANIMATION_BLEND_PLAN.md); kick/sword_attack are one-shot interrupts that hold their end pose until
-- the clip clock runs past its duration. LMB = sword attack, RMB = kick (grounded only).
local FADE = 0.25      -- gait/air crossfade seconds
local ACT_FADE = 0.15  -- action interrupt: reads as immediate
local JUMP_START = 0.35 -- jump clip fraction to skip on entry (the wind-up); the remaining ~1.3s matches air time
local KICK_SPEED = 1.65   -- kick playback rate (>1 = faster; also shortens the action's real-time length)
local ATTACK_SPEED = 1.65 -- sword_attack playback rate
local glb_path_prefix = ""
local glb_prefix = "demon_girl"
local P = {
    idle = glb_prefix .. "/idle.AnimationPlayer",
    walk = glb_prefix .. "/walk.AnimationPlayer",
    run = glb_prefix .. "/run.AnimationPlayer",
    jump = glb_prefix .. "/jump.AnimationPlayer",
    kick = glb_prefix .. "/kick.AnimationPlayer",
    attack = glb_prefix .. "/sword_attack.AnimationPlayer",
}
local DUR = {
    idle = glb_prefix .. "/idle_clip.AnimationClip.duration",
    walk = glb_prefix .. "/walk_clip.AnimationClip.duration",
    run = glb_prefix .. "/run_clip.AnimationClip.duration",
    jump = glb_prefix .. "/jump_clip.AnimationClip.duration",
    kick = glb_prefix .. "/kick_clip.AnimationClip.duration",
    attack = glb_prefix .. "/sword_attack_clip.AnimationClip.duration",
}
local w, from, tgt = {}, {}, {} -- per-state strength: current (source of truth) / fade start / fade target
local fadeT, fading, fadeDur = 0, false, FADE
local animState, action = nil, nil
local prevL, prevR = false, false
local mouseV
local speedSm = 0 -- low-passed speed for state selection: per-tick r.speed oscillates (joint catch-up at
                  -- 240Hz), and unfiltered it flaps the idle/walk/run state every tick

-- map `fromP`'s gait phase onto `toP`'s clock (crude cycle mapping - the clips have different keyframe
-- counts, so this aligns stride fraction, not pose). Without it a clip resuming from a stopped clock
-- would mix at a random relative phase and the crossfade reads as two unrelated poses.
local function phaseAlign(fromP, toP, fromDurUrl, toDurUrl)
    local fd, td = scene.get(fromDurUrl), scene.get(toDurUrl)
    if fd > 0 and td > 0 then
        scene.set(toP .. ".time", (scene.get(fromP .. ".time") / fd) % 1 * td)
    end
end

local function setAnim(state)
    if state == animState then
        return
    end
    animState = state
    fading = false
    for k in pairs(P) do -- resume from wherever a previous fade left off
        w[k] = w[k] or 0
        from[k] = w[k]
        tgt[k] = (k == state) and 1 or 0
        fading = fading or from[k] ~= tgt[k]
    end
    fadeT = 0
    fadeDur = (state == "kick" or state == "attack") and ACT_FADE or FADE
    -- one-shots restart from the top on entry; jump skips its wind-up (bunny-hops replay from there too)
    if state == "jump" then
        scene.set(P.jump .. ".time", scene.get(DUR.jump) * JUMP_START)
    elseif state ~= "idle" and state ~= "walk" and state ~= "run" then
        scene.set(P[state] .. ".time", 0)
    end
    -- phase-match a gait clip resuming from a stopped clock to the other clip's gait phase
    if state == "run" and w.run <= 0 then
        phaseAlign(P.walk, P.run, DUR.walk, DUR.run)
    elseif state == "walk" and w.walk <= 0 then
        phaseAlign(P.run, P.walk, DUR.run, DUR.walk)
    end
    for k in pairs(P) do
        scene.set(P[k] .. ".playing", (tgt[k] + w[k]) > 0 and 1 or 0)
    end
end

local function tickFade(dt)
    if not fading then
        return
    end
    fadeT = fadeT + dt
    local f = math.min(fadeT / fadeDur, 1.0)
    for k in pairs(tgt) do
        w[k] = from[k] + (tgt[k] - from[k]) * f
        scene.set(P[k] .. ".strength", w[k])
    end
    if f >= 1.0 then
        fading = false
        -- stop the players that faded out so their clocks no longer advance
        for k in pairs(tgt) do
            scene.set(P[k] .. ".playing", tgt[k] > 0 and 1 or 0)
        end
    end
end

local function initAnim()
    for k in pairs(P) do
        scene.set(P[k] .. ".strength", 0)
    end
    scene.set(P.idle .. ".strength", 1)
    scene.set(P.idle .. ".playing", 1)
    -- one-shot arcs: hold the end pose (a normal jump lands mid-clip anyway, ~1.2s of its 2.6s)
    scene.set(P.jump .. ".loop", 0)
    scene.set(P.kick .. ".loop", 0)
    scene.set(P.attack .. ".loop", 0)
    scene.set(P.kick .. ".speed", KICK_SPEED)
    scene.set(P.attack .. ".speed", ATTACK_SPEED)
    w.idle = 1
    animState = "idle"
end

local function pretty(value, opts, indent, seen)
  indent, seen = indent or 0, seen or {}
  if type(value) ~= "table" then
    return type(value) == "string" and string.format("%q", value) or tostring(value)
  end
  if seen[value] then return '"<circular reference>"' end
  if #value > opts.max_array then
    return string.format('"<array with %d items skipped>"', #value)
  end
  seen[value] = true

  local keys = {}
  for k in pairs(value) do keys[#keys + 1] = k end
  table.sort(keys, function(a, b)
    if type(a) == "number" and type(b) == "number" then return a < b end
    return tostring(a) < tostring(b)
  end)

  local pad, inner, lines = string.rep("  ", indent), string.rep("  ", indent + 1), {}
  for _, k in ipairs(keys) do
    local v = value[k]
    local skip = opts.omit and type(v) == "table" and #v > opts.max_array
    if not skip then
      lines[#lines + 1] = string.format('%s"%s": %s', inner, tostring(k), pretty(v, opts, indent + 1, seen))
    end
  end
  seen[value] = nil

  if #lines == 0 then return "{}" end
  return "{\n" .. table.concat(lines, ",\n") .. "\n" .. pad .. "}"
end

function print_table(t, opts)
  opts = opts or {}
  print(pretty(t, {
    max_array = opts.max_array or 100,
    omit = opts.omit or false,
  }))
end


local function scatter_gltf(gltf_path, instance_count, ent_prefix, scale, x_dim, z_dim, y_off, x_off, z_off)
    x_dim = x_dim or 3.0
    z_dim = z_dim or 3.0
    y_off = y_off or 0.0
    x_off = x_off or 0.0
    z_off = z_off or 0.0

    local gltf_root_data = scene.entity(ent_prefix)
    scene.emplace(gltf_root_data, "Transform", {  }) -- buggy its requried a transform to spawn
    local gltf_raw_data = graphics.gltf(gltf_path)

    -- remove renderable instance, so its just a "geometry library"
    for _, n in pairs(gltf_raw_data) do n["Renderable"] = nil end
    --local geometry = nil
    --print_table(gltf_raw_data)

    local live_gltf_instance = scene.spawn(gltf_raw_data, gltf_root_data)   -- name->entity map, zero visuals
    local spacing_x = x_dim
    for i = 1, instance_count do
        local x = (math.random() - 0.5) * 2.0
        local z = (math.random() - 0.5) * 2.0

        local r1 = (math.random() - 0.5) * 2.0
        local ang = math.random() * 2 * math.pi
        local ch = scene.entity(ent_prefix .. "_" .. i)
        scene.emplace(ch, "Transform", { 
            pos = { x * x_dim + x_off, 0.5 * scale + y_off, z * z_dim + z_off }, 
            scale = {scale, scale, scale},
            quat = math.qaxis({0,1,0}, ang)
        })
        scene.emplace(ch, "Renderable", { geom = live_gltf_instance["Mesh_0"] or live_gltf_instance["node_0"] })
        scene.emplace(ch, "MaterialRef", { material = live_gltf_instance[(gltf_raw_data["Mesh_0"] or gltf_raw_data["node_0"])["MaterialRef"].material] })
    end
end

function spawn_sword()
    local sword = scene.entity("sword")
    graphics.gltf(sword, "sword.glb")
    local renderable = scene.find_components("Renderable", sword)
    return renderable[1]
end


function _on_ready(self)
    local sword_renderable = spawn_sword()
    local character = scene.entity("char")
    graphics.gltf(character, glb_path_prefix .. glb_prefix .. ".glb")
    local ents = cc.setup({ char = character }) -- spawns the character rig itself
    rbH = ents.rb

    local right_hand = scene.get_entity(glb_prefix .. "/mixamorig:RightHand")
    local right_hand_xform = scene.world_pose(right_hand)
    print_table(right_hand_xform)
    local new_rotation = math.qmul(math.qaxis({0,1,0}, math.pi * 0.5), right_hand_xform.quat)
    --math.qaxis({0,1,0}, ang)--right_hand_xform.quat
    scene.replace(sword_renderable, "Transform", {pos = right_hand_xform.pos, quat = new_rotation } )
    scene.add_child(right_hand, sword_renderable, { keepWorld = true })

    initAnim()
    -- ground visuals (its physics body is declarative in the JSON)
    local g = scene.get_entity("ground_geom")
    scene.replace(g, "Geometry", mesh.box({ 20, 1, 20 }))
    local ground = scene.get_entity("ground")
    scene.replace(ground, "Renderable", { geom = g })
    scene.replace(ground, "MaterialRef", { material = scene.get_entity("mat_ground") })
end

function scatter_objects()
    scatter_gltf("tree1.glb", 10, "tree1", 10, 20, 5, -0.7)
    scatter_gltf("tree2.glb", 35, "tree2", 15, 25, 2.5, -1.1, 0.0, -8.0)

    scatter_gltf("rock1.glb", 45, "rock1", 1, 20, 5, -0.35)
    scatter_gltf("rock2.glb", 45, "rock2", 1, 20, 5, -0.35)
    scatter_gltf("rock3.glb", 45, "rock3", 1, 20, 5, -0.35)

    scatter_gltf("rock1.glb", 15, "rock1.1", 2, 20, 2, -0.8, 0.0, -5.0)
    scatter_gltf("rock2.glb", 15, "rock2.1", 2, 20, 2, -0.8, 0.0, -5.0)
    scatter_gltf("rock3.glb", 15, "rock3.1", 2, 20, 2, -0.8, 0.0, -5.0)

    scatter_gltf("log1.glb", 8, "log1", 3, 20, 2, -1)
end

function _physics(self, dt)
    if not kbH then
        kbH = scene.get_entity("keyboard")
        mouseV = scene.component(scene.get_entity("mouse"), "MouseInput") -- live view: reads resolve per access
    end
    local dx, dz = 0, 0
    if input.key_down(kbH, W) then dz = dz - 1 end
    if input.key_down(kbH, S_) then dz = dz + 1 end
    if input.key_down(kbH, A) then dx = dx - 1 end
    if input.key_down(kbH, D) then dx = dx + 1 end
    if action then
        dx, dz = 0, 0 -- committed move: no steering while a kick/attack plays
    end
    local r = cc.update(dt, { dx, dz }, input.key_down(kbH, SPACE), input.key_down(kbH, SHIFT))

    -- low-pass the speed (tau ~0.1s) so a single noisy tick can't flap the anim state
    speedSm = speedSm + (r.speed - speedSm) * math.min(1, dt / 0.1)

    if action and scene.get(P[action] .. ".time") >= scene.get(DUR[action]) then
        action = nil -- one-shot done: loop=0 clamps the pose, but the clock keeps running past duration
    end
    local lmb, rmb = mouseV.button_0, mouseV.button_1
    if not action and r.grounded then
        if lmb and not prevL then
            action = "attack"
        elseif rmb and not prevR then
            action = "kick"
        end
    end
    prevL, prevR = lmb, rmb

    local state
    if action then
        state = action
    elseif not r.grounded then
        state = "jump"
    elseif speedSm < 0.3 then
        state = "idle"
    elseif speedSm > 3.0 then
        state = "run"
    else
        state = "walk"
    end
    setAnim(state)
    tickFade(dt)
end


function _animate(self, dt)
    local cam = scene.get_entity("cam")
    local alien_pos = scene.component(rbH, "Transform").pos
    scene.component(cam, "Transform").pos = {alien_pos[1], alien_pos[2] + 2.6, alien_pos[3] + 5.0 + camera_zoom}
end