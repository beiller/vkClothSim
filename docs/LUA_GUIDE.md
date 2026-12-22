# Lua scripting guide

Hand-written companion to the auto-generated [`LUA_API.md`](LUA_API.md) (the per-function reference,
regenerated from the C++ annotations). This guide covers the conventions that cut across the API:
how data is shaped, how entities/names/refs/URLs relate, and what a scene script looks like.

## Quick start

A scene is a `.json` in `assets/scenes/` whose objects can carry a `"script"` field pointing at a Lua module
(`{ "name": "hello", "script": "scenes/hello_world" }`); the engine attaches it to that object's entity, and
the script builds and drives the scene. Everything below comes from `hello_world.lua`:

```lua
local uib = require("ui")

spin_speed = 1.0   -- top-level vars are bindable via "hello.LuaScript.spin_speed"

function _on_ready(self)                          -- once, when the script is ready
    local camera = scene.entity("cam")
    camera:emplace("Transform", { pos = { 0, 1.2, 4 } })
    camera:emplace("Camera", { fovDeg = 50, active = true })
    camera:attach_script("scenes/camera")   -- fly camera (look + wasd/qe)

    local tex = graphics.load_texture("cloth_albedo.png", "cube_tex")
    local mat = scene.entity("mat_cube")
    mat:emplace("Material", { baseColor = { 1, 1, 1 }, metallic = 0.1, roughness = 0.4, tex = tex })

    self.cube = scene.entity("cube")               -- per-instance state lives on self
    self.cube:emplace("Transform", { pos = { 0, 0, 0 } })
    local g = scene.entity()
    g:emplace("Geometry", mesh.box({ 0.5, 0.5, 0.5 }))
    self.cube:emplace("Renderable", { geom = g })
    self.cube:emplace("MaterialRef", { material = mat })

    local win = uib.make_window("hello world", 320, 200, { 0, 1.5, 2.8 })
    uib.bind_slider(uib.tab(win, "scene"), "spin speed (rad/s)", "hello.LuaScript.spin_speed", 0, 10.0)
end

function _animate(self, dt)                        -- every graphics frame
    local pose = self.cube:get_pose()
    self.cube:set_pose(pose.pos, math.qmul(math.qaxis({ 0.5, 0.5, 0 }, spin_speed * dt), pose.quat))
end

```

## Type conventions

| type | Lua shape | notes |
|---|---|---|
| `entity` | `3dsim.Entity` userdata | opaque handle; compare with `==`, use as a table key, pass to any entity arg; `.id` is the full integer ID |
| `vec3` / color | `{x, y, z}` | flat 1-based array: `v[1]` = x, `v[2]` = y, `v[3]` = z |
| `quat` | `{x, y, z, w}` | **w is last**: identity = `{0, 0, 0, 1}` |
| `number[]` (Geometry, fit) | flat interleaved | `{x,y,z, x,y,z, ...}`; indices 0-based in Geometry |
| `entity-ref` (component fields) | handle/integer ID **or** world-name string | null reads as nil; arrays preserve exact full IDs |

Rules of thumb:

- Positions/rotations you *read* come back as `{pos = {x,y,z}, quat = {x,y,z,w}}` tables
  (`scene.get_pose`, `scene.world_pose`); positions you *write* are bare arrays.
- A component field that is a vec3 reads through a live view as `{x,y,z}` — index it, don't destructure:
  `local x = t.pos[1]`. Vector/quat/array reads are snapshots; assign the whole field to write through.
- Vertex data (`Geometry.pos/nrm/uv`, `physics.fit_capsule`) is flat xyz-interleaved; `idx` is 0-based.

## Entities, names, refs, URLs

- **Entity** — a read-only `3dsim.Entity` userdata handle from `scene.entity()`, lookup, spawn, refs, physics hits, or
  script instances. It is a plain container until components are emplaced. Handles compare with `==` and are interned
  per Lua state, so aliases work as table keys. `type(e)` is `"userdata"`; `e.id` is the full integer identity for
  serialization or numeric formatting. Handle-versus-integer equality is false and entity arithmetic is not emulated.
- **Entity methods** — `e:emplace`, `e:replace`, `e:get_component`, `e:has_component`, `e:get_name`, `e:get_parent`,
  `e:get_children`, `e:add_child`, `e:get_pose`/`e:set_pose`/`e:get_world_pose`, `e:attach_script`, `e:get_script`, and
  `e:destroy` are shorthand for the equivalent scene operations and require actual handles, not raw `.id` integers.
  `scene.handle(value)` explicitly converts a handle, integer ID, or world name. Existing `scene.*` functions accept
  both handles and legacy integer IDs.
- **World name** — an optional string attached at creation (`scene.entity("cam")`) or by spawn key. Lookup uses
  `scene.get_entity(name)`; destruction releases it. Names are not forced to be unique, but name-based URL resolution
  rejects duplicates. Handle/id targets preserve identity even for unnamed or duplicate-named entities.
- **Ref fields** — component fields of kind `ref`/`ent_arr` (e.g. `Collider.shape`, `Renderable.geom`,
  `RigidBody.colliders`) accept a handle, legacy integer ID, or world-name string. Null scalar refs read as nil. Clear
  one with `view.ref = nil` or explicit `scene.set(target, field, nil)`; a nil key in a field-table means “omitted.”
  Empty arrays clear the field. Sparse arrays and null entity-array entries are rejected rather than truncated. Inside
  one `scene.spawn` call, names resolve against the spawn's own keys first, then the world:

  ```lua
  local e = scene.spawn({
      col  = { CapsuleShape = { halfLen = 0.5, radius = 0.3 } },
      body = { Transform = { pos = {0, 1, 0} },
               RigidBody = { mass = 10, colliders = { "col" } } },   -- resolves to e.col
  })
  ```

- **Lifetime** — `e:is_valid()` checks the full current entity generation. Destroying invalidates every alias; live
  methods then raise a clear error, while `.id`, equality, and same-scene `e:destroy()` remain safe. A recycled entity
  has a different identity and an old handle cannot destroy it. Scene reset closes the old Lua state and invalidates
  its epoch; cross-reset handle escape is unsupported. EnTT generation wrap is a current-generation limitation, detailed
  in [LUA_ERGONOMICS.md](../LUA_ERGONOMICS.md).
- **Compatibility** — `--legacy-entities` keeps producer returns and null refs/callback args as integers for older
  scripts. Handle methods require default handle mode, so migrated code does not run in this compatibility mode. New
  code should use handles and nil nulls. Parse-only `graphics.gltf(path)` and raw geometry inputs remain ordinary data
  tables; they do not manufacture entities or handles.
- **URLs** — dot-paths used by `scene.get`/`scene.set`, UI binding (`Bind.url`), and callbacks:
  - `"Name.Component.field"` — a reflected field (e.g. `"mat_cube.Material.metallic"`). Names may contain
    dots; the last two segments are always `Component.field`.
  - `"@full-id.Component.field"` — a direct full-identity target, used for handle/id animation and ref access.
  - `"name.LuaScript.var"` — a top-level script variable. The mirror supports numbers, booleans, strings, flat vec3/quat
    tables, and entity handles; writes update the module immediately and explicit nil clears the var.
  - `"name.LuaScript.fn"` — a function to call on click/change. Button/widget entity args are handles; `ui.fire_button`
    supplies nil without changing callback argument positions.

## Components and live views

- Create with `scene.emplace(e, "Type", fields)`, rewrite with `scene.replace` (must exist), remove with
  `scene.remove`. Valid types/fields: see the **components** section of [LUA_API.md](LUA_API.md); omitted
  fields take their C++ defaults.
- `e:get_component("Type")` returns a **live view**: every read resolves the current entity+type and every write goes
  straight in. Absent-component reads return nil and writes error; destroyed/recycled
  entity views error on reads and writes. Re-emplacing the same type makes an existing view live again.
- The usual animation loop: snapshot → mutate → write back (`get_pose`/`set_pose`), or drive fields through
  `scene.animate` (keyframes) / UI `Bind`s.

## Script modules

A file attached with `scene.attach_script(e, file, params)` should **return a table**: hooks and bindable
vars are looked up on the returned module (with no return, the file's environment table is used). The engine calls:

| hook | when | use for |
|---|---|---|
| `_on_ready(inst)` | once after load | build entities/UI; `inst.params` = the `params` arg |
| `_animate(inst, dt)` | every graphics frame | visual motion, UI polling |
| `_physics(inst, dt)` | every frame before the Jolt step | kinematic poses, forces, impulses |

`inst` is a per-attach table: `inst.entity` is the attached entity handle; its `__index` is the module, so module
functions act as methods and you can keep per-instance state on it (`self.cube = ...`). Top-level variables
in the module are exposed as `"name.LuaScript.<var>"` URLs — that's how UI sliders bind to script state. Supported
mirror types are numbers, booleans, strings, flat 3/4-number vec3/quat tables, and entity handles. Nested tables and
locals stay private. Active type tags prevent an old numeric mirror from overwriting a handle after a type change;
`scene.set` updates the module immediately, and explicit nil clears a var.

Scripts reach each other's instances directly: `scene.attach_script` activates immediately and returns the
fresh `inst`, and `scene.get_script(name|entity)` fetches another entity's `inst` as a plain table — read or
write its per-instance fields, call its methods with its own self (`other:fn()`). Fetch fresh; the table goes
stale when the entity is destroyed or re-attached.

Shared modules (e.g. `char_ctrl.lua`) return a plain table of functions and are used with `require`; only
*attached* scripts get hooks.

## The `ui` stdlib (`require("ui")`)

Every widget is plain components (UIWidget marker + Parent + one widget component + optional Bind), so you
can also build them by hand. Helpers:

```lua
local uib = require("ui")
local win  = uib.make_window("title", 320, 200, { 0, 1.5, 2.8 })  -- pos required (world space)
local tab  = uib.tab(win, "scene")                                -- a UITab under the window
uib.text(tab, "a line of text")
-- bind to "name.Component.field" or "name.LuaScript.var"; lo/hi default to the field's own range
uib.bind_slider(tab, "spin (rad/s)", "hello.LuaScript.spin_speed", 0, 10.0, "%.2f")
uib.editor(uib.tab(win, "editor"))   -- auto-generated inspector for every named entity
```

`uib.build(parent, spec)` interprets a widget spec array (`section`, `slider-f`, `slider-i`, `checkbox`,
`color`, `drag-v3`, `text`, `button`) — the same vocabulary scene jsons use. Buttons take
`action = "name.LuaScript.fn"`; value widgets take an optional `change` callback URL.

## The `mesh` stdlib (global)

Geometry builders returning a Geometry field table (`{pos, nrm, uv, idx}`, 0-based indices):

| builder | params |
|---|---|
| `mesh.box({hx, hy, hz})` | half extents |
| `mesh.sphere(p)` | `{radius = 1, subdiv = 4}` |
| `mesh.capsule(p)` | `{radius, halfLen, S?, M?}` |
| `mesh.taperedCapsule(p)` | `{halfHeight, bottomRadius, topRadius, S?, M?}` |
| `mesh.cone(p)` | `{radius, halfLen, S?, M?}` |
| `mesh.arrow(p)` | `{len = 1, radius?, headLen?, headRadius?}` |
| `mesh.plane(p)` / `mesh.quad(p)` | `{cw, ch, span}` / `{w, h}` |
| `mesh.planeCons(p)` / `mesh.ballCons(p)` | constraint-solver variants (soft bodies) |
| `mesh.createAxis(opts)` | spawns a 3-axis gizmo entity: `{pos?, quat?, len?}` |

Usage: `scene.emplace(g, "Geometry", mesh.box({0.5, 0.5, 0.5}))`, then point a `Renderable.geom` at it.

## Where to look next

- Per-function signatures, return shapes and examples: [LUA_API.md](LUA_API.md) (auto-generated).
- Handle identity, null/stale/reset semantics, exact refs, and migration rules: [LUA_ERGONOMICS.md](../LUA_ERGONOMICS.md).
- Component field tables (types + ranges): the **components** section of LUA_API.md, generated from
  `src/core/reflect.hpp`.
- Real-world usage: `assets/scenes/hello_world.lua` (building a scene), `char_ctrl.lua` (rigid-body character
  controller with joints), `caps_fit.lua` (fit_capsule workflow).
