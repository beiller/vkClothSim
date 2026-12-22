#include <GLFW/glfw3.h>

#include "app/engine.hpp"
#include "assets.hpp"
#include "gltf.hpp"
#include "physics/mesh_decomp.hpp"
#include "script/lua_util.hpp"
#include "script/scene_script.hpp"
#include "systems.hpp"
#include "url.hpp"
#include "vk/vkapp.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <unordered_map>

namespace {

void reg(lua_State* L, SceneScript* host, const char* name, lua_CFunction fn) {
    lua_pushlightuserdata(L, host);
    lua_pushcclosure(L, fn, 1);
    lua_setfield(L, -2, name);
}

/// scene.set(target: entity|string, fieldOrValue: string|number|table|entity|nil, value?:
/// number|table|string|entity|nil) | set a reflected field or script variable. Two forms: (entity, "Component.field",
/// value) writes one field, or ("Name.Component.field", value) walks a URL. Numeric, vec3/quat/color, string,
/// entity-ref, and supported LuaScript var values are accepted; explicit nil clears a ref or script var. LuaScript
/// writes update the module immediately. Errors on unknown names, fields, or unsupported types.
int lSet(lua_State* L) {
    auto* self = SceneScript::sSelf(L);
    Engine& w = self->w();
    const auto readVals = [L](int idx) {
        std::vector<float> vals;
        if (lua_istable(L, idx)) {
            for (int i = 1;; ++i) {
                lua_geti(L, idx, i);
                if (lua_isnoneornil(L, -1)) {
                    lua_pop(L, 1);
                    break;
                }
                vals.push_back((float)lua_tonumber(L, -1));
                lua_pop(L, 1);
            }
        } else {
            vals.push_back((float)luaL_checknumber(L, idx));
        }
        return vals;
    };
    std::string err;
    if (luaIsEntity(L, 1) || lua_type(L, 1) == LUA_TNUMBER) {
        const entt::entity e = luaReadEnt(L, 1);
        const std::string field = luaL_checkstring(L, 2);
        entt::entity old = entt::null;
        if (field.starts_with("LuaScript.")) {
            int valueIdx = 3;
            bool pushed = false;
            if (luaIsEntity(L, 3)) {
                lua_pushvalue(L, 3);
                valueIdx = lua_gettop(L);
                pushed = true;
            } else if (lua_isinteger(L, 3) && sceneGetEntRef(w.reg, e, field, old, err)) {
                luaPushEntityHandle(L, luaReadEntRaw(L, 3));
                valueIdx = lua_gettop(L);
                pushed = true;
            }
            const std::string path = field.substr(std::string("LuaScript.").size());
            const bool ok = self->setVarValueForEntity(w.reg, e, path, valueIdx, err);
            if (pushed)
                lua_pop(L, 1);
            if (!ok)
                return luaL_error(L, "scene.set %s: %s", field.c_str(), err.c_str());
            return 0;
        }
        if (luaIsEntity(L, 3) || lua_isnil(L, 3) ||
            (lua_isinteger(L, 3) && sceneGetEntRef(w.reg, e, field, old, err))) {
            const entt::entity value = lua_isnil(L, 3) ? entt::null : luaReadEnt(L, 3);
            if (!sceneSetEntRef(w.reg, e, field, value, err))
                return luaL_error(L, "scene.set %s: %s", field.c_str(), err.c_str());
            return 0;
        }
        const auto vals = readVals(3);
        if (vals.empty() || !sceneSetEnt(w.reg, e, field, vals.data(), (int)vals.size(), err))
            return luaL_error(L, "scene.set %s: %s", field.c_str(), err.c_str());
        return 0;
    }
    const std::string url = luaL_checkstring(L, 1);
    entt::entity old = entt::null;
    if (url.contains(".LuaScript.")) {
        int valueIdx = 2;
        bool pushed = false;
        if (luaIsEntity(L, 2)) {
            lua_pushvalue(L, 2);
            valueIdx = lua_gettop(L);
            pushed = true;
        } else if (lua_isinteger(L, 2) && sceneGetRef(w.reg, url, old, err)) {
            luaPushEntityHandle(L, luaReadEntRaw(L, 2));
            valueIdx = lua_gettop(L);
            pushed = true;
        }
        const bool ok = self->setVarValue(w.reg, url, valueIdx, err);
        if (pushed)
            lua_pop(L, 1);
        if (!ok)
            return luaL_error(L, "scene.set '%s': %s", url.c_str(), err.c_str());
        return 0;
    }
    if (luaIsEntity(L, 2) || lua_isnil(L, 2) || (lua_isinteger(L, 2) && sceneGetRef(w.reg, url, old, err))) {
        const entt::entity value = lua_isnil(L, 2) ? entt::null : luaReadEnt(L, 2);
        if (!sceneSetRef(w.reg, url, value, err))
            return luaL_error(L, "scene.set '%s': %s", url.c_str(), err.c_str());
        return 0;
    }
    const auto vals = readVals(2);
    if (vals.empty() || !sceneSet(w.reg, url, vals.data(), (int)vals.size(), err))
        return luaL_error(L, "scene.set '%s': %s", url.c_str(), err.c_str());
    return 0;
}

/// scene.get(target: entity|string, field?: string) -> number|vec3|vec4|string|entity|nil | read a reflected field or
/// script variable. (entity, "Component.field") reads one field; ("Name.Component.field") walks a URL. Returns a scalar
/// for 1-component fields, {x,y,z} for vec3/color, {x,y,z,w} for quats, a handle or nil for entity refs, and the stored
/// value for LuaScript targets. Errors on unknown names, fields, or inactive vars.
int lGet(lua_State* L) {
    auto* self = SceneScript::sSelf(L);
    Engine& w = self->w();
    float vals[4]{};
    int n = 0;
    std::string err;
    if (luaIsEntity(L, 1) || lua_type(L, 1) == LUA_TNUMBER) {
        const entt::entity e = luaReadEnt(L, 1);
        const std::string field = luaL_checkstring(L, 2);
        entt::entity ref = entt::null;
        if (sceneGetEntRef(w.reg, e, field, ref, err)) {
            luaPushEnt(L, ref);
            return 1;
        }
        if (!sceneGetEnt(w.reg, e, field, vals, 4, n, err)) {
            std::string s;
            if (field.starts_with("LuaScript.") &&
                SceneScript::varStrForEntity(w.reg, e, field.substr(std::string("LuaScript.").size()), s, err)) {
                lua_pushstring(L, s.c_str());
                return 1;
            }
            return luaL_error(L, "scene.get: %s", err.c_str());
        }
    } else {
        const std::string url = luaL_checkstring(L, 1);
        entt::entity ref = entt::null;
        if (sceneGetRef(w.reg, url, ref, err)) {
            luaPushEnt(L, ref);
            return 1;
        }
        if (!sceneGet(w.reg, url, vals, 4, n, err)) {
            std::string s;
            if (url.contains(".LuaScript.") && SceneScript::varStr(w.reg, url, s, err)) {
                lua_pushstring(L, s.c_str());
                return 1;
            }
            return luaL_error(L, "scene.get: %s", err.c_str());
        }
    }
    if (n == 1) {
        lua_pushnumber(L, vals[0]);
        return 1;
    }
    if (n == 4) {
        luaPushV4(L, {vals[0], vals[1], vals[2], vals[3]});
        return 1;
    }
    luaPushV3(L, {vals[0], vals[1], vals[2]});
    return 1;
}

/// scene.scenes() -> table | the loadable scenes in the active scenes dir as an array of {label = string, path =
/// string}; label comes from the json "name" field when present, else the file stem. Feed `path` to request_scene.
int lScenes(lua_State* L) {
    const std::string dir = scenesDir();
    LuaTable arr(L);
    if (std::filesystem::exists(dir))
        for (const auto& e : std::filesystem::directory_iterator(dir)) {
            const auto f = e.path().filename().string();
            if (f.size() < 5 || f.substr(f.size() - 5) != ".json")
                continue;
            std::string label = e.path().stem().string();
            try {
                std::ifstream in(e.path().string());
                nlohmann::json j;
                if (in && in >> j)
                    label = j.value("name", label);
            } catch (const std::exception&) { // NOLINT(bugprone-empty-catch): malformed scene json falls back to the
                                              // dir name
            }
            LuaTable t(L);
            t.setStr("label", label);
            t.setStr("path", scenesDir() + "/" + f);
            arr.appendTable(t.idx);
            lua_pop(L, 1);
        }
    return 1;
}

/// scene.request_scene(path: string) | queue a scene (a `path` from scene.scenes()) to load at the end of this frame -
/// the usual way for a UI button to switch scenes. Check scene.last_error() afterwards if it fails.
int lRequestScene(lua_State* L) {
    SceneScript::sSelf(L)->w().pendingScene = luaL_checkstring(L, 1);
    return 0;
}

/// scene.last_error() -> string | the error message from the last failed scene load, or "" when the last load succeeded
/// (or none was attempted).
int lLastError(lua_State* L) {
    lua_pushstring(L, SceneScript::sSelf(L)->w().loadError.c_str());
    return 1;
}

/// scene.time() -> number | seconds since engine start (monotonic); use it for _animate timing rather than accumulating
/// dt yourself.
int lTime(lua_State* L) {
    lua_pushnumber(L, SceneScript::sSelf(L)->time());
    return 1;
}

const char* kindName(FieldKind k) {
    switch (k) {
    case FieldKind::SliderF:
        return "slider_f";
    case FieldKind::SliderI:
        return "slider_i";
    case FieldKind::Checkbox:
        return "checkbox";
    case FieldKind::Color:
        return "color";
    case FieldKind::DragV3:
        return "drag_v3";
    case FieldKind::Vec2:
        return "vec2";
    case FieldKind::Ref:
        return "ref";
    case FieldKind::Str:
        return "str";
    case FieldKind::StrArr:
        return "str_arr";
    case FieldKind::Quat:
        return "quat";
    case FieldKind::FloatArr:
        return "float_arr";
    case FieldKind::UIntArr:
        return "uint_arr";
    case FieldKind::EntArr:
        return "ent_arr";
    }
    return "?";
}

/// scene.fields(type: string) -> table | the reflected field metadata of component type as an array of {name = string,
/// kind = string, lo = number, hi = number}; kind is one of slider_f, slider_i, checkbox, color, drag_v3, ref, str,
/// str_arr, quat, float_arr, uint_arr, ent_arr. Empty table for unknown types.
int lFields(lua_State* L) {
    const std::string type = luaL_checkstring(L, 1);
    const TypeDesc* desc = refl::findType(type.c_str());
    if (!desc) {
        lua_newtable(L);
        return 1;
    }
    LuaTable arr(L);
    for (const auto& f : desc->fields) {
        LuaTable t(L);
        t.setStr("name", f.name);
        t.setStr("kind", kindName(f.kind));
        t.setNum("lo", f.lo);
        t.setNum("hi", f.hi);
        arr.appendTable(t.idx);
        lua_pop(L, 1);
    }
    lua_pushvalue(L, arr.idx);
    return 1;
}

void pushFieldsTable(lua_State* L, const CompFields& fields) {
    lua_newtable(L);
    for (const auto& f : fields) {
        if (f.isStr) {
            lua_pushstring(L, f.str.c_str());
        } else if (f.isStrArr) {
            lua_createtable(L, f.n, 0);
            for (int i = 0; i < f.n; ++i) {
                lua_pushstring(L, f.strArr[i].c_str());
                lua_seti(L, -2, i + 1);
            }
        } else if (f.hasEnt) {
            luaPushEnt(L, f.ent);
        } else if (f.isEntArr) {
            lua_createtable(L, static_cast<int>(f.entArr.size()), 0);
            for (size_t i = 0; i < f.entArr.size(); ++i) {
                luaPushEnt(L, f.entArr[i]);
                lua_seti(L, -2, static_cast<int>(i + 1));
            }
        } else if (f.isEmptyArr) {
            lua_newtable(L);
        } else if (!f.isArr && f.n == 1) {
            lua_pushnumber(L, f.v[0]);
        } else {
            const float* src = f.isArr ? f.arr.data() : f.v;
            lua_createtable(L, f.n, 0);
            for (int i = 0; i < f.n; ++i) {
                lua_pushnumber(L, src[i]);
                lua_seti(L, -2, i + 1);
            }
        }
        lua_setfield(L, -2, f.name.c_str());
    }
}

static std::string gltfNsOption(lua_State* L, int idx) {
    if (!lua_istable(L, idx))
        return "";
    lua_getfield(L, idx, "ns");
    const std::string ns = lua_isstring(L, -1) ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    return ns;
}

/// graphics.gltf(path: string, opts?: table) -> table | parse a glTF file as a name->node map (node = component-name ->
/// field table) without creating world entities - pass the result to scene.spawn to materialize it. Nodes carry
/// Transform, Parent, Geometry, Renderable, Material, Skeleton, AnimationClip and AnimationPlayer components; refs
/// inside are strings that scene.spawn resolves. opts.ns prefixes every generated name ("ns/node",
/// "ns/anim.AnimationPlayer") so the same file can be loaded several times without name clashes. Compat form:
/// graphics.gltf(e, path, opts?) loads straight into entity e and returns e.
int lGltf(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    if (luaIsEntity(L, 1) || lua_type(L, 1) == LUA_TNUMBER) {
        const entt::entity e = luaReadEnt(L, 1);
        const std::string path = luaL_checkstring(L, 2);
        std::string err;
        if (loadGltf(w.reg, e, path, gltfNsOption(L, 3), err) == entt::null)
            return luaL_error(L, "graphics.gltf: %s", err.c_str());
        luaPushEnt(L, e);
        return 1;
    }
    const std::string path = luaL_checkstring(L, 1);
    GltfTableData data;
    std::string err;
    if (!gltfToData(path, gltfNsOption(L, 2), data, err))
        return luaL_error(L, "graphics.gltf: %s", err.c_str());
    LuaTable root(L, 0, (int)data.keys.size());
    for (const std::string& key : data.keys) {
        const auto& node = data.nodes[key];
        LuaTable nt(L, 0, (int)node.size());
        for (const auto& [cn, fields] : node) {
            pushFieldsTable(L, fields);
            lua_setfield(L, nt.idx, cn.c_str());
        }
        root.setTable(key.c_str(), nt.idx);
        lua_pop(L, 1);
    }
    return 1;
}

/// graphics.load_texture(path: string, name?: string) -> entity | create a Texture entity holding `path` (the file is
/// loaded and uploaded to the GPU lazily on first use); optionally register it under `name`. Use as Material.tex/texMR/
/// texNormal/texEmissive.
int lLoadTexture(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    const std::string path = luaL_checkstring(L, 1);
    const entt::entity e = w.reg.create();
    if (const char* name = luaL_optstring(L, 2, nullptr))
        setName(w.reg, e, name);
    w.reg.emplace<Texture>(e).path = path;
    luaPushEnt(L, e);
    return 1;
}

/// graphics.render_texture(w: int, h: int, name?: string) -> entity | create a standalone GPUTexture render target of
/// w x h pixels (no Texture parent); render into it, then attach it to a material or environment. Errors when the
/// graphics server is disabled.
int lRenderTexture(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    if (!w.hasDevice)
        return luaL_error(L, "graphics.render_texture: graphics server disabled");
    const auto wpx = (uint32_t)luaL_checkinteger(L, 1);
    const auto hpx = (uint32_t)luaL_checkinteger(L, 2);
    const entt::entity e = w.reg.create();
    if (const char* name = luaL_optstring(L, 3, nullptr))
        setName(w.reg, e, name);
    w.reg.emplace<GPUTexture>(e, GPUTexture{wpx, hpx});
    w.graphics.makeGpuTexture(e, wpx, hpx);
    luaPushEnt(L, e);
    return 1;
}

/// soft.set_floor(y: number) | set the Y height of the cloth/soft-body floor plane; errors when the graphics server is
/// disabled.
int lSoftFloor(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    if (!w.hasDevice)
        return luaL_error(L, "soft.set_floor: graphics server disabled");
    w.graphics.setFloor((float)luaL_checknumber(L, 1));
    return 0;
}

static std::vector<float> readNumArray(lua_State* L, int idx) {
    // reject sparse tables up front: a hole would truncate the array (caught later by the length check), but a
    // table missing index 1 with later elements would otherwise be read as empty = "clear all pins"
    lua_geti(L, idx, 1);
    const bool hasFirst = !lua_isnoneornil(L, -1);
    lua_pop(L, 1);
    if (!hasFirst) {
        lua_pushnil(L);
        if (lua_next(L, idx) != 0) {
            lua_pop(L, 2);
            luaL_error(L, "sparse array: fill every index from 1");
        }
    }
    std::vector<float> v;
    for (lua_Integer i = 1;; ++i) {
        lua_geti(L, idx, i);
        if (lua_isnoneornil(L, -1)) {
            lua_pop(L, 1);
            break;
        }
        v.push_back((float)luaL_checknumber(L, -1));
        lua_pop(L, 1);
    }
    return v;
}

/// soft.set_pins(e: entity, weights: table) | per-vertex pin weights for a soft body: one number in [0,1] per vertex
/// (0 = free, 1 = hard pin). Pinned vertices are pulled toward their pin targets with step-independent stiffness.
/// Targets track the body's own node transform every frame (rest pose x its live world transform), so moving the
/// cloth's Transform — or any ancestor — drags the pins with it; no per-frame calls needed. An explicit pin source
/// (soft.set_pin_source) overrides the anchor. An empty array clears all pins. Errors when e is not a soft body or
/// the array length differs from the vertex count.
///     local w = {}
///     for i = 1, 64 * 64 do w[i] = 0 end
///     for i = 1, 64 do w[i] = 1 end -- pin the top row of a 64x64 cloth
///     soft.set_pins(cloth, w)
int lSoftSetPins(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    if (!w.hasDevice)
        return luaL_error(L, "soft.set_pins: graphics server disabled");
    if (!lua_istable(L, 2))
        return luaL_error(L, "soft.set_pins: weights must be an array of numbers");
    const entt::entity e = luaReadEnt(L, 1);
    const std::vector<float> wt = readNumArray(L, 2);
    const int rc = w.graphics.setPinWeights(w.reg, e, wt);
    if (rc == 1)
        return luaL_error(L, "soft.set_pins: not a soft body");
    if (rc == 2)
        return luaL_error(L, "soft.set_pins: one weight per vertex required");
    return 0;
}

/// soft.set_pin_source(e: entity, src: entity|nil) | set the pin-target anchor of a soft body: another mesh entity
/// (skinned or static — its GPU vertices transformed by its node's live world transform become the targets), or nil
/// to anchor to the body's own node (rest pose x its live world transform). Tracked every frame, so a moving
/// anchor drags the pins with it. Takes effect immediately on the next step.
///     soft.set_pin_source(cloth, characterMesh)
int lSoftSetPinSource(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    if (!w.hasDevice)
        return luaL_error(L, "soft.set_pin_source: graphics server disabled");
    const entt::entity e = luaReadEnt(L, 1);
    entt::entity src = entt::null;
    if (!lua_isnoneornil(L, 2))
        src = luaReadEnt(L, 2);
    w.graphics.setPinSource(w.reg, e, src);
    return 0;
}

/// soft.set_pin_map(e: entity, map: table|nil) | remap pin targets when the cloth and anchor mesh have different
/// topology: one number per cloth vertex — vertex i takes its target from source vertex map[i]. nil (or an empty
/// array) restores the identity mapping. Takes effect immediately on the next step.
int lSoftSetPinMap(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    if (!w.hasDevice)
        return luaL_error(L, "soft.set_pin_map: graphics server disabled");
    const entt::entity e = luaReadEnt(L, 1);
    std::vector<uint32_t> map;
    if (lua_istable(L, 2)) {
        const std::vector<float> v = readNumArray(L, 2);
        map.resize(v.size());
        for (size_t i = 0; i < v.size(); ++i)
            map[i] = (uint32_t)v[i];
    }
    const int rc = w.graphics.setPinMap(w.reg, e, map);
    if (rc == 1)
        return luaL_error(L, "soft.set_pin_map: not a soft body");
    if (rc == 2)
        return luaL_error(L, "soft.set_pin_map: one entry per vertex required");
    return 0;
}

/// soft.update_pins(e: entity) | kept for compatibility; a no-op now that pin targets track their anchor's live
/// world transform every frame (moving anchors drag the pins automatically).
int lSoftUpdatePins(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    if (!w.hasDevice)
        return luaL_error(L, "soft.update_pins: graphics server disabled");
    w.graphics.updatePins(luaReadEnt(L, 1));
    return 0;
}

// Pushes a ray hit onto the Lua stack in the table shape physics.raycast / physics.raycast_screen return, or nil.
int pushHit(lua_State* L, Engine& w, const RayHit& hit, const V3& origin) {
    if (!hit.hit) {
        lua_pushnil(L);
        return 1;
    }
    const entt::entity bodyEnt = w.physics.entityFor(hit.body);
    LuaTable t(L);
    t.setBool("hit", true);
    luaPushV3(L, hit.pos);
    lua_setfield(L, t.idx, "pos");
    t.setNum("dist", glm::length(hit.pos - origin));
    if (bodyEnt != entt::null) {
        luaPushEnt(L, bodyEnt);
        lua_setfield(L, t.idx, "entity");
    }
    return 1;
}

// Reads an array of entities (a Lua query `excludes` argument) starting at stack index `idx`; absent when not a table.
std::vector<entt::entity> readExcludes(lua_State* L, int idx) {
    std::vector<entt::entity> out;
    if (!lua_istable(L, idx))
        return out;
    const int table = lua_absindex(L, idx);
    const size_t len = lua_rawlen(L, table);
    size_t keys = 0;
    lua_pushnil(L);
    while (lua_next(L, table) != 0) {
        ++keys;
        lua_pop(L, 1);
    }
    if (keys != len)
        luaL_error(L, "physics excludes: sparse arrays are not supported");
    for (size_t i = 1; i <= len; ++i) {
        lua_geti(L, table, static_cast<lua_Integer>(i));
        const entt::entity e = luaReadEnt(L, -1);
        lua_pop(L, 1);
        if (e == entt::null)
            luaL_error(L, "physics excludes: null entity at array index %d", static_cast<int>(i));
        out.push_back(e);
    }
    return out;
}

/// physics.raycast(origin: vec3, dir: vec3, maxDist: number, excludes?: table, layer?: int) -> table|nil | rigid-body
/// raycast against the Jolt world. Returns {hit = true, pos = {x,y,z}, dist = number, entity = entity} (entity
/// omitted when the hit body has no owning entity), or nil when nothing is hit within maxDist. `excludes` is an
/// array of entities whose colliders are skipped; `layer` restricts the cast to bodies on that collision layer
/// (default: all layers, including kLayerOff = 7). Sensor volumes (KinematicBody.sensor) are never hit: they are
/// overlap regions for trigger events, not geometry.
///     local h = physics.raycast({0, 5, 0}, {0, -1, 0}, 10)
///     if h then print("floor at", h.pos[2]) end
int lRaycast(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    const V3 origin = luaReadV3(L, 1);
    const V3 dir = luaReadV3(L, 2);
    const auto maxDist = (float)luaL_checknumber(L, 3);
    const std::vector<entt::entity> excludes = readExcludes(L, 4);
    int layer = -1;
    if (lua_isnumber(L, 5))
        layer = (int)luaL_checkinteger(L, 5);
    const RayHit hit = w.physics.raycast(origin, dir, maxDist, excludes, layer);
    return pushHit(L, w, hit, origin);
}

/// physics.shape_cast(shape: entity, from: vec3, dir: vec3, dist: number, excludes?: table, layer?: int) -> table|nil
/// | sweeps a convex shape through the world and returns every solid body it touched, nearest first:
/// {{fraction = f, pos = {x,y,z}, normal = {x,y,z}, depth = n, entity = e}, ...}. `shape` is a shape entity
/// (CapsuleShape, BoxShape, ...) swept unrotated - its local axes stay world-aligned - and `from` is its centre. This
/// is the query to drive locomotion with: it uses the shape's real radius, gives the surface normal to slide along,
/// and reports fraction 0 for something already touching. Floor contacts arrive at fraction 0 like any other hit, so
/// filter on `normal` when you only want walls. Sensors are never hit (see physics.raycast). nil if nothing is touched.
///     local hits = physics.shape_cast(capsule, {0, 1, 0}, {1, 0, 0}, 0.5)
///     if hits and hits[1].normal[2] < 0.7 then print("wall at", hits[1].fraction) end
int lShapeCast(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    const entt::entity shapeEnt = luaReadEnt(L, 1);
    const V3 from = luaReadV3(L, 2);
    const V3 dir = luaReadV3(L, 3);
    const auto dist = (float)luaL_checknumber(L, 4);
    const std::vector<entt::entity> excludes = readExcludes(L, 5);
    int layer = -1;
    if (lua_isnumber(L, 6))
        layer = (int)luaL_checkinteger(L, 6);
    const std::vector<ShapeCastHit> hits = w.physics.shapeCast(w.reg, shapeEnt, from, dir, dist, excludes, layer);
    if (hits.empty()) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, (int)hits.size(), 0);
    for (size_t i = 0; i < hits.size(); ++i) {
        LuaTable h(L);
        h.setNum("fraction", hits[i].fraction);
        luaPushV3(L, hits[i].pos);
        lua_setfield(L, h.idx, "pos");
        luaPushV3(L, hits[i].normal);
        lua_setfield(L, h.idx, "normal");
        h.setNum("depth", hits[i].depth);
        const entt::entity bodyEnt = w.physics.entityFor(hits[i].body);
        if (bodyEnt != entt::null) {
            luaPushEnt(L, bodyEnt);
            lua_setfield(L, h.idx, "entity");
        }
        lua_rawseti(L, -2, (int)i + 1);
    }
    return 1;
}

/// physics.penetration(shape: entity, pos: vec3, excludes?: table, layer?: int) -> table|nil | every solid body the
/// shape overlaps when placed at `pos` (unrotated), deepest first: {{depth = n, dir = {x,y,z}, entity = e}, ...}.
/// `dir` is the unit push-out that separates the shape from that body. The one query that still answers when a shape
/// is inside geometry, where every cast reports fraction 0 - use it to un-stick, or to ask whether a pose is free.
/// Resting contact on the floor typically reports a depth of ~1e-4, so threshold on `depth` before reacting. nil when
/// the shape overlaps nothing.
///     local p = physics.penetration(capsule, {0, 1, 0})
///     if p and p[1].depth > 0.05 then print("stuck in", p[1].entity) end
int lPenetration(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    const entt::entity shapeEnt = luaReadEnt(L, 1);
    const V3 pos = luaReadV3(L, 2);
    const std::vector<entt::entity> excludes = readExcludes(L, 3);
    int layer = -1;
    if (lua_isnumber(L, 4))
        layer = (int)luaL_checkinteger(L, 4);
    const std::vector<PenetrationHit> hits = w.physics.penetrate(w.reg, shapeEnt, pos, excludes, layer);
    if (hits.empty()) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, (int)hits.size(), 0);
    for (size_t i = 0; i < hits.size(); ++i) {
        LuaTable h(L);
        h.setNum("depth", hits[i].depth);
        luaPushV3(L, hits[i].dir);
        lua_setfield(L, h.idx, "dir");
        const entt::entity bodyEnt = w.physics.entityFor(hits[i].body);
        if (bodyEnt != entt::null) {
            luaPushEnt(L, bodyEnt);
            lua_setfield(L, h.idx, "entity");
        }
        lua_rawseti(L, -2, (int)i + 1);
    }
    return 1;
}

/// physics.raycast_screen(mx: number, my: number, maxDist: number, excludes?: table, cam?: entity, layer?: int) ->
/// table|nil | raycast from the camera through a window cursor position (same coordinates as MouseInput.x/y). `cam`
/// defaults to the active camera; `layer` restricts the cast to bodies on that collision layer (default: all layers).
/// Returns the same hit table as physics.raycast; nil without a window/camera or on no hit.
int lRaycastScreen(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    if (!w.app || !w.hasWindow) {
        lua_pushnil(L);
        return 1;
    }
    const float mx = (float)luaL_checknumber(L, 1);
    const float my = (float)luaL_checknumber(L, 2);
    const auto maxDist = (float)luaL_checknumber(L, 3);
    const std::vector<entt::entity> excludes = readExcludes(L, 4);
    const entt::entity cam = lua_isnoneornil(L, 5) ? findActiveCamera(w.reg) : luaReadEnt(L, 5);
    if (cam == entt::null) {
        lua_pushnil(L);
        return 1;
    }
    const auto windowExtent = w.app->windowExtent();
    const auto ext = w.app->extent();
    // The cursor is in window (logical) coordinates while extent() is the framebuffer (physical pixels): on Retina
    // they differ by the content scale. Normalize against the window size instead - same aspect as the framebuffer,
    // same coordinate space as the cursor.
    const float x = 2.0f * mx / std::max(windowExtent.width, 1u) - 1.0f;
    const float y = 1.0f - 2.0f * my / std::max(windowExtent.height, 1u);
    const CameraView cv = cameraView(w.reg, cam, (float)ext.width / (float)std::max((int)ext.height, 1));
    const V3 cd = {(x * 0.5f + 0.5f) * (cv.tanR - cv.tanL) + cv.tanL, (y * 0.5f + 0.5f) * (cv.tanU - cv.tanD) + cv.tanD,
                   -1.0f};
    const Mat4 c2w = glm::transpose(cv.view);
    const V3 d = glm::normalize(c2w[0] * cd.x + c2w[1] * cd.y + c2w[2] * cd.z);
    int layer = -1;
    if (lua_isnumber(L, 6))
        layer = (int)luaL_checkinteger(L, 6);
    const RayHit hit = w.physics.raycast(cv.pos, d, maxDist, excludes, layer);
    return pushHit(L, w, hit, cv.pos);
}

/// physics.screen_ray(mx, my, cam?) -> {origin, dir}|nil | the world-space ray through cursor pixel (mx,my) from the
/// camera (the active one when omitted). No cast is performed - use raycast_screen for that.
static int lScreenRay(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    if (!w.app || !w.hasWindow) {
        lua_pushnil(L);
        return 1;
    }
    const float mx = (float)luaL_checknumber(L, 1);
    const float my = (float)luaL_checknumber(L, 2);
    const entt::entity cam = lua_isnoneornil(L, 3) ? findActiveCamera(w.reg) : luaReadEnt(L, 3);
    if (cam == entt::null) {
        lua_pushnil(L);
        return 1;
    }
    const auto windowExtent = w.app->windowExtent();
    const auto ext = w.app->extent();
    const float x = 2.0f * mx / std::max(windowExtent.width, 1u) - 1.0f;
    const float y = 1.0f - 2.0f * my / std::max(windowExtent.height, 1u);
    const CameraView cv = cameraView(w.reg, cam, (float)ext.width / (float)std::max((int)ext.height, 1));
    const V3 cd = {(x * 0.5f + 0.5f) * (cv.tanR - cv.tanL) + cv.tanL, (y * 0.5f + 0.5f) * (cv.tanU - cv.tanD) + cv.tanD,
                   -1.0f};
    const Mat4 c2w = glm::transpose(cv.view);
    const V3 d = glm::normalize(c2w[0] * cd.x + c2w[1] * cd.y + c2w[2] * cd.z);
    LuaTable t(L);
    luaPushV3(L, cv.pos);
    lua_setfield(L, t.idx, "origin");
    luaPushV3(L, d);
    lua_setfield(L, t.idx, "dir");
    return 1;
}

template <typename F> void withDecompField(lua_State* L, int table, const char* name, F&& fn) {
    lua_getfield(L, table, name);
    if (!lua_isnil(L, -1))
        fn(L, -1);
    lua_pop(L, 1);
}

void readDecompInt(lua_State* L, int table, const char* name, int& out) {
    withDecompField(L, table, name, [&](lua_State* L, int index) { out = (int)luaL_checknumber(L, index); });
}

void readDecompFloat(lua_State* L, int table, const char* name, float& out) {
    withDecompField(L, table, name, [&](lua_State* L, int index) { out = (float)luaL_checknumber(L, index); });
}

void readDecompUint(lua_State* L, int table, const char* name, uint32_t& out, uint32_t lo, uint32_t hi) {
    withDecompField(L, table, name, [&](lua_State* L, int index) {
        const lua_Integer value = luaL_checkinteger(L, index);
        if (value < (lua_Integer)lo || value > (lua_Integer)hi)
            luaL_error(L, "physics.convex_decompose: %s must be in [%d, %d]", name, (int)lo, (int)hi);
        out = (uint32_t)value;
    });
}

void readDecompBool(lua_State* L, int table, const char* name, bool& out) {
    withDecompField(L, table, name, [&](lua_State* L, int index) {
        if (!lua_isboolean(L, index))
            luaL_error(L, "physics.convex_decompose: %s must be a boolean", name);
        out = lua_toboolean(L, index) != 0;
    });
}

void readDecompFillMode(lua_State* L, int table, DecompFillMode& out) {
    withDecompField(L, table, "fillMode", [&](lua_State* L, int index) {
        const char* mode = luaL_checkstring(L, index);
        if (std::strcmp(mode, "flood") == 0)
            out = DecompFillMode::Flood;
        else if (std::strcmp(mode, "raycast") == 0)
            out = DecompFillMode::Raycast;
        else if (std::strcmp(mode, "surface") == 0)
            out = DecompFillMode::Surface;
        else
            luaL_error(L, "physics.convex_decompose: fillMode must be 'flood', 'raycast', or 'surface'");
    });
}

void readDecompOptions(lua_State* L, int index, DecompParams& p) {
    if (!lua_istable(L, index))
        return;
    const int table = lua_absindex(L, index);
    readDecompInt(L, table, "maxHulls", p.maxHulls);
    readDecompInt(L, table, "maxVertsPerHull", p.maxVertsPerHull);
    readDecompFloat(L, table, "threshold", p.threshold);
    readDecompUint(L, table, "resolution", p.resolution, 10000, 10000000);
    readDecompFillMode(L, table, p.fillMode);
    readDecompBool(L, table, "shrinkWrap", p.shrinkWrap);
    readDecompUint(L, table, "maxRecursionDepth", p.maxRecursionDepth, 2, 64);
    readDecompUint(L, table, "minEdgeLength", p.minEdgeLength, 1, 32);
}

/// physics.convex_decompose(mesh: entity|table, maxHulls?: number, maxVertsPerHull?: number, threshold?: number, opts?:
/// table) -> table | decompose a mesh into convex hulls with VHACD. `mesh` is an entity with Geometry or a raw Geometry
/// field table {pos, nrm?, uv?, idx}. Returns an array of hulls, each a flat {x,y,z,...} point list ready for
/// ConvexHullShape.points. Options may instead be a table in argument 2. `opts` supports resolution (10000..10000000),
/// fillMode ("flood", "raycast", "surface"), shrinkWrap, maxRecursionDepth (2..64), and minEdgeLength (1..32).
/// `threshold` is a normalized volume-error fraction (0.05 = 5%). Falls back to one hull of all vertices on degenerate
/// input.
int lConvexDecompose(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    Mesh mesh;
    if (luaIsEntity(L, 1) || lua_type(L, 1) == LUA_TNUMBER) {
        const entt::entity e = luaReadEnt(L, 1);
        if (!w.reg.try_get<Geometry>(e))
            return luaL_error(L, "physics.convex_decompose: no such mesh");
        mesh = w.reg.get<Geometry>(e).mesh;
    } else {
        CompFields fields;
        std::string err;
        if (!readCompFields(L, 1, fields, err, nullptr, refl::findType("Geometry")))
            return luaL_error(L, "physics.convex_decompose: %s", err.c_str());
        for (const auto& f : fields) {
            if (!f.isArr || f.arr.empty())
                continue;
            if (f.name == "pos")
                mesh.pos = f.arr;
            else if (f.name == "nrm")
                mesh.nrm = f.arr;
            else if (f.name == "uv")
                mesh.uv = f.arr;
            else if (f.name == "idx")
                for (float v : f.arr)
                    mesh.indices.push_back((uint32_t)v);
        }
    }
    DecompParams p;
    const bool optionsAt2 = lua_istable(L, 2);
    const bool optionsAt5 = lua_istable(L, 5);
    if (optionsAt2 && optionsAt5)
        return luaL_error(L, "physics.convex_decompose: specify the options table only once");
    if (optionsAt2) {
        if (!lua_isnoneornil(L, 3) || !lua_isnoneornil(L, 4))
            return luaL_error(L, "physics.convex_decompose: numeric arguments cannot follow an options table");
        readDecompOptions(L, 2, p);
    } else {
        if (!lua_isnoneornil(L, 2))
            p.maxHulls = (int)luaL_checknumber(L, 2);
        if (!lua_isnoneornil(L, 3))
            p.maxVertsPerHull = (int)luaL_checknumber(L, 3);
        if (!lua_isnoneornil(L, 4))
            p.threshold = (float)luaL_checknumber(L, 4);
        if (optionsAt5)
            readDecompOptions(L, 5, p);
    }
    const auto hulls = convexDecompose(mesh, p);
    LuaTable arr(L, (int)hulls.size(), 0);
    for (const auto& h : hulls) {
        LuaTable ht(L, (int)h.size(), 0);
        for (float v : h)
            ht.appendNum(v);
        arr.appendTable(ht.idx);
        lua_pop(L, 1);
    }
    return 1;
}

/// physics.collision_exception(a: entity, b: entity, on?: bool) | toggle the collision exclusion between two rigid
/// bodies: on = true (default) makes them ignore each other, false restores normal collision; effective from the next
/// physics step. Typical use: exclude a character's own colliders or jointed parts from each other.
int lCollisionException(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    const entt::entity a = luaReadEnt(L, 1);
    const entt::entity b = luaReadEnt(L, 2);
    bool on = true;
    if (!lua_isnoneornil(L, 3))
        on = lua_toboolean(L, 3);
    w.physics.scene().setExcludes(a, b, on);
    return 0;
}

/// scene.animate(target, field, keys, opts?) -> entity | keyframe animation built from a generated clip + player.
/// target = entity handle/id, name string, or an array of them (one track per target, shared clock); field =
/// "Component.field"; keys = array of {t = seconds, v = number|{n1..n4}} sorted by t (all keys must carry the same
/// value count 1/3/4); opts = {loop = 0 once, 1 loop (default), 2 pingpong; speed = number (default 1); playing = bool
/// (default true)}. Returns the AnimationPlayer entity - control it with player:get_component("AnimationPlayer") or
/// destroy it to stop.
///     local p = scene.animate("cube", "Transform.pos", {
///         { t = 0, v = {0, 0, 0} }, { t = 1, v = {2, 0, 0} }, { t = 2, v = {0, 0, 0} },
///     }, { loop = 1 })
static int lAnimate(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    auto targetName = [&](int idx) -> std::string {
        if (luaIsEntity(L, idx) || lua_type(L, idx) == LUA_TNUMBER) {
            const entt::entity e = luaReadEnt(L, idx);
            return e == entt::null ? "" : "@" + std::to_string(entt::to_integral(e));
        }
        const char* s = lua_tostring(L, idx);
        return s ? s : "";
    };
    std::vector<std::string> names;
    if (lua_istable(L, 1) && !luaIsEntity(L, 1)) {
        const size_t len = lua_rawlen(L, 1);
        size_t keys = 0;
        lua_pushnil(L);
        while (lua_next(L, 1) != 0) {
            ++keys;
            lua_pop(L, 1);
        }
        if (keys != len)
            return luaL_error(L, "scene.animate: sparse target arrays are not supported");
        for (size_t i = 1; i <= len; ++i) {
            lua_geti(L, 1, static_cast<lua_Integer>(i));
            names.push_back(targetName(-1));
            lua_pop(L, 1);
        }
    } else {
        names.push_back(targetName(1));
    }
    if (names.empty())
        return luaL_error(L, "scene.animate: need at least one target");
    for (const auto& n : names)
        if (n.empty())
            return luaL_error(L, "scene.animate: targets must be entities or world names");
    const std::string field = luaL_checkstring(L, 2);
    if (!field.contains('.'))
        return luaL_error(L, "scene.animate: field must be 'Component.field'");
    luaL_checktype(L, 3, LUA_TTABLE);
    std::vector<std::pair<float, std::vector<float>>> keys;
    int wdt = -1;
    for (int i = 1;; ++i) {
        lua_geti(L, 3, i);
        if (lua_isnoneornil(L, -1)) {
            lua_pop(L, 1);
            break;
        }
        luaL_checktype(L, -1, LUA_TTABLE);
        lua_getfield(L, -1, "t");
        const float t = (float)luaL_checknumber(L, -1);
        lua_pop(L, 1);
        lua_getfield(L, -1, "v");
        std::vector<float> v;
        if (lua_isnumber(L, -1)) {
            v.push_back((float)lua_tonumber(L, -1));
        } else if (lua_istable(L, -1)) {
            for (int j = 1;; ++j) {
                lua_geti(L, -1, j);
                if (lua_isnoneornil(L, -1)) {
                    lua_pop(L, 1);
                    break;
                }
                v.push_back((float)luaL_checknumber(L, -1));
                lua_pop(L, 1);
            }
        } else {
            return luaL_error(L, "scene.animate: key value must be a number or array");
        }
        lua_pop(L, 2); // v + key table
        if (v.empty() || v.size() > 4)
            return luaL_error(L, "scene.animate: key value count must be 1..4");
        if (wdt < 0)
            wdt = (int)v.size();
        else if ((int)v.size() != wdt)
            return luaL_error(L, "scene.animate: all keys must have the same value count");
        keys.emplace_back(t, std::move(v));
    }
    if (keys.empty())
        return luaL_error(L, "scene.animate: need at least one keyframe");
    std::sort(keys.begin(), keys.end());
    int loop = 1;
    float speed = 1.0f;
    bool playing = true;
    if (lua_istable(L, 4)) {
        lua_getfield(L, 4, "loop");
        if (lua_isnumber(L, -1))
            loop = (int)lua_tonumber(L, -1);
        lua_pop(L, 1);
        lua_getfield(L, 4, "speed");
        if (lua_isnumber(L, -1))
            speed = (float)lua_tonumber(L, -1);
        lua_pop(L, 1);
        lua_getfield(L, 4, "playing");
        if (lua_isboolean(L, -1))
            playing = lua_toboolean(L, -1);
        lua_pop(L, 1);
    }
    const int nKeys = (int)keys.size();
    std::vector<std::string> urls;
    urls.reserve(names.size());
    for (const auto& n : names)
        urls.push_back(n + "." + field);
    std::vector<float> times, values, trackStart{0.0f}, interps(names.size(), 0.0f);
    times.reserve(names.size() * keys.size());
    values.reserve(names.size() * keys.size() * (size_t)wdt);
    for (size_t track = 0; track < names.size(); ++track) {
        for (const auto& [t, v] : keys) {
            times.push_back(t);
            values.insert(values.end(), v.begin(), v.end());
        }
        trackStart.push_back((float)((track + 1) * (size_t)nKeys));
    }
    entt::entity clipE = w.reg.create();
    CompFields cf;
    {
        CompField f;
        f.name = "targets";
        f.isStrArr = true;
        f.strArr = std::move(urls);
        cf.push_back(std::move(f));
    }
    const char* arrNames[4] = {"interps", "trackStart", "times", "values"};
    const std::vector<float>* arrs[4] = {&interps, &trackStart, &times, &values};
    for (int i = 0; i < 4; ++i) {
        CompField f;
        f.name = arrNames[i];
        f.isArr = true;
        f.arr = *arrs[i];
        cf.push_back(std::move(f));
    }
    std::string err;
    if (!compEmplace(w.reg, clipE, "AnimationClip", cf, err))
        return luaL_error(L, "scene.animate: %s", err.c_str());
    entt::entity playerE = w.reg.create();
    CompFields pf;
    {
        CompField f;
        f.name = "clip";
        f.hasEnt = true;
        f.ent = clipE;
        pf.push_back(std::move(f));
    }
    {
        CompField f;
        f.name = "loop";
        f.v[0] = (float)loop;
        f.n = 1;
        pf.push_back(std::move(f));
    }
    {
        CompField f;
        f.name = "speed";
        f.v[0] = speed;
        f.n = 1;
        pf.push_back(std::move(f));
    }
    {
        CompField f;
        f.name = "playing";
        f.v[0] = playing ? 1.0f : 0.0f;
        f.n = 1;
        pf.push_back(std::move(f));
    }
    if (!compEmplace(w.reg, playerE, "AnimationPlayer", pf, err))
        return luaL_error(L, "scene.animate: %s", err.c_str());
    luaPushEnt(L, playerE);
    return 1;
}

/// animation.retarget(srcClip: entity, dstNs: string, hipPosScale?: number, keepWorld?: bool) -> newClipEntity
/// | bake an external clip into a target rig's namespace: translation tracks are re-anchored from the source
/// bone's rest space onto the target bone's rest (delta x world-scale ratio, Y additionally x the common-joint
/// height ratio), so playback's absolute writes land correctly; rotation and scale pass through unchanged.
/// hipPosScale (default 1) is an artist knob scaling the Hips track's delta for rigs whose collapse depth still
/// reads wrong after the proportion correction. keepWorld (default false) skips the re-anchoring and copies
/// translations verbatim: for a clip authored on the very rig that plays it, the keyframes are already in that
/// rig's bone space and the source file's rest is just another export convention, so re-anchoring onto it moves
/// the character. Tracks whose source or target bone is missing are dropped (warned). Rests are read at call
/// time - run before any animation has written the bones.
static int lRetarget(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    const entt::entity src = luaReadEnt(L, 1);
    const std::string dstNs = luaL_checkstring(L, 2);
    const float hipScale = lua_isnumber(L, 3) ? (float)lua_tonumber(L, 3) : 1.0f;
    const bool keepWorld = lua_gettop(L) >= 4 && lua_toboolean(L, 4);
    const AnimationClip* c = w.reg.try_get<AnimationClip>(src);
    if (!c)
        return luaL_error(L, "animation.retarget: no AnimationClip on entity");
    if (c->trackStart.size() < c->targets.size() + 1)
        return luaL_error(L, "animation.retarget: clip has malformed trackStart");

    std::unordered_map<std::string, entt::entity> names;
    for (auto [e, n] : w.reg.view<Name>().each())
        names[n.id] = e;

    // world rest position per entity: local T*R*S composed up the Parent chain (memoized)
    std::unordered_map<entt::entity, Mat4> matCache;
    std::function<Mat4(entt::entity)> matOf = [&](entt::entity e) -> Mat4 {
        auto it = matCache.find(e);
        if (it != matCache.end())
            return it->second;
        Mat4 m(1.0f);
        if (const auto* t = w.reg.try_get<Transform>(e)) {
            const auto* p = w.reg.try_get<Parent>(e);
            m = (p && p->e != entt::null ? matOf(p->e) : Mat4(1.0f)) * t->toMat4();
        }
        matCache[e] = m;
        return m;
    };

    // Y-axis proportion correction: common joints (present in both rigs) give each rig's rest world-Y
    // extent; the authored vertical fall is scaled by dstHeight/srcHeight so a collapse lands at
    // proportionally correct height on differently-proportioned rigs. X/Z keep the plain scale ratio.
    float rY = 1.0f;
    if (!keepWorld) { // passthrough keeps authored translations, so no proportion correction either
        float srcMin = 1e9f, srcMax = -1e9f, dstMin = 1e9f, dstMax = -1e9f;
        for (const std::string& url : c->targets) {
            const size_t lastDot = url.rfind('.');
            const size_t splitDot = lastDot == std::string::npos ? std::string::npos : url.rfind('.', lastDot - 1);
            if (splitDot == std::string::npos)
                continue;
            const std::string name = url.substr(0, splitDot);
            const size_t slash = name.find('/');
            const std::string bone = slash == std::string::npos ? name : name.substr(slash + 1);
            auto sit = names.find(name);
            auto dit = names.find(dstNs + "/" + bone);
            if (sit == names.end() || dit == names.end())
                continue; // leaf bones missing on one side: not a common joint
            const float sy = matOf(sit->second)[3][1];
            const float dy = matOf(dit->second)[3][1];
            srcMin = std::min(srcMin, sy);
            srcMax = std::max(srcMax, sy);
            dstMin = std::min(dstMin, dy);
            dstMax = std::max(dstMax, dy);
        }
        const float srcH = srcMax - srcMin, dstH = dstMax - dstMin;
        if (srcH > 1e-6f && dstH > 1e-6f) {
            rY = dstH / srcH;
            rY = std::clamp(rY, 0.25f, 4.0f); // guard against degenerate rigs
        }
    }

    auto worldScale = [&](entt::entity e) {
        float s = 1.0f;
        while (e != entt::null) {
            if (const auto* t = w.reg.try_get<Transform>(e))
                s *= t->scale.x;
            const auto* p = w.reg.try_get<Parent>(e);
            e = p ? p->e : entt::null;
        }
        return s;
    };

    AnimationClip out;
    out.duration = c->duration;
    int dropped = 0;
    size_t srcTan = 0; // running offset into the source tangent array (dropped tracks still consume theirs)
    size_t vOff = 0;   // running float offset into the source values array (widths differ per track)
    const size_t nT = c->targets.size();
    for (size_t i = 0; i < nT; ++i) {
        const std::string& url = c->targets[i];
        const size_t lastDot = url.rfind('.');
        const size_t splitDot = lastDot == std::string::npos ? std::string::npos : url.rfind('.', lastDot - 1);
        const std::string compField = splitDot == std::string::npos ? "" : url.substr(splitDot + 1);
        std::string field;
        if (compField == "Transform.pos")
            field = "pos";
        else if (compField == "Transform.quat")
            field = "quat";
        else if (compField == "Transform.scale")
            field = "scale";

        const size_t start = c->trackStart[i];
        const size_t stop = c->trackStart[i + 1];
        const int wdt = i < c->widths.size() ? (int)c->widths[i] : (field == "quat" ? 4 : 3);
        const size_t nKeys = stop - start;
        const size_t tanSeg = (nKeys > 1 ? 2 * (nKeys - 1) : 0) * (size_t)wdt;

        bool keep = !field.empty();
        std::string bone;
        entt::entity srcE = entt::null, dstE = entt::null;
        if (keep) {
            const std::string name = url.substr(0, splitDot);
            const size_t slash = name.find('/');
            bone = slash == std::string::npos ? name : name.substr(slash + 1);
            auto sit = names.find(name);
            auto dit = names.find(dstNs + "/" + bone);
            keep = sit != names.end() && dit != names.end();
            if (keep) {
                srcE = sit->second;
                dstE = dit->second;
                if (!w.reg.try_get<Transform>(srcE) || !w.reg.try_get<Transform>(dstE))
                    keep = false;
            }
        }
        if (!keep) {
            ++dropped;
            srcTan += tanSeg; // the source layout still contains this track's tangent segment
            vOff += nKeys * (size_t)wdt;
            continue;
        }

        float k = 1.0f;
        V3 srcRest{}, dstRest{};
        if (field == "pos" && !keepWorld) {
            const float ss = worldScale(srcE), ds = worldScale(dstE);
            if (ds > 1e-6f)
                k = ss / ds; // equalize world-space motion across rigs with different root scales
            srcRest = w.reg.get<Transform>(srcE).pos;
            dstRest = w.reg.get<Transform>(dstE).pos;
        }

        out.trackStart.push_back((float)out.times.size());
        out.targets.push_back(dstNs + "/" + bone + ".Transform." + field);
        out.interps.push_back(i < c->interps.size() ? c->interps[i] : 0.0f);
        out.widths.push_back((uint8_t)wdt);
        out.times.insert(out.times.end(), c->times.begin() + (long)start, c->times.begin() + (long)stop);
        if (field == "pos" && !keepWorld) {
            const bool isHip = bone.size() >= 4 && bone.compare(bone.size() - 4, 4, "Hips") == 0;
            for (size_t kk = start; kk < stop; ++kk)
                for (int comp = 0; comp < 3; ++comp) {
                    float kf = comp == 1 ? k * rY : k; // Y carries the proportion correction
                    if (isHip)
                        kf *= hipScale;
                    out.values.push_back(dstRest[comp] +
                                         (c->values[vOff + (kk - start) * wdt + comp] - srcRest[comp]) * kf);
                }
        } else {
            out.values.insert(out.values.end(), c->values.begin() + (long)vOff,
                              c->values.begin() + (long)(vOff + nKeys * wdt));
        }
        if (!c->tangents.empty()) {
            const size_t avail = srcTan + tanSeg <= c->tangents.size() ? tanSeg : 0;
            for (size_t t = 0; t < avail; ++t) {
                const float v = c->tangents[srcTan + t];
                if (field != "pos" || keepWorld) {
                    out.tangents.push_back(v);
                } else {
                    // derivatives scale with the offset factor; Y also carries the proportion correction
                    const float kf = (t % wdt) == 1 ? k * rY : k;
                    out.tangents.push_back(v * kf);
                }
            }
        }
        srcTan += tanSeg;
        vOff += nKeys * (size_t)wdt;
    }
    out.trackStart.push_back((float)out.times.size());

    const entt::entity dst = w.reg.create();
    w.reg.emplace<Name>(dst, dstNs + "/_retargeted");
    w.reg.emplace<AnimationClip>(dst, std::move(out));
    if (dropped)
        std::fprintf(stderr, "3dsim: animation.retarget: dropped %d track(s), bone missing in src or dst\n", dropped);
    luaPushEnt(L, dst);
    return 1;
}

} // namespace

void luaRegisterAnimationTable(lua_State* L, SceneScript* host) {
    reg(L, host, "retarget", lRetarget);
}

void luaRegisterScene(lua_State* L, SceneScript* host) {
    reg(L, host, "set", lSet);
    reg(L, host, "get", lGet);
    reg(L, host, "time", lTime);
    reg(L, host, "fields", lFields);
    reg(L, host, "scenes", lScenes);
    reg(L, host, "request_scene", lRequestScene);
    reg(L, host, "last_error", lLastError);
    reg(L, host, "animate", lAnimate);
}

void luaRegisterGraphicsTable(lua_State* L, SceneScript* host) {
    reg(L, host, "gltf", lGltf);
    reg(L, host, "load_texture", lLoadTexture);
    reg(L, host, "render_texture", lRenderTexture);
}

void luaRegisterSoftTable(lua_State* L, SceneScript* host) {
    reg(L, host, "set_floor", lSoftFloor);
    reg(L, host, "set_pins", lSoftSetPins);
    reg(L, host, "set_pin_source", lSoftSetPinSource);
    reg(L, host, "set_pin_map", lSoftSetPinMap);
    reg(L, host, "update_pins", lSoftUpdatePins);
}

void luaRegisterPhysicsTable(lua_State* L, SceneScript* host) {
    reg(L, host, "raycast", lRaycast);
    reg(L, host, "shape_cast", lShapeCast);
    reg(L, host, "penetration", lPenetration);
    reg(L, host, "raycast_screen", lRaycastScreen);
    reg(L, host, "screen_ray", lScreenRay);
    reg(L, host, "convex_decompose", lConvexDecompose);
    reg(L, host, "collision_exception", lCollisionException);
}
