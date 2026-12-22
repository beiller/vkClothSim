varTarget = 7
varGone = 5
varText = "hello"

local target
local other
local phase = 0

local function contains(values, wanted)
    for _, value in ipairs(values) do
        if value == wanted then return true end
    end
    return false
end

local function expectError(name, fn)
    t.check(name, not pcall(fn))
end

function _on_ready(self)
    t.check("script instance entity is a handle", type(self.entity) == "userdata")
    t.check("script instance entity identity", self.entity == scene.get_entity("probe"))
    t.eq("entity-form string var read", scene.get(self.entity, "LuaScript.varText"), "hello")
    scene.set(self.entity, "LuaScript.varText", "world")
    t.check("entity-form string var write is immediate",
            varText == "world" and scene.get(self.entity, "LuaScript.varText") == "world" and
                scene.get("probe.LuaScript.varText") == "world")

    local hero = scene.entity("hero")
    local alias = scene.get_entity("hero")
    t.check("handle type", type(hero) == "userdata")
    t.check("lookup aliases are interned", hero == alias and scene.handle(hero.id) == hero and scene.handle("hero") == hero)
    t.check("handle table keys use identity", ({ [hero] = "ok" })[alias] == "ok")
    t.check("handle and integer equality stays distinct", hero ~= hero.id)
    t.check("handle tostring includes full id", tostring(hero):find(tostring(hero.id), 1, true) ~= nil)
    t.check("unknown handle name is nil", scene.handle("missing") == nil)
    t.check("null entity id has no handle", scene.handle(0xFFFFFFFF) == nil)
    expectError("negative entity id rejected", function() scene.handle(-1) end)
    expectError("overflowing entity id rejected", function() scene.handle(0x100000000) end)
    expectError("handle id is read-only", function() hero.id = 1 end)
    expectError("handle fields are read-only", function() hero.anything = 1 end)
    expectError("forged table is not an entity", function() scene.has({ id = hero.id }, "Transform") end)

    hero:emplace("Transform", { pos = { 1, 2, 3 } })
    t.check("method has_component", hero:has_component("Transform"))
    t.check("method get_component", hero:get_component("Transform") ~= nil)
    t.check("method get_components", contains(hero:get_components(), "Transform"))
    t.eq("method get_name", hero:get_name(), "hero")
    t.eq("method get_pose", hero:get_pose().pos, { 1, 2, 3 })
    hero:set_pose({ 4, 5, 6 }, { 0, 0, 0, 1 })
    t.eq("method set_pose", hero:get_world_pose().pos, { 4, 5, 6 })
    hero:set("Transform.pos", { 7, 8, 9 })
    t.eq("method entity get/set", hero:get("Transform.pos"), { 7, 8, 9 })
    t.check("legacy integer inputs", scene.has(hero.id, "Transform") and scene.get(hero.id, "Transform.pos") ~= nil)

    local c1 = scene.entity("c1")
    local c2 = scene.entity("c2")
    local c3 = scene.entity("c3")
    for _, child in ipairs({ c1, c2, c3 }) do child:emplace("Transform") end
    hero:add_child(c3)
    hero:add_child(c1)
    hero:add_child(c2)
    local grandchild = scene.entity("grandchild")
    grandchild:emplace("Transform")
    c2:add_child(grandchild)
    local children = hero:get_children()
    t.eq("direct children sorted by full id", { children[1].id, children[2].id, children[3].id },
         { c1.id, c2.id, c3.id })
    t.check("grandchildren excluded", #children == 3 and grandchild:get_parent() == c2)
    children[1] = nil
    t.check("child query returns a fresh array", #hero:get_children() == 3)
    expectError("self parenting rejected", function() hero:add_child(hero) end)
    expectError("cyclic parenting rejected", function() c1:add_child(hero) end)
    local cycleA = scene.entity("cycleA")
    local cycleB = scene.entity("cycleB")
    cycleA:emplace("Transform")
    cycleB:emplace("Transform")
    cycleA:emplace("Parent", { e = cycleB })
    cycleB:emplace("Parent", { e = cycleA })
    expectError("imported parent cycle cannot hang world pose", function() cycleA:get_world_pose() end)
    cycleA:remove_component("Parent")
    cycleB:remove_component("Parent")

    local keepParent = scene.entity("keepParent")
    local keepChild = scene.entity("keepChild")
    keepParent:emplace("Transform", { pos = { 10, 0, 0 } })
    keepChild:emplace("Transform", { pos = { 1, 0, 0 } })
    keepParent:add_child(keepChild, { keepWorld = true })
    t.eq("keepWorld preserves world pose", keepChild:get_world_pose().pos, { 1, 0, 0 })
    t.eq("keepWorld updates local pose", keepChild:get_pose().pos, { -9, 0, 0 })

    local tex = scene.entity("tex")
    tex:emplace("Texture", { path = "unused.png" })
    local mat = scene.entity("mat")
    mat:emplace("Material", { tex = tex })
    local matView = mat:get_component("Material")
    t.check("scalar ref handle round-trip", matView.tex == tex and scene.get(mat, "Material.tex") == tex)
    scene.set(mat, "Material.tex", nil)
    t.check("entity-form nil clears ref", matView.tex == nil)
    scene.set("mat.Material.tex", tex)
    t.check("URL handle writes ref", matView.tex == tex)
    matView.tex = nil
    t.check("live-view nil clears ref", matView.tex == nil)

    local col = scene.entity("col")
    col:emplace("CapsuleShape", { halfLen = 0.5, radius = 0.2 })
    local body = scene.entity("body")
    body:emplace("RigidBody", { mass = 1, colliders = { col } })
    local bodyView = body:get_component("RigidBody")
    t.check("entity array handle round-trip", #bodyView.colliders == 1 and bodyView.colliders[1] == col)
    bodyView.colliders = {}
    t.check("empty array clears entities", #bodyView.colliders == 0)
    bodyView.colliders = { col }
    expectError("null entity array entry rejected", function()
        body:replace("RigidBody", { colliders = { 0xFFFFFFFF } })
    end)
    expectError("sparse entity array rejected", function()
        body:replace("RigidBody", { colliders = { [1] = col, [3] = col } })
    end)
    t.check("failed array write preserves value", #bodyView.colliders == 1 and bodyView.colliders[1] == col)

    local spawned = scene.spawn({
        col = { CapsuleShape = { halfLen = 0.5, radius = 0.2 } },
        body = { Transform = {}, RigidBody = { mass = 1, colliders = { "col" } } },
    }, hero)
    t.check("spawn accepts handle parent", spawned.body:get_parent() == hero)
    t.check("spawn batch refs become handles", spawned.body:get_component("RigidBody").colliders[1] == spawned.col)
    t.check("find_components accepts handle root", contains(scene.find_components("Transform", hero), spawned.body))
    other = scene.entity("other")
    t.check("handle root does not mean whole world", #scene.find_components("Transform", other) == 0)

    local scripted = scene.entity("scripted")
    local inst = scripted:attach_script("entity_api_child")
    t.check("attach_script method and instance entity", inst ~= nil and inst.entity == scripted and inst.readyEntity == scripted)
    t.check("get_script method", scripted:get_script() == inst)

    local blocker = scene.entity("blocker")
    local stale = scene.entity("stale")
    stale:emplace("Transform")
    local staleAlias = scene.get_entity("stale")
    local staleView = stale:get_component("Transform")
    local staleId = stale.id
    t.check("recycle fixture has nonzero index", staleId % 0x100000 ~= 0)
    stale:destroy()
    t.check("destroy invalidates every alias", not stale:is_valid() and not staleAlias:is_valid())
    t.check("destroyed aliases retain identity", stale == staleAlias and stale.id == staleId)
    t.check("stale destroy is a no-op", pcall(function() stale:destroy() end))
    expectError("stale live method errors", function() stale:get_name() end)
    expectError("stale view read errors", function() return staleView.pos end)
    expectError("stale view write errors", function() staleView.pos = { 0, 0, 0 } end)
    local recycled = scene.entity("recycled")
    t.check("recycling changes full identity", recycled.id ~= staleId and recycled ~= stale)
    t.check("recycle reuses nonzero index", recycled.id % 0x100000 == staleId % 0x100000)
    stale:destroy()
    t.check("stale destroy cannot destroy recycled entity", recycled:is_valid())
    t.check("blocker remains live", blocker:is_valid())

    target = scene.entity("varTarget")
    varTarget = target
    varGone = nil
    phase = 1
end

function _animate(self, dt)
    if phase == 1 then
        t.check("handle var survives numeric mirror", type(varTarget) == "userdata" and varTarget == target)
        t.check("entity var URL read", scene.get("probe.LuaScript.varTarget") == target)
        t.check("removed var is inactive", not pcall(scene.get, "probe.LuaScript.varGone"))
        scene.set("probe.LuaScript.varTarget", 12.5)
        t.check("numeric URL write is immediate", varTarget == 12.5 and scene.get("probe.LuaScript.varTarget") == 12.5)
        scene.set(self.entity, "LuaScript.varTarget", other)
        t.check("entity-form handle write is immediate", varTarget == other and scene.get("probe.LuaScript.varTarget") == other)
        phase = 2
    elseif phase == 2 then
        t.check("URL entity write survives sync", varTarget == other and scene.get("probe.LuaScript.varTarget") == other)
        varTarget = 42
        phase = 3
    elseif phase == 3 then
        t.check("numeric type change is not overwritten", type(varTarget) == "number" and varTarget == 42)
        t.check("numeric URL read after type change", scene.get("probe.LuaScript.varTarget") == 42)
        varTarget = nil
        phase = 4
    elseif phase == 4 then
        t.check("nil type change is not overwritten", varTarget == nil)
        t.check("cleared var URL is inactive", not pcall(scene.get, "probe.LuaScript.varTarget"))
        phase = 5
        t.done()
    end
end
