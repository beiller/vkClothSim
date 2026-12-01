-- VR selection (right hand): squeeze = hold-to-track, a marker rides whatever the aim ray hits;
-- release = commit. Desktop: left-click selects through the camera at the cursor. The selection ray
-- only sees bodies on one collision layer - switchable 1..7 via the "select layer" slider in the tab
-- (default 2 = UI windows + pins; 1 = rigid bodies and other default-layer kinematics). The "Currently
-- selected" tab in the ragdoll demo window shows the selection's fields plus, for a window, its whole
-- widget tree as editable sections. No-op without a headset/mouse.

local uib = require "ui"

local kRange = 10.0
local kMarkerRadius = 0.025
local kMaxListedKids = 300 -- cap on widgets the child listing creates (a dev "editor" tab can hold thousands)

local selLayer = 2 -- collision layer the selection ray works on (set by the tab's slider)
local grab = nil -- { body, anchor, origParent, dist, dir0 } while a mouse drag holds a layer-2 kinematic body

local ctrlH, rootH
local mouseH
local prevLmb = false
local tabEnt = nil
local tabKids = {}
local sel = nil -- committed selection (entity)
local hover = nil -- last hovered selectable entity while holding
local hoverHit = nil -- raw hit while holding (nil = empty space; a UI window is a hit, not empty)
local tracking = false
local misses = 0 -- ticks without the ragdoll demo window before creating a fallback
local marker = nil
local markerOn = nil -- body the marker is parented to
local markerGeom, markerMat

function _on_ready(self)
    local g = scene.entity()
    scene.replace(g, "Geometry", mesh.sphere({ radius = kMarkerRadius, subdiv = 2 }))
    markerGeom = g
    local m = scene.entity("select_marker_mat")
    scene.replace(m, "Material", { baseColor = {0, 0, 0}, emissive = {3, 2.2, 0.4} })
    markerMat = m
end

-- aim ray from the right controller: origin = vr root + aim pos, dir = aim -z (aim poses are in
-- the vr root's frame, same construction as the grab code in vr_controller.lua)
local function aimRay()
    local rp = scene.component(rootH, "Transform").pos
    local ap = scene.get(ctrlH, "ControllerInput.aim_pos")
    local aq = {scene.get(ctrlH, "ControllerInput.aim_qx"), scene.get(ctrlH, "ControllerInput.aim_qy"),
                scene.get(ctrlH, "ControllerInput.aim_qz"), scene.get(ctrlH, "ControllerInput.aim_qw")}
    return {rp[1] + ap[1], rp[2] + ap[2], rp[3] + ap[3]}, math.qrot(aq, {0, 0, -1})
end

-- a hit is selectable when its body sits on the selected layer (both body types)
local function usable(hit)
    if not hit or not hit.entity then
        return nil
    end
    local e = hit.entity
    if scene.has(e, "KinematicBody") and scene.component(e, "KinematicBody").layer == selLayer then
        return e
    end
    if scene.has(e, "RigidBody") and scene.component(e, "RigidBody").layer == selLayer then
        return e
    end
    return nil
end

-- the tab's "select layer" slider (change_url passes the widget entity)
function onLayerChange(w)
    selLayer = scene.component(w, "UISliderI").value
end

-- a raycast hits the window's canvas body; the widget tree hangs off the UIWindow entity
local function windowEntity(e)
    if scene.has(e, "UICanvas") then
        for _, w in ipairs(scene.find_components("UIWindow")) do
            local u = scene.component(w, "UIWindow")
            if u.canvas == e then
                return w
            end
        end
    end
    return e
end

local function labelOf(e)
    for _, comp in ipairs(scene.components(e)) do
        local c = scene.component(e, comp)
        if c and c.label then
            return c.label
        end
    end
    return "widget"
end

-- parent -> children map over the window's widget subtree (entities are integers: valid table keys)
local function childMap(all)
    local m = {}
    for _, d in ipairs(all) do
        local p = scene.component(d, "Parent")
        if p and p.e then
            local kids = m[p.e]
            if not kids then
                kids = {}
                m[p.e] = kids
            end
            kids[#kids + 1] = d
        end
    end
    return m
end

-- the selected window's widget tree as editable sections: one section per child (its label), the
-- child's own fields, then its children; `skip` prunes the selection tab's own subtree. Children are
-- visited in UI order and creation stops at the kMaxListedKids budget; returns the created widgets
-- and true when the listing was truncated
local function buildChildTree(parent, e, map, skip, budget)
    local out = {}
    local kids = map[e]
    if not kids then
        return out, false
    end
    table.sort(kids, function(a, b)
        local wa, wb = scene.component(a, "UIWidget"), scene.component(b, "UIWidget")
        return (wa and wa.order or 0) < (wb and wb.order or 0)
    end)
    for _, c in ipairs(kids) do
        if c == skip then
        elseif budget.n <= 0 then
            return out, true
        else
            local sec = uib.section(parent, labelOf(c))
            out[#out + 1] = sec
            budget.n = budget.n - 1
            for _, w in ipairs(uib.entity_editor(sec, c)) do
                out[#out + 1] = w
                budget.n = budget.n - 1
            end
            local sub, trunc = buildChildTree(sec, c, map, skip, budget)
            for _, w in ipairs(sub) do
                out[#out + 1] = w
            end
            if trunc then
                return out, true
            end
        end
    end
    return out, false
end

-- small sphere riding the tracked/selected body at the world hit point (world_pose, not the local
-- Transform, which differs for a parented kinematic body)
local function placeMarker(body, worldPos)
    if marker and markerOn ~= body then
        scene.destroy(marker)
        marker = nil
    end
    local wt = scene.world_pose(body)
    local lp = math.qrot(math.qinv(wt.quat), math.vsub(worldPos, wt.pos))
    if not marker then
        marker = scene.entity()
        scene.replace(marker, "Transform", { pos = lp })
        scene.replace(marker, "Renderable", { geom = markerGeom, noShadow = true })
        scene.replace(marker, "MaterialRef", { material = markerMat })
        scene.add_child(body, marker)
    else
        scene.replace(marker, "Transform", { pos = lp })
    end
    markerOn = body
end

local function clearMarker()
    if marker then
        scene.destroy(marker)
        marker = nil
        markerOn = nil
    end
end

-- bind URLs are static per widget, so re-targeting the tab at another entity = destroy + recreate
-- its children; only happens on selection change, never per frame. For a window: its own fields plus
-- its whole widget tree (each child as an editable section); for a body: just its own fields
local function rebuildTab()
    for _, e in ipairs(tabKids) do
        scene.destroy(e)
    end
    tabKids = {}
    -- always-present control: which collision layer the selection ray works on
    tabKids[#tabKids + 1] = uib.slider_i(tabEnt, "select layer", selLayer, 1, 7, "sel.LuaScript.onLayerChange")
    if not sel then
        tabKids[#tabKids + 1] = uib.text(tabEnt, "- nothing selected -")
        return
    end
    local win = windowEntity(sel)
    local u = scene.component(win, "UIWindow") -- nil for non-window layer-2 bodies (e.g. pins)
    local head = (u and u.title) or scene.name(win) or "body"
    tabKids[#tabKids + 1] = uib.text(tabEnt, u and (head .. " (window)") or head)
    if scene.has(sel, "RigidBody") then -- pin button: rigid bodies only
        tabKids[#tabKids + 1] = uib.button(tabEnt, "pin", "sel.LuaScript.pinSelected")
    end
    tabKids[#tabKids + 1] = uib.button(tabEnt, "delete", "sel.LuaScript.deleteSelected")
    for _, e in ipairs(uib.entity_editor(tabEnt, win)) do
        tabKids[#tabKids + 1] = e
    end
    local map = childMap(scene.find_components("UIWidget"))
    local kids, truncated = buildChildTree(tabEnt, win, map, tabEnt, { n = kMaxListedKids })
    for _, w in ipairs(kids) do
        tabKids[#tabKids + 1] = w
    end
    if truncated then
        tabKids[#tabKids + 1] = uib.text(tabEnt, "(child listing truncated - too many widgets)")
    end
end

-- the tab's "pin" button: attach scenes/pin to a fresh host at the selected body's current pose (pin.lua
-- defaults: freq 25, selectRadius 0.05); stateless - repeat clicks / re-pinning after a delete just make more pins
function pinSelected()
    if not sel or not scene.has(sel, "RigidBody") then
        return
    end
    scene.attach_script(scene.entity(string.format("pin_%d", ui.seq())), "scenes/pin", { pinEntity = sel })
end

-- the tab's "delete" button: destroy whatever is selected (a second click on the dead entity is a no-op)
function deleteSelected()
    if not sel then
        return
    end
    scene.destroy(sel)
end

-- mouse grab: the desktop counterpart of the VR trigger's kinGrab - press on a layer-2 kinematic body (a pin or
-- window) and drag. The body is parented in place to a plain transform anchor that exists only while grabbing;
-- its local pose is frozen, so driving the anchor's position moves it. camera.lua skips LMB orbiting while
-- input.mouse_grabbed() is true, so the drag doesn't spin the view.
local function startGrab(mx, my, e, hitPos)
    local r = physics.screen_ray(mx, my)
    if not r then
        return
    end
    local a = scene.entity("mouse anchor")
    scene.replace(a, "Transform", { pos = r.origin }) -- identity quat: the body's orientation never changes
    local pp = scene.component(e, "Parent")
    grab = { body = e, anchor = a, origParent = pp and pp.e or nil,
             dist = math.vlen(math.vsub(hitPos, r.origin)), dir0 = r.dir }
    scene.add_child(a, e, { keepWorld = true })
    input.mouse_grabbed(true)
end

local function releaseGrab()
    local g = grab
    grab = nil
    input.mouse_grabbed(false)
    if not scene.component(g.body, "Transform") then -- destroyed mid-grab: just drop the anchor
        scene.destroy(g.anchor)
        return
    end
    local at = scene.component(g.anchor, "Transform")
    local bt = scene.component(g.body, "Transform")
    if g.origParent then
        scene.add_child(g.origParent, g.body, { keepWorld = true })
    else
        -- the anchor's quat is identity: world pose = anchor pos + local; unparent right after writing it
        scene.replace(g.body, "Transform", { pos = math.vadd(at.pos, bt.pos), quat = bt.quat })
        scene.remove(g.body, "Parent")
    end
    scene.destroy(g.anchor)
end

local function setSelection(e, pos)
    if e == sel then
        return
    end
    sel = e
    rebuildTab()
    if e and pos then
        placeMarker(e, pos)
    elseif not e then
        clearMarker()
    end
end

-- the ragdoll demo window (match by title; the entity name is an opaque win_<seq>)
local function findWin()
    for _, e in ipairs(scene.find_components("UIWindow")) do
        if scene.component(e, "UIWindow").title == "ragdoll demo" then
            return e
        end
    end
    return nil
end

function _physics(self, dt)
    if not tabEnt then
        local win = findWin()
        if not win then
            misses = misses + 1
            if misses > 60 then -- scene without the ragdoll demo window: create our own in its place
                win = uib.make_window("selection", 320, 200, { -1, 1.5, -1 })
            end
        end
        if win then
            tabEnt = uib.tab(win, "Currently selected")
            rebuildTab()
        end
    end
    -- a destroyed selection reads as no Transform: drop it
    if sel and scene.component(sel, "Transform") == nil then
        setSelection(nil)
    end

    -- desktop: left-click selects through the camera at the cursor (same commit semantics as a VR release);
    -- holding LMB on a layer-2 kinematic body also grabs it - drag to move, like the VR trigger
    if not mouseH then
        mouseH = scene.get_entity("mouse")
    end
    if mouseH then
        local mv = scene.component(mouseH, "MouseInput")
        local lmb = mv.button_0
        if grab then
            -- drive the anchor to the cursor ray at the grab depth, relative to where it was on press
            local r = physics.screen_ray(mv.x, mv.y)
            if r then
                scene.replace(grab.anchor, "Transform", {
                    pos = math.vadd(r.origin, math.vsub(math.vscale(r.dir, grab.dist),
                                                        math.vscale(grab.dir0, grab.dist))) })
            end
            if not lmb or not scene.component(grab.body, "Transform") then
                releaseGrab()
            end
        elseif lmb and not prevLmb then
            -- only bodies on the selected layer are visible to the ray (rigid bodies are transparent
            -- when selLayer ~= 1, so a pin behind the model is still clickable at layer 2)
            local hit = physics.raycast_screen(mv.x, mv.y, kRange, nil, nil, selLayer)
            if hit then
                local e = usable(hit)
                if e then
                    setSelection(e == sel and nil or e, hit.pos) -- select, or toggle off the same body
                end
                -- hit but not selectable (rigid body etc.): keep the current selection
            else
                setSelection(nil) -- clicked empty space
            end
            -- grab: layer-2 kinematic bodies only (pins, windows) - the VR trigger's rule
            local ghit = physics.raycast_screen(mv.x, mv.y, kRange, nil, nil, 2)
            if ghit and ghit.entity and scene.has(ghit.entity, "KinematicBody") then
                startGrab(mv.x, mv.y, ghit.entity, ghit.pos)
            end
        end
        prevLmb = lmb
    end

    -- VR: squeeze hold-to-track (inactive without a headset)
    if not ctrlH then
        ctrlH = scene.get_entity("controller R")
    end
    if not rootH then
        rootH = scene.get_entity("vr root")
    end
    if not ctrlH or not rootH then
        return
    end
    if scene.get(ctrlH, "ControllerInput.active") < 0.5 then
        tracking = false
        return
    end
    -- a destroyed selection reads as no Transform: drop it
    if sel and scene.component(sel, "Transform") == nil then
        setSelection(nil)
    end

    local holding = scene.get(ctrlH, "ControllerInput.trigger_1") > 0.5
    if holding then
        tracking = true
        local o, d = aimRay()
        local anchor = scene.get_entity("hand anchor")
        -- only bodies on the selected layer are visible to the ray (same query as the VR grab ray at layer 2)
        local hit = physics.raycast(o, d, kRange, anchor and { anchor } or {}, selLayer)
        hoverHit = hit
        hover = usable(hit)
        if hover then
            placeMarker(hover, hit.pos)
        else
            clearMarker()
        end
    elseif tracking then
        tracking = false
        -- TEMP DEBUG: what did the squeeze track see? (remove once VR selection is verified)
        local he = hoverHit and hoverHit.entity
        print(string.format("[sel] vr release: layer=%d hit=%s", selLayer,
                            he and tostring(scene.name(he) or "(unnamed)") or "none"))
        if not hoverHit then
            setSelection(nil) -- released into empty space
        elseif hover then
            setSelection(hover == sel and nil or hover) -- commit, or toggle off the same body
        end
        -- pointing at a non-selectable (rigid body etc.): keep the current selection
    end
end
