-- target_url dispatch: ui.fire_button calls an exported function via "name.LuaScript.fn"
-- (arg 1 = the button entity, nil when the URL is fired without one); UIWidget/UIButton are part of
-- the component API. Callbacks record their arity and arguments explicitly: a null entity ref arrives
-- as nil in handle mode, and table.insert(t, nil) would silently drop the entry.

local hits = {}   -- one entry per hit() call: { argc = args received, arg1 = first arg }
local legacyEntities = false
local expectedEntity
local finished = false
notfn = 42   -- exported non-function, for the error path
args = {}    -- one entry per withArg() call: { argc, literal, entityNil }
varEntity = nil

function hit(...)
    local arg1 = ...
    hits[#hits + 1] = { argc = select("#", ...), arg1 = arg1, argType = type(arg1) }
end

function withArg(...)
    local a, b = ...
    args[#args + 1] = { argc = select("#", ...), literal = a, entityNil = b == nil, entityType = type(b) }
end

function _on_ready(self)
    -- UIWidget/UIButton through the component API
    local produced = scene.entity()
    legacyEntities = type(produced) == "number"
    expectedEntity = produced
    local b = scene.handle(produced)
    varEntity = b
    scene.emplace(b, "UIWidget", { order = 3 })
    scene.emplace(b, "UIButton", { label = "go", target_url = "probe.LuaScript.hit" })
    t.eq("order read back", b:get_component("UIWidget").order, 3)
    t.eq("target_url read back", b:get_component("UIButton").target_url, "probe.LuaScript.hit")

    -- dispatch through the button's own target_url; fire_button passes no entity, so the entity arg is
    -- a null ref (nil in handle mode) - but the callback still receives exactly one argument
    ui.fire_button(b:get_component("UIButton").target_url)
    t.eq("fired once", #hits, 1)
    t.eq("callback arity", hits[1].argc, 1)
    if legacyEntities then
        t.check("legacy null entity arg is numeric", hits[1].argType == "number")
    else
        t.check("null entity arg is nil", hits[1].arg1 == nil)
    end

    -- error paths: unknown function / non-function export / unknown entity (logged, not fatal)
    ui.fire_button("probe.LuaScript.nope")
    ui.fire_button("probe.LuaScript.notfn")
    ui.fire_button("ghost.LuaScript.hit")
    t.eq("still one hit", #hits, 1)

    -- A URL may carry one literal argument: digits arrive as a number, anything else as the bare word. The widget
    -- entity still lands last (nil here), so a grid of N buttons needs one function instead of N wrappers.
    ui.fire_button("probe.LuaScript.withArg(3)")
    t.eq("number arg", args[1].literal, 3)
    t.eq("literal + entity arity", args[1].argc, 2)
    if legacyEntities then
        t.check("legacy entity follows the arg", args[1].entityType == "number" and not args[1].entityNil)
    else
        t.check("entity follows the arg as nil", args[1].entityNil)
    end
    ui.fire_button("probe.LuaScript.withArg(stamina)")
    t.eq("bare word is a string", args[2].literal, "stamina")
    ui.fire_button("probe.LuaScript.withArg(-1.5)")
    t.eq("negative float arg", args[3].literal, -1.5)
end

function _animate(self, dt)
    if finished then return end
    finished = true
    local expectedType = legacyEntities and "number" or "userdata"
    local readBack = scene.get("probe.LuaScript.varEntity")
    t.check("script var push preserves entity mode", type(varEntity) == expectedType)
    t.check("script var URL read preserves entity mode", type(readBack) == expectedType)
    t.check("script var entity survives synchronization", varEntity == expectedEntity and readBack == expectedEntity)
    t.done()
end
