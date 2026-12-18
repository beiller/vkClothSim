-- the shared scene-ui builder: interprets a scene json "ui.widgets" spec (buildUi); the
-- widget vocabulary lives here, not in C++. every widget is plain components:
-- a UIWidget marker + Parent + one widget component (+ Bind for bound values).

local M_PER_PX = 0.0022   -- uniform m/px, preserves aspect
local WIN_FLAGS = 294     -- ImGui NoSavedSettings | NoMove | NoCollapse | NoResize (scrollbars stay enabled)

-- a UI canvas window: canvas (GPU texture + quad + collider) plus the window that fills it;
-- pos is the canvas world position — required, there is no default placement; flags overrides the
-- default WIN_FLAGS (ImGuiWindowFlags bitmask) for per-window chrome choices
function make_window(title, w, h, pos, flags)
    if not pos then error("make_window: pos {x,y,z} is required") end
    local ws = M_PER_PX
    local canvas = scene.entity()
    scene.replace(canvas, "Transform", { pos = pos })
    scene.emplace(canvas, "UICanvas", { w = w * ws, h = h * ws })
    scene.emplace(canvas, "GPUTexture", { w = w, h = h })
    local geom = scene.entity()
    scene.replace(geom, "Geometry", mesh.quad({ w = w * ws, h = h * ws }))
    local shape = scene.entity()
    scene.replace(shape, "BoxShape", { half = { w * ws / 2, h * ws / 2, 0.01 } })
    local col = scene.entity()
    scene.replace(col, "Collider", { shape = shape })
    scene.replace(canvas, "Renderable", { geom = geom, noShadow = true })
    local matEnt = scene.entity()
    -- unlit UI: the canvas rides the emissive slot (emissive white) so it shows even in darkness; tex
    -- stays bound because the shader takes blend alpha from alb.a, and black baseColor + metallic 1
    -- zeroes the lit contribution (no diffuse lobe, F0 black -> no specular sheen over the panel)
    scene.replace(matEnt, "Material", { baseColor = { 0, 0, 0 }, metallic = 1.0, tex = canvas,
                                        texEmissive = canvas, emissive = { 1, 1, 1 }, alphaMode = 2 })
    scene.replace(canvas, "MaterialRef", { material = matEnt })
    -- UI windows live on layer 2: only the UI pointer raycasts that layer
    scene.replace(canvas, "KinematicBody", { colliders = { col }, layer = 2 })
    -- named so its own fields are bindable (the selection tab lists the selected window's fields); %d because
    -- C-pushed numbers are floats ("4.0" in a string)
    local win = scene.entity(string.format("win_%d", ui.seq()))
    scene.emplace(win, "UIWindow", { title = title, canvas = canvas, w = w, h = h, flags = flags or WIN_FLAGS, order = ui.seq() })
    return win
end

-- one widget entity: UIWidget marker + Parent + the component with its fields (+ Bind when bound).
-- Named "w<seq>" so name-based bind URLs can target it (the selection tab's editable child listing);
-- %d because C-pushed numbers are floats ("4.0" in a string)
local function widget(parent, comp, fields, bind)
    local e = scene.entity(string.format("w%d", ui.seq()))
    scene.replace(e, "Parent", { e = parent })
    scene.emplace(e, "UIWidget", { order = ui.seq() })
    scene.emplace(e, comp, fields)
    if bind then
        scene.emplace(e, "Bind", { url = bind })
    end
    return e
end

-- convenience for direct use in scene scripts (the same components as build())
function tab(win, label)
    return widget(win, "UITab", { label = label })
end

function text(parent, label)
    return widget(parent, "UIText", { label = label })
end

function section(parent, label)
    return widget(parent, "UISection", { label = label, collapsible = false })
end

-- action is a "name.LuaScript.fn" URL, optionally with one literal argument: "game.LuaScript.use_slot(3)" (digits
-- pass as a number, anything else as the bare word) - see ui.fire_button. The widget entity always arrives last.
function button(parent, label, action, icon)
    return widget(parent, "UIButton", { label = label, target_url = action, icon = icon })
end

-- a bare glyph in the flow (a heart beside a number): no button chrome, no click. w/h are canvas px;
-- pass h only and the width follows the PNG's aspect
function image(parent, src, w, h)
    return widget(parent, "UIImage", { src = src, w = w or 0, h = h or 0 })
end

-- layout marker: the next sibling draws on the same row. This is the only way to build rows/grids -
-- ImGui stacks vertically otherwise. gap = extra px between the two items (0 = default spacing)
function same(parent, gap)
    return widget(parent, "UISame", { gap = gap or 0.0 })
end

-- layout bracket: everything between group() and end_group() becomes one item, so a block taller than it is
-- wide (a health number over a mana number) sits beside a row of buttons instead of pushing the row down
function group(parent)
    return widget(parent, "UIGroup", { close = false })
end

function end_group(parent)
    return widget(parent, "UIGroup", { close = true })
end

-- "name.Component.field" (names may contain dots: the last two segments are Component.field)
local function parseBind(b)
    local field = b:match("%.[^%.]+$"):sub(2)
    local rest = b:sub(1, #b - #field - 1)
    local comp = rest:match("[^%.]+$")
    return scene.get_entity(rest:sub(1, #rest - #comp - 1)), comp, field
end

-- the field's own lo/hi (nil for script vars: they expect explicit lo/hi)
local function fieldRange(comp, field)
    if comp == "LuaScript" then
        return nil, nil
    end
    for _, f in ipairs(scene.fields(comp)) do
        if f.name == field then
            return f.lo, f.hi
        end
    end
    error("unknown field " .. comp .. "." .. field)
end

-- a float slider bound to "name.Component.field" (or a script var): initial value from the
-- field; lo/hi default to the field's own range; change = an optional "name.LuaScript.fn" callback
function bind_slider(parent, label, bind, lo, hi, fmt, change)
    local ent, comp, field = parseBind(bind)
    local flo, fhi = fieldRange(comp, field)
    local fields = { label = label, value = scene.get(bind), lo = lo or flo or 0.0, hi = hi or fhi or 1.0, fmt = fmt or "%.2f" }
    if change then
        fields.change_url = change
    end
    return widget(parent, "UISliderF", fields, bind)
end

-- unbound integer slider (its value lives in the widget's own field; no Bind); `change` is an optional
-- "name.LuaScript.fn" called with the widget entity as arg 1 while the user drags it
function slider_i(parent, label, value, lo, hi, change)
    local fields = { label = label, value = value, lo = lo, hi = hi }
    if change then
        fields.change_url = change
    end
    return widget(parent, "UISliderI", fields)
end

local VALUE_WIDGETS = { ["slider-i"] = "UISliderI", checkbox = "UICheckbox", color = "UIColorEdit", ["drag-v3"] = "UIDragV3" }

function build(parent, spec)
    for _, w in ipairs(spec) do
        local t = w.type
        if t == "section" then
            local sec = widget(parent, "UISection", { label = w.label, collapsible = (w.collapsible == nil) and true or w.collapsible })
            if w.children then
                build(sec, w.children)
            end
        elseif t == "slider-f" then
            bind_slider(parent, w.label, w.bind, w.lo, w.hi, w.fmt, w.change)
        elseif VALUE_WIDGETS[t] then
            local ent, comp, field = parseBind(w.bind)
            local flo, fhi = fieldRange(comp, field)
            local fields = { label = w.label, value = scene.get(w.bind) }
            if t == "slider-i" then
                fields.lo = w.lo or flo or 0
                fields.hi = w.hi or fhi or 1
            elseif t == "drag-v3" then
                fields.speed = w.speed or 0.1
            end
            if w.change then
                fields.change_url = w.change
            end
            widget(parent, VALUE_WIDGETS[t], fields, w.bind)
        elseif t == "text" then
            text(parent, w.label)
        elseif t == "button" then
            widget(parent, "UIButton", { label = w.label, target_url = w.action })
        else
            error("unknown widget type '" .. t .. "'")
        end
    end
end

-- one editor field widget: value widgets are read-write (Bind Both); refs/strings/arrays are
-- read-only text (Bind Read); quats are skipped (shown via their component-wise sliders)
local function fieldWidget(parent, label, kind, f, bind)
    if kind == "slider_f" then
        return widget(parent, "UISliderF", { label = label, value = 0.0, lo = f.lo, hi = f.hi }, bind)
    elseif kind == "slider_i" then
        return widget(parent, "UISliderI", { label = label, value = 0, lo = f.lo, hi = f.hi }, bind)
    elseif kind == "checkbox" then
        return widget(parent, "UICheckbox", { label = label, value = false }, bind)
    elseif kind == "color" then
        return widget(parent, "UIColorEdit", { label = label }, bind)
    elseif kind == "drag_v3" then
        return widget(parent, "UIDragV3", { label = label }, bind)
    elseif kind == "quat" then
        return nil  -- shown via its component-wise sliders (qx..qw / hx..hz)
    end
    -- read-only text: named + labeled with the field name (bound text shows only the value; the label
    -- is what a section header shows when this widget is listed as a child in the selection tab)
    local e = scene.entity(string.format("w%d", ui.seq()))
    scene.replace(e, "Parent", { e = parent })
    scene.emplace(e, "UIWidget", { order = ui.seq() })
    scene.emplace(e, "UIText", { label = label })
    scene.emplace(e, "Bind", { url = bind, dir = 1 })
    return e
end

-- one entity's fields grouped by component: a UISection (plain text heading, always open) per
-- component (heading = the component name), plain field-name labels; each widget bound to
-- "name.Component.field" (read-write for value widgets, read-only text for refs/strings/arrays).
-- Returns the created widget entities.
function entity_editor(parent, ent)
    local out = {}
    for _, comp in ipairs(scene.components(ent)) do
        local sec = widget(parent, "UISection", { label = comp, collapsible = false })
        out[#out + 1] = sec
        for _, f in ipairs(scene.fields(comp)) do
            local w = fieldWidget(sec, f.name, f.kind, f, scene.name(ent) .. "." .. comp .. "." .. f.name)
            if w then
                out[#out + 1] = w
            end
        end
    end
    return out
end

-- the scene editor: one UISection per named entity, its fields grouped by component. Widget entities
-- (named "w<seq>") are skipped here - they belong to a window's tree, listed in the selection tab.
function editor(tab)
    for _, ent in ipairs(scene.named()) do
        if not scene.has(ent.entity, "UIWidget") then
            local comps = scene.components(ent.entity)
            if #comps > 0 then
                local sec = widget(tab, "UISection", { label = ent.name, collapsible = true })
                entity_editor(sec, ent.entity)
            end
        end
    end
end

-- the per-scene main ui window: the engine calls this with the whole scene json;
-- a scene with no "ui" block (or ui.hidden) gets no window
function main(spec)
    local u = spec.ui
    if not u or u.hidden then return end
    local size = u.size or { 320, 720 }
    local win = make_window(u.title or spec.name or "scene", size[1], size[2], u.pos or { 0, 1.5, 2.8 })
    if u.widgets then
        build(tab(win, "scene"), u.widgets)
    end
    editor(tab(win, "editor"))
end
