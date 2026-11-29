# SELECTION FEATURE — plan

Select a physics object in VR (squeeze, hold-to-track, release-to-commit) and see its
editable fields in a new "Currently selected" tab of the **existing** metrics window.

## Constraints

- **Do not move or resize existing UI.** The metrics window stays at `{0.45, 1.72, 2.8}`,
  160×180 px, and its metrics text keeps rendering exactly as today.
- No new windows. One tab added to the existing one.
- Pure Lua + one line of naming; no C++ changes for the MVP.

## Verified facts (from investigation)

- **Input plumbing exists end-to-end.** XR actions → `XrController` (`src/xr/xr_frame.hpp`:
  `triggers[2]`, `axis[2]`, `buttons[2]`, aim pose) → `ControllerInput` component on
  `"controller L/R"` entities (`stepControllers`, `src/systems.cpp:138`) → Lua reads via
  `scene.get(ctrlH, "ControllerInput.X")`. **Squeeze (`trigger_1`) and button B are unused
  in VR.** Trigger = grab (`vr_controller.lua`); A + stick-Y = UI canvas (C++ side).
- **Picking exists.** `physics.raycast(origin, dir, maxDist, excludes?, layer?)` →
  `{hit, pos, dist, entity}` (`src/script/api_scene.cpp:411`). Aim-ray construction
  (`rootPos + aim_pos`, `fwd = qrot(aimQ, {0,0,-1})`) already in `vr_controller.lua`.
- **Windows are parentable entities** (Transform + UICanvas + Renderable + KinematicBody
  layer 2) — `uib.make_window` (`assets/scenes/ui.lua:10`).
- **Tab rendering** (`src/ui/ui.cpp`, `drawKids`): non-tab child widgets draw first, the
  tab bar after. Adding a tab to the metrics window leaves the metrics text in place,
  above the new tab bar. Nothing moves.
- **Window flags** `WIN_FLAGS = 294` = NoSavedSettings|NoMove|NoResize|**NoScrollbar** →
  content taller than 160×180 is **clipped, not scrolled**. The tab must stay compact
  (~5–6 widget lines below the metrics text + tab bar).
- **Binds resolve per frame** (`bindResolve` in `uiFrame`) from static `"name.Component.field"`
  URL strings; value widgets are read-write (Bind Both), refs/strings/arrays read-only.
  Re-targeting a widget at another entity = rebuilding it with a new URL (field sets differ
  per entity type, so rebuild-on-change is the clean mechanism).
- **`uib.build(parent, spec)`** (exported) supports section / slider-f / slider-i / checkbox /
  color / drag-v3 / text / button — enough to generate the tab content from a selected
  entity's components with no new ui.lua code. `scene.get("<full url>")` reads values;
  `scene.name(e)` / `scene.has(e, comp)` / `scene.components(e)` / `scene.fields(comp)` exist.
- **Selection targets are colliders, not renderables.** Ragdoll bones are named RigidBody
  entities (`"pelvis"`, …); ground/cloth/UI windows too. The skinned mesh has no collider
  (pointing at the demon selects its nearest bone body).
- Unnamed entities can't be bound (URLs are name-based) → auto-name on selection if needed.
- Each scene script has its own Lua state; the "global" selection lives in `select.lua`'s
  module scope (one instance per scene).

## Design

### Input & picking
- **Button: squeeze** (right hand first; both hands later if wanted).
- **Hold-to-track, release-to-commit:**
  - Squeeze down → each physics frame: raycast from aim pose, range-capped (~10 m),
    `excludes = {handAnchor}`, skip layer 2 (UI windows). Hit → small marker sphere at
    `hit.pos`, parented to the hit body (existing `spawnMarker` pattern) so it rides along.
  - Squeeze up → last hovered entity becomes **the selection** (single global, in
    `select.lua` scope); tab rebuilds. Marker stays on the selected body.
  - Release with no hit, or release on the already-selected body → **deselect**: marker
    removed, tab shows "— nothing selected —".
- Cost: one Jolt raycast per physics frame while squeezing; zero otherwise.
- Non-VR runs: controllers inactive → module is a no-op (same pattern as `vr_controller`).

### Display — "Currently selected" tab in the existing metrics window
- Tab entity created once at init (`uib.tab(metricsWin, "Currently selected")`); only its
  children are rebuilt on selection change (tracked in a Lua array, destroyed via
  `scene.destroy`). Rebuild happens on button release only — never per frame.
- Content = compact curated spec generated from the selected entity's components, built
  with `uib.build`. Budget ~5–6 lines (NoScrollbar clipping):
  1. text: `<name> — <RigidBody|KinematicBody>` (read-only)
  2. slider-f: mass        3. slider-f: damping
  4. slider-f: friction    5. slider-i: layer
  (Transform pos as drag-v3 if it fits; quat skipped — 4 sliders + text is the safe set.)
- Fields present on the entity only (kinematic ground → just name/kind/pos). Values are
  live (Bind Both syncs in every frame) and **editable** — dragging mass/damping writes
  straight to the component.
- Deselected: single text line "— nothing selected —".

### Files touched
| file | change |
|---|---|
| `assets/scenes/select.lua` | **new** (~120 lines): input, raycast, state, marker, tab rebuild |
| `assets/scenes/caps_fit.json` | add `{ "name": "sel", "script": "scenes/select" }` after `"caps"` |
| `assets/scenes/caps_fit.lua` | name the metrics window entity (`scene.replace(win, "Name", {id = "metrics win"})`) so select.lua can find it — position/size/widgets untouched |
| — | no C++ changes; no ui.lua changes (uses exported `tab`/`build`/`text`) |

select.lua resolves the window lazily on first tick (`scene.get_entity("metrics win")`),
like `vr_controller` resolves its controller entities — robust to script ready-order.

## Phases

1. **MVP** — everything above: squeeze select, tracking marker, compact editable tab.
2. **Richer content** (needs the clipping budget relaxed or a follow-up decision on window
   size — out of scope per "don't move the UI"):
   - `FitInfo` component written to bone bodies at build time in `ragdoll.lua`
     (part count, underfit/overhang/score) → appears as fields wherever the entity is
     inspected; add its 1–2 most useful lines to the compact tab.
   - Read-only collider-shape section (follow `colliders` refs → TaperedCapsule segments).
   - Laser brightens on hover: needs `vr_controller.lua` to expose/name its laser entities
     (cross-script visual hook) — or select.lua draws its own thin beam.
3. **Actions on the selection** — `UIButton` widgets (`target_url = "sel.LuaScript.<fn>"`,
   same dispatch as slider `change_url`; verify hook wiring when implementing): e.g.
   "clear", "toggle debug capsules", freeze/release.

## Edge cases

- `handAnchor` excluded from the ray (its collider sits at the ray origin — same reason
  grab excludes it).
- Layer 2 skipped so UI windows are never selectable.
- Unnamed hit body → assign a stable `Name` on selection so binds work.
- Re-selecting the selected body toggles it off.
- Selection pointing at a destroyed entity (body removed) → treat as deselected next frame.
- Grab and select coexist: trigger grabs, squeeze selects; grabbing the selected body is
  fine (marker rides along as its child).

## Open questions

- Both hands or right-only for MVP? (Plan: right-only; `ControllerInput` per hand makes
  extending trivial.)
- Marker style: small sphere at hit point (plan) vs. nothing until commit.
