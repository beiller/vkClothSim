#include "app/engine.hpp"
#include "core/reflect.hpp"
#include "script/lua_util.hpp"
#include "script/scene_script.hpp"
#include "vk/vkapp.hpp"
#include <GLFW/glfw3.h>
#include <cstring>
#include <map>
#include <ranges>
#include <set>
#include <unordered_map>
#include <vector>

static void reg(lua_State* L, SceneScript* host, const char* name, lua_CFunction fn) {
    lua_pushlightuserdata(L, host);
    lua_pushcclosure(L, fn, 1);
    lua_setfield(L, -2, name);
}

static entt::entity entityOrName(const Engine& w, lua_State* L, int idx) {
    if (lua_isnumber(L, idx))
        return luaReadEnt(L, idx);
    return findNamedEntity(w.reg, luaL_checkstring(L, idx));
}

static std::vector<entt::entity> findComponentEntities(const Engine& w, entt::entity root, const std::string& comp) {
    const auto& reg = w.reg;
    std::vector<entt::entity> out;
    std::map<unsigned, std::vector<entt::entity>> children;
    std::set<unsigned> isChild, queued;
    for (auto [c, p] : reg.view<Parent>().each()) {
        children[entt::to_integral(p.e)].push_back(c);
        isChild.insert(entt::to_integral(c));
    }
    std::vector<entt::entity> stack;
    const auto enqueue = [&](entt::entity e) {
        if (e != entt::null && queued.insert(entt::to_integral(e)).second)
            stack.push_back(e);
    };
    if (root != entt::null) {
        enqueue(root);
    } else {
        for (auto [e, p] : reg.view<Parent>().each())
            if (!isChild.contains(entt::to_integral(p.e)))
                enqueue(p.e);
        for (auto [e, n] : reg.view<Name>().each())
            if (!isChild.contains(entt::to_integral(e)))
                enqueue(e);
    }
    while (!stack.empty()) {
        const entt::entity cur = stack.back();
        stack.pop_back();
        if (hasComponentByName(reg, cur, comp))
            out.push_back(cur);
        if (const auto it = children.find(entt::to_integral(cur)); it != children.end())
            for (const entt::entity c : it->second)
                enqueue(c);
    }
    return out;
}

static entt::entity skelEntity(const Engine& w, entt::entity e) {
    const auto v = findComponentEntities(w, e, "Skeleton");
    return v.empty() ? entt::null : v.front();
}

bool readCompFields(lua_State* L, int idx, CompFields& out, std::string& err, const char* skipField) {
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        const char* name = luaL_checkstring(L, -2);
        if (skipField && std::strcmp(name, skipField) == 0) {
            lua_pop(L, 1);
            continue;
        }
        CompField f;
        f.name = name;
        if (lua_isboolean(L, -1)) {
            f.v[0] = lua_toboolean(L, -1) ? 1.0f : 0.0f;
            f.n = 1;
        } else if (lua_type(L, -1) == LUA_TSTRING) {
            // the type is what separates number from string here: lua_isnumber() answers true for numeric
            // strings (a label of "0" is text, not a count) and lua_isstring() answers true for numbers, so
            // either helper alone misclassifies half the cases
            f.isStr = true;
            f.str = lua_tostring(L, -1);
        } else if (lua_type(L, -1) == LUA_TNUMBER) {
            f.v[0] = (float)lua_tonumber(L, -1);
            f.n = 1;
            if (lua_isinteger(L, -1)) {
                f.hasEnt = true;
                f.ent = luaReadEnt(L, -1);
            }
        } else if (lua_istable(L, -1)) {
            const int t = lua_absindex(L, -1);
            bool anyNum = false;
            for (int i = 1;; ++i) {
                lua_geti(L, t, i);
                if (lua_isnoneornil(L, -1)) {
                    lua_pop(L, 1);
                    break;
                }
                if (lua_type(L, -1) == LUA_TNUMBER) {
                    f.arr.emplace_back((float)lua_tonumber(L, -1));
                    anyNum = true;
                } else if (lua_type(L, -1) == LUA_TSTRING) {
                    f.strArr.emplace_back(lua_tostring(L, -1));
                } else {
                    lua_pop(L, 1);
                    err = "field '" + std::string(name) + "' must be an array of numbers or strings";
                    lua_pop(L, 1);
                    return false;
                }
                lua_pop(L, 1);
                f.n = i;
            }
            if (f.n == 0) {
                err = "field '" + std::string(name) + "' must be a non-empty array of numbers or strings";
                lua_pop(L, 1);
                return false;
            }
            if (anyNum && !f.strArr.empty()) {
                err = "field '" + std::string(name) + "' mixes numbers and strings";
                lua_pop(L, 1);
                return false;
            }
            f.isArr = anyNum;
            f.isStrArr = !anyNum;
        } else {
            lua_pop(L, 1);
            err = "field '" + std::string(name) + "' must be a number, boolean, string, or array";
            return false;
        }
        out.push_back(f);
        lua_pop(L, 1);
    }
    return true;
}

static bool applyGeomShapes(Engine& w, entt::entity e, lua_State* L, std::string& err) {
    lua_getfield(L, 3, "shapes");
    const bool present = lua_istable(L, -1);
    if (!present) {
        lua_pop(L, 1);
        return true;
    }
    std::vector<SubMesh> shapes;
    if (!luaReadShapesTable(L, 3, w.reg.get<Geometry>(e).mesh.vertexCount(), shapes, err)) {
        lua_pop(L, 1);
        return false;
    }
    lua_pop(L, 1);
    w.reg.get<Geometry>(e).mesh.shapes = std::move(shapes);
    return true;
}

static void setShapeWeight(entt::registry& reg, entt::entity e, const std::string& name, float weight) {
    if (auto* gc = reg.try_get<Geometry>(e))
        for (auto& sh : gc->mesh.shapes)
            if (sh.name == name)
                sh.weight = weight;
}

static std::vector<entt::entity> subtreeEntities(entt::registry& reg, entt::entity root) {
    std::map<unsigned, std::vector<entt::entity>> children;
    for (auto [c, p] : reg.view<Parent>().each())
        children[entt::to_integral(p.e)].push_back(c);
    std::vector<entt::entity> out;
    std::vector<entt::entity> stack{root};
    while (!stack.empty()) {
        const auto cur = stack.back();
        stack.pop_back();
        out.push_back(cur);
        if (const auto it = children.find(entt::to_integral(cur)); it != children.end())
            for (const auto c : it->second)
                stack.push_back(c);
    }
    return out;
}

/// scene.entity(name?: string) -> entity | create a new empty entity and return its id. With `name` it is also
/// registered under that world name (looked up by scene.get_entity, used in URLs and spawn ref resolution). An entity
/// does nothing until components are emplaced on it; destroy it with scene.destroy.
///     local e = scene.entity("hero")
static int lEntity(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    const entt::entity e = w.reg.create();
    const char* name = luaL_optstring(L, 1, nullptr);
    if (name)
        setName(w.reg, e, name);
    luaPushEnt(L, e);
    return 1;
}

using CompMutateFn = bool (*)(entt::registry&, entt::entity, const std::string&, const CompFields&, std::string&);

static int lCompMutate(lua_State* L, const char* op, CompMutateFn fn) {
    Engine& w = SceneScript::sSelf(L)->w();
    const entt::entity e = luaReadEnt(L, 1);
    const std::string type = luaL_checkstring(L, 2);
    const bool geom = type == "Geometry";
    CompFields fields;
    std::string err;
    if (lua_istable(L, 3) && !readCompFields(L, 3, fields, err, geom ? "shapes" : nullptr))
        return luaL_error(L, "scene.%s %s: %s", op, type.c_str(), err.c_str());
    if (!fn(w.reg, e, type, fields, err))
        return luaL_error(L, "scene.%s %s: %s", op, type.c_str(), err.c_str());
    if (geom && !applyGeomShapes(w, e, L, err))
        return luaL_error(L, "scene.%s %s: %s", op, type.c_str(), err.c_str());
    return 0;
}

/// scene.emplace(e: entity, type: string, fields?: table) | create (or replace) component `type` on e from a field
/// table; see the Component Reference below for valid types and fields. Omitted fields take their C++ defaults; an
/// unknown type or malformed field is an error. A Geometry table may additionally carry "shapes" = an array of shape-key
/// tables {name, pos, nrm?, uv?, idx?}. Returns nothing - read the result back with scene.component(e, type).
///     local e = scene.entity()
///     scene.emplace(e, "Transform", { pos = {0, 2, 0}, quat = {0, 0.7071, 0, 0.7071} })
static int lCompEmplace(lua_State* L) {
    return lCompMutate(L, "emplace", compEmplace);
}

/// scene.replace(e: entity, type: string, fields?: table) | like scene.emplace, but the component must already exist on
/// e (error otherwise); use it to rewrite a whole component in place. Same field-table rules as emplace (a Geometry
/// table may carry "shapes").
static int lCompReplace(lua_State* L) {
    return lCompMutate(L, "replace", compReplace);
}

static entt::entity resolveRef(const std::unordered_map<std::string, entt::entity>& batch, const entt::registry& reg,
                               const std::string& name) {
    const auto it = batch.find(name);
    if (it != batch.end())
        return it->second;
    return findNamedEntity(reg, name);
}

/// scene.spawn(tbl: table, parent?: entity|string) -> table | materialize a name->node map into live entities in one
/// call. Each node is a component-name -> field-table map (e.g. {Transform = {...}, RigidBody = {...}}); the map key
/// becomes the world name (suffixed "#2", "#3", ... when the name is already taken), and "Name" keys inside a node are
/// ignored. Refs: an integer is used as-is; a string resolves against this spawn's names first, then world names. A
/// Renderable without "geom" defaults to the node's own Geometry. `parent` (entity or name, must have a Transform)
/// parents every root node that has no Parent of its own. Returns the name->entity map.
///     local e = scene.spawn({
///         col  = { CapsuleShape = { halfLen = 0.5, radius = 0.3 } },
///         body = { Transform = { pos = {0, 1, 0} },
///                  RigidBody = { mass = 10, colliders = { "col" } } },
///     })
///     print(e.body)  -- the rigid-body entity
static int lSpawn(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    luaL_checktype(L, 1, LUA_TTABLE);
    const int tbl = lua_absindex(L, 1);
    entt::entity parent = entt::null;
    if (lua_isnumber(L, 2)) {
        parent = luaReadEnt(L, 2);
    } else if (lua_isstring(L, 2)) {
        parent = findNamedEntity(w.reg, lua_tostring(L, 2));
        if (parent == entt::null)
            return luaL_error(L, "scene.spawn: unknown parent '%s'", lua_tostring(L, 2));
    }
    if (parent != entt::null && !w.reg.try_get<Transform>(parent))
        return luaL_error(L, "scene.spawn: parent must have a Transform");

    std::vector<std::string> keys;
    std::unordered_map<std::string, entt::entity> batch;
    lua_pushnil(L);
    while (lua_next(L, tbl) != 0) {
        const char* key = luaL_checkstring(L, -2);
        if (!lua_istable(L, -1)) {
            lua_pop(L, 1);
            return luaL_error(L, "scene.spawn: node '%s' must be a table", key);
        }
        keys.emplace_back(key);
        std::string wn = key;
        int n = 2;
        while (findNamedEntity(w.reg, wn) != entt::null)
            wn = std::string(key) + "#" + std::to_string(n++);
        const entt::entity e = w.reg.create();
        setName(w.reg, e, wn);
        batch[key] = e;
        lua_pop(L, 1);
    }

    for (const std::string& key : keys) {
        const entt::entity e = batch[key];
        lua_getfield(L, tbl, key.c_str());
        const int node = lua_absindex(L, -1);
        for (int ci = 0; ci < 2; ++ci) {
            const char* cn = ci == 0 ? "Transform" : "Parent";
            if (lua_getfield(L, node, cn) == 0) {
                lua_pop(L, 1);
                continue;
            }
            const int fidx = lua_absindex(L, -1);
            CompFields fields;
            std::string err;
            if (!readCompFields(L, fidx, fields, err, nullptr))
                return luaL_error(L, "scene.spawn: %s.%s: %s", key.c_str(), cn, err.c_str());
            for (auto& f : fields)
                if (f.isStr && f.name == "e") {
                    const entt::entity r = resolveRef(batch, w.reg, f.str);
                    if (r == entt::null)
                        return luaL_error(L, "scene.spawn: %s.%s: unknown entity '%s'", key.c_str(), cn, f.str.c_str());
                    f.isStr = false;
                    f.hasEnt = true;
                    f.ent = r;
                }
            if (!compEmplace(w.reg, e, cn, fields, err))
                return luaL_error(L, "scene.spawn: %s.%s: %s", key.c_str(), cn, err.c_str());
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }

    for (const std::string& key : keys) {
        const entt::entity e = batch[key];
        lua_getfield(L, tbl, key.c_str());
        const int node = lua_absindex(L, -1);
        std::vector<std::string> comps;
        bool hasGeom = false;
        lua_pushnil(L);
        while (lua_next(L, node) != 0) {
            const std::string cn = lua_tostring(L, -2);
            if (!lua_istable(L, -1)) {
                lua_pop(L, 1);
                return luaL_error(L, "scene.spawn: %s.%s must be a table", key.c_str(), cn.c_str());
            }
            if (cn != "Name") {
                comps.push_back(cn);
                hasGeom = hasGeom || cn == "Geometry";
            }
            lua_pop(L, 1);
        }
        for (const std::string& cn : comps) {
            if (cn == "Transform" || cn == "Parent")
                continue;
            lua_getfield(L, node, cn.c_str());
            const int fidx = lua_absindex(L, -1);
            CompFields fields;
            std::string err;
            if (!readCompFields(L, fidx, fields, err, nullptr)) {
                lua_pop(L, 1);
                return luaL_error(L, "scene.spawn: %s.%s: %s", key.c_str(), cn.c_str(), err.c_str());
            }
            const TypeDesc* t = refl::findType(cn.c_str());
            if (t) {
                for (auto& f : fields) {
                    const FieldDesc* d = findField(t, f.name);
                    if (!d)
                        continue;
                    if (f.isStr && d->kind == FieldKind::Ref) {
                        const entt::entity r = resolveRef(batch, w.reg, f.str);
                        if (r == entt::null) {
                            lua_pop(L, 1);
                            return luaL_error(L, "scene.spawn: %s.%s.%s: unknown entity '%s'", key.c_str(), cn.c_str(),
                                              f.name.c_str(), f.str.c_str());
                        }
                        f.isStr = false;
                        f.hasEnt = true;
                        f.ent = r;
                    } else if (f.isStrArr && d->kind == FieldKind::EntArr) {
                        f.arr.clear();
                        for (const std::string& s : f.strArr) {
                            const entt::entity r = resolveRef(batch, w.reg, s);
                            if (r == entt::null) {
                                lua_pop(L, 1);
                                return luaL_error(L, "scene.spawn: %s.%s.%s: unknown entity '%s'", key.c_str(),
                                                  cn.c_str(), f.name.c_str(), s.c_str());
                            }
                            f.arr.push_back((float)r);
                        }
                        f.isStrArr = false;
                        f.isArr = true;
                    }
                }
            }
            if (cn == "Renderable" && hasGeom) {
                bool haveGeomRef = false;
                for (const auto& f : fields)
                    haveGeomRef = haveGeomRef || f.name == "geom";
                if (!haveGeomRef) {
                    CompField gf;
                    gf.name = "geom";
                    gf.hasEnt = true;
                    gf.ent = e;
                    fields.push_back(std::move(gf));
                }
            }
            if (!compEmplace(w.reg, e, cn, fields, err)) {
                lua_pop(L, 1);
                return luaL_error(L, "scene.spawn: %s.%s: %s", key.c_str(), cn.c_str(), err.c_str());
            }
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }

    if (parent != entt::null)
        for (const std::string& key : keys)
            if (!w.reg.try_get<Parent>(batch[key]))
                w.reg.emplace<Parent>(batch[key], parent);

    lua_createtable(L, 0, (int)keys.size());
    for (const std::string& key : keys) {
        lua_pushstring(L, key.c_str());
        luaPushEnt(L, batch[key]);
        lua_settable(L, -3);
    }
    return 1;
}

/// scene.has(e: entity, type: string) -> bool | true if e carries component `type` (a reflected component name such as
/// "Transform" or "RigidBody"); false for unknown types.
static int lHas(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    const entt::entity e = luaReadEnt(L, 1);
    const std::string type = luaL_checkstring(L, 2);
    lua_pushboolean(L, hasComponentByName(w.reg, e, type));
    return 1;
}

static void compViewCtx(lua_State* L, entt::entity& e, const CompReg*& c) {
    lua_pushstring(L, "\1ent");
    lua_rawget(L, 1);
    e = (entt::entity)(uint32_t)luaL_checkinteger(L, -1);
    lua_pop(L, 1);
    lua_pushstring(L, "\1reg");
    lua_rawget(L, 1);
    c = static_cast<const CompReg*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
}

static int compViewIndex(lua_State* L) {
    entt::entity e;
    const CompReg* c;
    compViewCtx(L, e, c);
    const char* name = luaL_checkstring(L, 2);
    Engine& w = SceneScript::sSelf(L)->w();
    void* b = c->tryGet(w.reg, e);
    if (!b) {
        lua_pushnil(L);
        return 1;
    }
    const FieldDesc* d = findField(c->desc, name);
    if (!d) {
        lua_pushnil(L);
        return 1;
    }
    const char* src = (const char*)b + d->offset;
    switch (d->kind) {
    case FieldKind::SliderF:
        lua_pushnumber(L, *(const float*)src);
        break;
    case FieldKind::SliderI:
        lua_pushnumber(L, (double)*(const int*)src);
        break;
    case FieldKind::Checkbox:
        lua_pushboolean(L, *(const bool*)src);
        break;
    case FieldKind::Color:
    case FieldKind::DragV3: {
        const auto* v = (const float*)src;
        LuaTable t(L, 3, 0);
        t.appendNum(v[0]);
        t.appendNum(v[1]);
        t.appendNum(v[2]);
        break;
    }
    case FieldKind::Vec2: {
        const auto* v = (const float*)src;
        LuaTable t(L, 2, 0);
        t.appendNum(v[0]);
        t.appendNum(v[1]);
        break;
    }
    case FieldKind::Quat: {
        const auto* v = (const float*)src;
        LuaTable t(L, 4, 0);
        t.appendNum(v[0]);
        t.appendNum(v[1]);
        t.appendNum(v[2]);
        t.appendNum(v[3]);
        break;
    }
    case FieldKind::Ref:
        luaPushEnt(L, *(const entt::entity*)src);
        break;
    case FieldKind::Str:
        lua_pushstring(L, (const char*)(*(const std::string*)src).c_str());
        break;
    case FieldKind::StrArr: {
        const auto& a = *(const std::vector<std::string>*)src;
        LuaTable t(L, (int)a.size(), 0);
        for (const auto& s : a)
            t.appendStr(s);
        break;
    }
    case FieldKind::FloatArr: {
        const auto& a = *(const std::vector<float>*)src;
        LuaTable t(L, (int)a.size(), 0);
        for (float v : a)
            t.appendNum(v);
        break;
    }
    case FieldKind::UIntArr: {
        const auto& a = *(const std::vector<uint32_t>*)src;
        LuaTable t(L, (int)a.size(), 0);
        for (uint32_t v : a)
            t.appendNum(v);
        break;
    }
    case FieldKind::EntArr: {
        const auto& a = *(const std::vector<entt::entity>*)src;
        LuaTable t(L, (int)a.size(), 0);
        int i = 1;
        for (entt::entity v : a) {
            luaPushEnt(L, v);
            lua_seti(L, t.idx, i++);
        }
        break;
    }
    }
    return 1;
}

static int compViewNewIndex(lua_State* L) {
    entt::entity e;
    const CompReg* c;
    compViewCtx(L, e, c);
    Engine& w = SceneScript::sSelf(L)->w();
    if (!w.reg.valid(e))
        return luaL_error(L, "scene view: entity removed");
    const char* name = luaL_checkstring(L, 2);
    CompField f;
    f.name = name;
    if (lua_isboolean(L, 3)) {
        f.v[0] = lua_toboolean(L, 3) ? 1.0f : 0.0f;
        f.n = 1;
    } else if (lua_type(L, 3) == LUA_TSTRING) {
        // type-based tests only, as in readCompFields: lua_isstring() is true for numbers and
        // lua_isnumber() is true for numeric strings, so a count label of "3" needs the real type
        f.isStr = true;
        f.str = lua_tostring(L, 3);
    } else if (lua_type(L, 3) == LUA_TNUMBER) {
        f.v[0] = (float)lua_tonumber(L, 3);
        f.n = 1;
        if (lua_isinteger(L, 3)) {
            f.hasEnt = true;
            f.ent = luaReadEnt(L, 3);
        }
    } else if (lua_istable(L, 3)) {
        const int t = lua_absindex(L, 3);
        bool anyNum = false;
        for (int i = 1;; ++i) {
            lua_geti(L, t, i);
            if (lua_isnoneornil(L, -1)) {
                lua_pop(L, 1);
                break;
            }
            if (lua_type(L, -1) == LUA_TNUMBER) {
                f.arr.emplace_back((float)lua_tonumber(L, -1));
                anyNum = true;
            } else if (lua_type(L, -1) == LUA_TSTRING) {
                f.strArr.emplace_back(lua_tostring(L, -1));
            } else {
                lua_pop(L, 2);
                return luaL_error(L, "field '%s' must be an array of numbers or strings", name);
            }
            lua_pop(L, 1);
            f.n = i;
        }
        if (f.n == 0)
            return luaL_error(L, "field '%s' must be a non-empty array of numbers or strings", name);
        if (anyNum && !f.strArr.empty())
            return luaL_error(L, "field '%s' mixes numbers and strings", name);
        f.isArr = anyNum;
        f.isStrArr = !anyNum;
    } else {
        return luaL_error(L, "field '%s' must be a number, boolean, string, or array", name);
    }
    std::string err;
    if (!compWriteField(w.reg, e, c->name, f, err))
        return luaL_error(L, "scene view: %s", err.c_str());
    return 0;
}

static void compViewMetaEnsure(lua_State* L, SceneScript* host) {
    const char* key = "3dsim.CompView.meta";
    lua_getfield(L, LUA_REGISTRYINDEX, key);
    if (!lua_isnil(L, -1)) {
        lua_pop(L, 1);
        return;
    }
    lua_pop(L, 1);
    luaL_newmetatable(L, "3dsim.CompView");
    lua_pushlightuserdata(L, host);
    lua_pushcclosure(L, compViewIndex, 1);
    lua_setfield(L, -2, "__index");
    lua_pushlightuserdata(L, host);
    lua_pushcclosure(L, compViewNewIndex, 1);
    lua_setfield(L, -2, "__newindex");
    lua_setfield(L, LUA_REGISTRYINDEX, key);
}

/// scene.component(e: entity, type: string) -> table|nil | a live view of component `type` on e (nil when absent).
/// Reads resolve on every access, so the view always sees current values; writes go straight into the component and
/// require it to already exist (create it with scene.emplace/replace first). The view is not a copy - do not keep it
/// alive across scene.destroy calls. Unknown types are an error; engine-state types (e.g. "KeyboardInput") are
/// reported as such. vec3 fields read as {x,y,z}, quats as {x,y,z,w}.
///     local t = scene.component(e, "Transform")
///     print(t.pos[1])        -- live x position
///     t.quat = {0, 0, 0, 1}  -- write-through (component must exist)
static int lComponent(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    const entt::entity e = luaReadEnt(L, 1);
    const std::string type = luaL_checkstring(L, 2);
    const CompReg* c = compFor(type);
    if (!c) {
        std::string msg = refl::findType(type.c_str())
                              ? "component '" + type + "' is engine state, not an entity component"
                              : "unknown component '" + type + "'";
        return luaL_error(L, "scene.component: %s", msg.c_str());
    }
    if (!c->tryGet(w.reg, e)) {
        lua_pushnil(L);
        return 1;
    }
    compViewMetaEnsure(L, SceneScript::sSelf(L));
    lua_newtable(L);
    lua_pushinteger(L, (lua_Integer)entt::to_integral(e));
    lua_setfield(L, -2, "\1ent");
    lua_pushlightuserdata(L, (void*)c);
    lua_setfield(L, -2, "\1reg");
    lua_getfield(L, LUA_REGISTRYINDEX, "3dsim.CompView.meta");
    lua_setmetatable(L, -2);
    return 1;
}

/// scene.remove(e: entity, type: string) | remove component `type` from e; errors if the type is unknown or the
/// component is absent. Any live views of it become invalid afterwards.
static int lCompRemove(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    const entt::entity e = luaReadEnt(L, 1);
    const std::string type = luaL_checkstring(L, 2);
    std::string err;
    if (!compRemove(w.reg, e, type, err))
        return luaL_error(L, "scene.remove %s: %s", type.c_str(), err.c_str());
    return 0;
}

/// scene.set_pose(e: entity|string, pos: vec3, quat: quat) | set the local Transform of e (pos = {x,y,z}, quat =
/// {x,y,z,w}); errors if e has no Transform. Local means relative to e's parent - read the composed result with
/// world_pose. Scale is untouched.
static int lSetPose(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    const entt::entity e = entityOrName(w, L, 1);
    if (e == entt::null || !w.reg.try_get<Transform>(e))
        return luaL_error(L, "scene.set_pose: no such entity with a Transform");
    Transform& t = w.reg.get<Transform>(e);
    t.pos = luaReadV3(L, 2);
    t.quat = luaReadQuat(L, 3);
    return 0;
}

/// scene.get_pose(e: entity|string) -> table | the local Transform of e as {pos = {x,y,z}, quat = {x,y,z,w}}; errors if
/// e has no Transform. A snapshot - copy it, mutate, and write back with set_pose to animate.
///     local p = scene.get_pose("cube")
///     print(p.pos[1], p.quat[4])  -- x position, quaternion w
static int lGetPose(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    const entt::entity e = entityOrName(w, L, 1);
    if (e == entt::null || !w.reg.try_get<Transform>(e))
        return luaL_error(L, "scene.get_pose: no such entity with a Transform");
    const Transform& t = w.reg.get<Transform>(e);
    lua_createtable(L, 0, 2);
    lua_createtable(L, 0, 3);
    lua_pushnumber(L, t.pos.x);
    lua_seti(L, -2, 1);
    lua_pushnumber(L, t.pos.y);
    lua_seti(L, -2, 2);
    lua_pushnumber(L, t.pos.z);
    lua_seti(L, -2, 3);
    lua_setfield(L, -2, "pos");
    lua_createtable(L, 0, 4);
    lua_pushnumber(L, t.quat.x);
    lua_seti(L, -2, 1);
    lua_pushnumber(L, t.quat.y);
    lua_seti(L, -2, 2);
    lua_pushnumber(L, t.quat.z);
    lua_seti(L, -2, 3);
    lua_pushnumber(L, t.quat.w);
    lua_seti(L, -2, 4);
    lua_setfield(L, -2, "quat");
    return 1;
}

/// scene.world_pose(e: entity|string) -> table | the world-space pose of e as {pos = {x,y,z}, quat = {x,y,z,w}}. This
/// walks Transform+Parent live, so it is always current (unlike the per-substep WorldTransform snapshot the renderer
/// uses). Errors if e has no Transform.
static int lWorldPose(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    const entt::entity e = entityOrName(w, L, 1);
    if (e == entt::null || !w.reg.try_get<Transform>(e))
        return luaL_error(L, "scene.world_pose: no such entity with a Transform");
    const Transform t = worldTransform(w.reg, e);
    lua_createtable(L, 0, 2);
    lua_createtable(L, 0, 3);
    lua_pushnumber(L, t.pos.x);
    lua_seti(L, -2, 1);
    lua_pushnumber(L, t.pos.y);
    lua_seti(L, -2, 2);
    lua_pushnumber(L, t.pos.z);
    lua_seti(L, -2, 3);
    lua_setfield(L, -2, "pos");
    lua_createtable(L, 0, 4);
    lua_pushnumber(L, t.quat.x);
    lua_seti(L, -2, 1);
    lua_pushnumber(L, t.quat.y);
    lua_seti(L, -2, 2);
    lua_pushnumber(L, t.quat.z);
    lua_seti(L, -2, 3);
    lua_pushnumber(L, t.quat.w);
    lua_seti(L, -2, 4);
    lua_setfield(L, -2, "quat");
    return 1;
}

/// scene.set_morph(e: entity|string, name: string, weight: number) | set the blend weight (0..1) of shape key `name` on
/// mesh e; when e is a skinned character (no Geometry of its own) the weight is applied to every mesh linked to its
/// Skeleton. List available keys with scene.shapes.
static int lSetMorph(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    const entt::entity e = entityOrName(w, L, 1);
    const std::string name = luaL_checkstring(L, 2);
    const auto weight = (float)luaL_checknumber(L, 3);
    if (e != entt::null && w.reg.try_get<Geometry>(e)) {
        setShapeWeight(w.reg, e, name, weight);
        return 0;
    }
    const entt::entity skel = skelEntity(w, e);
    if (skel == entt::null)
        return luaL_error(L, "scene.set_morph: not a skinned character");
    for (const entt::entity m : w.reg.get<Skeleton>(skel).meshes)
        setShapeWeight(w.reg, m, name, weight);
    return 0;
}

/// scene.shapes(e: entity|string) -> table | the shape keys of mesh e as an array of {name = string, weight = number}
/// (empty array when the mesh has none); errors if e has no Geometry.
///     for _, s in ipairs(scene.shapes("cube")) do print(s.name, s.weight) end
static int lShapes(lua_State* L) {
    const Engine& w = SceneScript::sSelf(L)->w();
    const entt::entity e = entityOrName(w, L, 1);
    if (e == entt::null || !w.reg.try_get<Geometry>(e))
        return luaL_error(L, "scene.shapes: not a mesh");
    const auto& shapes = w.reg.get<Geometry>(e).mesh.shapes;
    lua_createtable(L, (int)shapes.size(), 0);
    for (size_t i = 0; i < shapes.size(); ++i) {
        lua_createtable(L, 0, 2);
        lua_pushstring(L, shapes[i].name.c_str());
        lua_setfield(L, -2, "name");
        lua_pushnumber(L, shapes[i].weight);
        lua_setfield(L, -2, "weight");
        lua_seti(L, -2, (int)i + 1);
    }
    return 1;
}

/// scene.link_mesh(skel: entity|string, mesh: entity|string) | add mesh to the skinned-mesh list of skeleton skel so it
/// is posed by the same bones and receives scene.set_morph weights; errors if skel has no Skeleton.
static int lLinkMesh(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    const entt::entity skel = entityOrName(w, L, 1);
    const entt::entity mesh = entityOrName(w, L, 2);
    if (skel == entt::null || !w.reg.try_get<Skeleton>(skel))
        return luaL_error(L, "scene.link_mesh: first arg is not a skeleton");
    if (mesh == entt::null)
        return luaL_error(L, "scene.link_mesh: second arg is not an entity");
    w.reg.get<Skeleton>(skel).meshes.push_back(mesh);
    return 0;
}

/// scene.get_entity(name: string) -> entity|nil | look up a world name (as given to scene.entity or produced by
/// scene.spawn); nil when no such entity exists.
static int lFind(lua_State* L) {
    const std::string name = luaL_checkstring(L, 1);
    const entt::entity e = findNamedEntity(SceneScript::sSelf(L)->w().reg, name);
    if (e == entt::null) {
        lua_pushnil(L);
        return 1;
    }
    luaPushEnt(L, e);
    return 1;
}

/// scene.name(e: entity) -> string|nil | the world name of e (as given to scene.entity or produced by scene.spawn);
/// nil when e has no Name component. The reverse of get_entity.
static int lName(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    const entt::entity e = luaReadEnt(L, 1);
    if (auto* n = w.reg.try_get<Name>(e)) {
        lua_pushstring(L, n->id.c_str());
        return 1;
    }
    lua_pushnil(L);
    return 1;
}

/// scene.find_components(component: string, root?: entity) -> table | every entity carrying `component` in root's
/// subtree (root included) as an array of entities; when root is omitted, all top-level entities are searched - i.e.
/// the whole world.
static int lFindComponents(lua_State* L) {
    const Engine& w = SceneScript::sSelf(L)->w();
    const std::string comp = luaL_checkstring(L, 1);
    const entt::entity root = lua_isnumber(L, 2) ? luaReadEnt(L, 2) : entt::null;
    const auto found = findComponentEntities(w, root, comp);
    lua_createtable(L, (int)found.size(), 0);
    for (size_t i = 0; i < found.size(); ++i) {
        luaPushEnt(L, found[i]);
        lua_seti(L, -2, (int)i + 1);
    }
    return 1;
}

/// scene.named() -> table | every named entity as an array of {name = string, entity = entity}, sorted by entity id
/// (the scene editor's source list).
static int lNamed(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    std::vector<std::pair<entt::entity, std::string>> named;
    for (auto [e, n] : w.reg.view<Name>().each())
        named.emplace_back(e, n.id);
    std::ranges::sort(named, [](auto& a, auto& b) { return a.first < b.first; });
    LuaTable arr(L, (int)named.size(), 0);
    for (const auto& [e, name] : named) {
        LuaTable t(L);
        t.setStr("name", name);
        luaPushEnt(L, e);
        lua_setfield(L, t.idx, "entity");
        arr.appendTable(t.idx);
        lua_pop(L, 1);
    }
    lua_pushvalue(L, arr.idx);
    return 1;
}

/// scene.components(e: entity) -> table | the reflected component type names on e as an array of strings (e.g.
/// {"Transform", "RigidBody"}); the scene editor's field-list source.
static int lComponents(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    const entt::entity e = luaReadEnt(L, 1);
    const auto comps = refl::entityFields(w.reg, e);
    LuaTable arr(L, (int)comps.size(), 0);
    for (const auto& [t, ref] : comps)
        if (t)
            arr.appendStr(t->name);
    lua_pushvalue(L, arr.idx);
    return 1;
}

/// input.key_down(kb: entity, code: number) -> bool | true while key `code` (a GLFW key code, e.g. 65 = 'A', 32 = space)
/// is held on the KeyboardInput entity kb; false for out-of-range codes or when kb has no KeyboardInput. Find the
/// entity with scene.find_components("KeyboardInput").
static int lKeyDown(lua_State* L) {
    const Engine& w = SceneScript::sSelf(L)->w();
    const entt::entity e = luaReadEnt(L, 1);
    const int code = (int)luaL_checknumber(L, 2);
    if (code < 0 || code >= KeyboardInput::kMaxKeys) {
        lua_pushboolean(L, false);
        return 1;
    }
    const auto* ki = w.reg.try_get<KeyboardInput>(e);
    lua_pushboolean(L, ki && ki->keys[code]);
    return 1;
}

/// input.cursor_mode([mode]) -> number | get/set the window cursor mode: 0 normal, 1 hidden, 2 captured for mouse-look
/// (pointer invisible, position free). Returns the mode in effect. A captured cursor stops reaching widgets, so release
/// it before a scene wants clicks on its own HUD.
static int lCursorMode(lua_State* L) {
    GLFWwindow* win = SceneScript::sSelf(L)->w().app ? SceneScript::sSelf(L)->w().app->glfwWindow() : nullptr;
    if (!win) {
        lua_pushinteger(L, 0);
        return 1;
    }
    if (lua_gettop(L) >= 1) {
        const int mode = (int)luaL_checkinteger(L, 1);
        glfwSetInputMode(win, GLFW_CURSOR, mode == 2 ? GLFW_CURSOR_DISABLED
                                                     : (mode == 1 ? GLFW_CURSOR_HIDDEN : GLFW_CURSOR_NORMAL));
    }
    const int cur = glfwGetInputMode(win, GLFW_CURSOR);
    lua_pushinteger(L, cur == GLFW_CURSOR_DISABLED ? 2 : (cur == GLFW_CURSOR_HIDDEN ? 1 : 0));
    return 1;
}

/// input.cursor_center() -> x, y | warp the window cursor to the middle of the window and return that position in
/// window pixels. Called every frame with cursor_mode 2, look deltas stay small and screen-space picking stays centred.
static int lCursorCenter(lua_State* L) {
    GLFWwindow* win = SceneScript::sSelf(L)->w().app ? SceneScript::sSelf(L)->w().app->glfwWindow() : nullptr;
    int cx = 0, cy = 0;
    if (win) {
        int ww = 0, wh = 0;
        glfwGetWindowSize(win, &ww, &wh);
        cx = ww / 2;
        cy = wh / 2;
        glfwSetCursorPos(win, cx, cy);
    }
    lua_pushinteger(L, cx);
    lua_pushinteger(L, cy);
    return 2;
}

static bool s_mouseGrabbed = false; // a scene script is dragging a body with the mouse (camera.lua skips orbit while true)

/// input.mouse_grabbed([b]) -> bool | get/set whether a scene script is actively grabbing a body with the mouse.
/// camera.lua stops LMB orbiting while this is true, so a grab-drag doesn't spin the view.
static int lMouseGrabbed(lua_State* L) {
    if (lua_gettop(L) >= 1)
        s_mouseGrabbed = lua_toboolean(L, 1);
    lua_pushboolean(L, s_mouseGrabbed);
    return 1;
}

/// scene.get_script(target: string|entity) -> table|nil | the instance table of the script attached to the named entity
/// (or the given entity) - the same table its hooks receive as self, so per-instance fields are readable and writable and
/// module functions act as methods (`other:fn()`). nil when no ready script is attached. Don't hold it across destroys or
/// re-attaches; fetch fresh each use.
static int lGetScript(lua_State* L) {
    auto* self = SceneScript::sSelf(L);
    const entt::entity e = entityOrName(self->w(), L, 1);
    if (e == entt::null) {
        lua_pushnil(L);
        return 1;
    }
    const auto* ls = self->w().reg.try_get<LuaScript>(e);
    if (!ls || ls->inst < 0) {
        lua_pushnil(L);
        return 1;
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, ls->inst);
    return 1;
}

/// scene.attach_script(e: entity, file: string, params?: table) -> table|nil | attach a Lua module to e and activate it
/// immediately, returning its instance table (the same table its hooks receive as self; nil when the module fails to
/// load, error printed). Re-attaching replaces any existing script on e. `file` is resolved against the scenes dir
/// ("scenes/camera" or "camera.lua"); the module must return a table whose hooks (_on_ready, _animate, _physics - see
/// Script Hooks below) are called with the instance table as self. `params` is passed to _on_ready. Top-level variables
/// in the module are exposed as "name.LuaScript.<var>" URLs (bindable by UI widgets).
///     local cam = scene.entity("cam")
///     local fly = scene.attach_script(cam, "scenes/camera")  -- fly camera: look + wasd/qe movement
static int lAttachScript(lua_State* L) {
    auto* self = SceneScript::sSelf(L);
    Engine& w = self->w();
    const entt::entity e = luaReadEnt(L, 1);
    const std::string file = luaL_checkstring(L, 2);
    if (!w.reg.valid(e))
        return luaL_error(L, "scene.attach_script: invalid entity");
    auto* p = w.reg.try_get<LuaScript>(e);
    LuaScript& ls = p ? *p : w.reg.emplace<LuaScript>(e);
    if (ls.ready) {
        self->destroyScript(ls.inst, ls.params, ls.onReady, ls.animate, ls.physics, ls.triggerEnter, ls.triggerExit);
        ls = LuaScript{};
    }
    ls.file = file;
    if (lua_istable(L, 3))
        ls.params = self->newRef(L, 3);
    const int inst = self->activateOne(e);
    if (inst < 0) {
        lua_pushnil(L);
        return 1;
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, inst);
    return 1;
}

/// scene.destroy(e: entity) | destroy e and its whole subtree (all components, world names released). Errors when e is
/// a shape still referenced by a collider, a texture referenced by a material, or a geometry referenced by a renderable
/// outside the subtree - remove those references first. A no-op for already-destroyed entities.
static int lDestroy(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    const entt::entity e = luaReadEnt(L, 1);
    if (!w.reg.valid(e))
        return 0;
    if (w.reg.try_get<CapsuleShape>(e) || w.reg.try_get<BoxShape>(e) || w.reg.try_get<TaperedCapsule>(e) ||
        w.reg.try_get<SphereShape>(e))
        for (auto [c, col] : w.reg.view<Collider>().each())
            if (col.shape == e)
                return luaL_error(L, "scene.destroy: shape is referenced by a collider");
    if (w.reg.try_get<Texture>(e))
        for (auto [m, mat] : w.reg.view<Material>().each())
            if (mat.tex == e || mat.texMR == e || mat.texNormal == e || mat.texEmissive == e)
                return luaL_error(L, "scene.destroy: texture is referenced by a material");
    const auto subtree = subtreeEntities(w.reg, e);
    if (w.reg.try_get<Geometry>(e))
        for (auto [r, rend] : w.reg.view<Renderable>().each())
            if (rend.geom == e && std::ranges::find(subtree, r) == subtree.end())
                return luaL_error(L, "scene.destroy: geometry is referenced by a renderable");
    for (const auto c : subtree)
        w.reg.destroy(c);
    return 0;
}

/// scene.add_child(parent: entity, child: entity, opts?: table) | reparent child under parent (parent needs a
/// Transform; replaces any existing Parent on child). With opts.keepWorld = true the child's local pose is re-expressed
/// first so its world position does not change.
static int lAddChild(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    const entt::entity parent = luaReadEnt(L, 1);
    const entt::entity child = luaReadEnt(L, 2);
    if (!w.reg.valid(parent) || !w.reg.valid(child))
        return luaL_error(L, "scene.add_child: invalid entity");
    if (!w.reg.try_get<Transform>(parent))
        return luaL_error(L, "scene.add_child: parent has no Transform");
    bool keepWorld = false;
    if (lua_istable(L, 3)) {
        lua_getfield(L, 3, "keepWorld");
        keepWorld = lua_toboolean(L, -1);
        lua_pop(L, 1);
    }
    if (keepWorld) {
        if (!w.reg.try_get<Transform>(child))
            return luaL_error(L, "scene.add_child: keepWorld requires the child to have a Transform");
        const auto local =
            transformCompose(transformInvert(worldTransform(w.reg, parent)), worldTransform(w.reg, child));
        w.reg.get<Transform>(child) = local;
    }
    w.reg.emplace_or_replace<Parent>(child, parent);
    return 0;
}

/// scene.instance(geom: entity|string, opts: table) -> entity | draw opts.poses copies of geometry `geom` in ONE draw
/// call; returns the entity that owns them. opts = { poses = 10 floats per instance (x,y,z, qx,qy,qz,qw, sx,sy,sz),
/// material? = entity|string, pos?/quat?/scale? = one Transform shared by the whole group (poses are relative to it),
/// noShadow? = false, name? }. Instances are visual only: they carry no entity of their own, so they collide with
/// nothing, run no script and cannot be picked - use real entities for anything with behaviour.
static int lInstance(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    // lua_isstring() is true for numbers, so the type tag is the only safe test (see readCompFields)
    const entt::entity geom =
        lua_type(L, 1) == LUA_TSTRING ? findNamedEntity(w.reg, lua_tostring(L, 1)) : luaReadEnt(L, 1);
    if (!w.reg.try_get<Geometry>(geom))
        return luaL_error(L, "scene.instance: geometry entity has no Geometry component");
    luaL_checktype(L, 2, LUA_TTABLE);
    const int opts = lua_absindex(L, 2);
    std::string err;
    std::vector<float> poses;
    lua_getfield(L, opts, "poses");
    const bool ok = luaReadNumArray<float>(L, lua_absindex(L, -1), poses, err);
    lua_pop(L, 1);
    if (!ok || poses.empty() || poses.size() % 10 != 0)
        return luaL_error(L, "scene.instance: poses must be a multiple of 10 floats (pos, quat, scale): %s",
                          err.c_str());

    const entt::entity e = w.reg.create();
    Transform t;
    lua_getfield(L, opts, "pos");
    t.pos = luaReadV3(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, opts, "quat");
    if (lua_istable(L, -1))
        t.quat = luaReadQuat(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, opts, "scale");
    t.scale = luaReadV3(L, -1, {1, 1, 1});
    lua_pop(L, 1);
    w.reg.emplace<Transform>(e, t);

    lua_getfield(L, opts, "noShadow");
    const bool noShadow = lua_isnil(L, -1) ? false : lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    w.reg.emplace<Renderable>(e, geom, noShadow);

    lua_getfield(L, opts, "material");
    const entt::entity mat = lua_isnil(L, -1)
                                 ? entt::null
                                 : (lua_type(L, -1) == LUA_TSTRING ? findNamedEntity(w.reg, lua_tostring(L, -1))
                                                                   : luaReadEnt(L, lua_absindex(L, -1)));
    lua_pop(L, 1);
    if (mat != entt::null)
        w.reg.emplace<MaterialRef>(e, mat);

    lua_getfield(L, opts, "name");
    if (lua_isstring(L, -1))
        setName(w.reg, e, lua_tostring(L, -1));
    lua_pop(L, 1);

    w.reg.emplace<Instances>(e, std::move(poses));
    luaPushEnt(L, e);
    return 1;
}

void luaRegisterComponents(lua_State* L, SceneScript* host) {
    reg(L, host, "entity", lEntity);
    reg(L, host, "emplace", lCompEmplace);
    reg(L, host, "replace", lCompReplace);
    reg(L, host, "has", lHas);
    reg(L, host, "component", lComponent);
    reg(L, host, "remove", lCompRemove);
    reg(L, host, "set_pose", lSetPose);
    reg(L, host, "get_pose", lGetPose);
    reg(L, host, "world_pose", lWorldPose);
    reg(L, host, "set_morph", lSetMorph);
    reg(L, host, "shapes", lShapes);
    reg(L, host, "link_mesh", lLinkMesh);
    reg(L, host, "spawn", lSpawn);
    reg(L, host, "instance", lInstance);
    reg(L, host, "get_entity", lFind);
    reg(L, host, "get_script", lGetScript);
    reg(L, host, "name", lName);
    reg(L, host, "named", lNamed);
    reg(L, host, "components", lComponents);
    reg(L, host, "find_components", lFindComponents);
    reg(L, host, "attach_script", lAttachScript);
    reg(L, host, "destroy", lDestroy);
    reg(L, host, "add_child", lAddChild);
}

void luaRegisterInputTable(lua_State* L, SceneScript* host) {
    reg(L, host, "key_down", lKeyDown);
    reg(L, host, "mouse_grabbed", lMouseGrabbed);
    reg(L, host, "cursor_mode", lCursorMode);
    reg(L, host, "cursor_center", lCursorCenter);
}
