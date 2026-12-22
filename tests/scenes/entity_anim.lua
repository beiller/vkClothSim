local singlePlayer
local arrayPlayer
local duplicateA
local duplicateB
local unnamedC
local unnamedD
local done_ = false

local function target(name)
    local e = scene.entity(name)
    e:emplace("Transform", { pos = { 0, 0, 0 } })
    return e
end

local keys = {
    { t = 0, v = { 0, 0, 0 } },
    { t = 1, v = { 2, 0, 0 } },
}

function _on_ready()
    duplicateA = target("duplicate")
    duplicateB = target("duplicate")
    unnamedC = target(nil)
    unnamedD = target(nil)
    singlePlayer = scene.animate(duplicateB, "Transform.pos", keys, { loop = 0 })
    arrayPlayer = scene.animate({ unnamedC, unnamedD }, "Transform.pos", keys, { loop = 0 })
    t.check("animate returns handles", type(singlePlayer) == "userdata" and type(arrayPlayer) == "userdata")
end

function _animate(self, dt)
    if done_ then return end
    local single = singlePlayer:get_component("AnimationPlayer")
    local array = arrayPlayer:get_component("AnimationPlayer")
    if not single or not array or single.time < 0.49 or array.time < 0.49 then return end
    t.eq("single handle animates exact duplicate", duplicateB:get_pose().pos[1], 2 * single.time, 1e-3)
    t.eq("duplicate sibling is untouched", duplicateA:get_pose().pos[1], 0, 1e-6)
    t.eq("handle array first target", unnamedC:get_pose().pos[1], 2 * array.time, 1e-3)
    t.eq("handle array second target", unnamedD:get_pose().pos[1], 2 * array.time, 1e-3)
    done_ = true
    t.done()
end
