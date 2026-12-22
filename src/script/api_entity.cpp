#include "script/lua_entity.hpp"

#include "app/engine.hpp"
#include "core/ecs.hpp"
#include "script/scene_script.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string_view>
#include <vector>

namespace {

constexpr uint64_t kEntityMagic = 0x3373456e74697479ULL;
constexpr const char* kEntityMeta = "3dsim.Entity";
char kHostKey;
char kSceneKey;
char kInternKey;

struct EntityPayload {
    uint64_t magic;
    SceneScript* host;
    lua_State* owner;
    uint64_t epoch;
    entt::entity entity;
};

void reg(lua_State* L, SceneScript* host, const char* name, lua_CFunction fn) {
    lua_pushlightuserdata(L, host);
    lua_pushcclosure(L, fn, 1);
    lua_setfield(L, -2, name);
}

SceneScript* hostFromRegistry(lua_State* L) {
    lua_pushlightuserdata(L, &kHostKey);
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* host = static_cast<SceneScript*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return host;
}

EntityPayload* rawPayload(lua_State* L, int idx) {
    auto* p = static_cast<EntityPayload*>(luaL_testudata(L, idx, kEntityMeta));
    if (!p)
        return nullptr;
    if (p->magic != kEntityMagic)
        luaL_error(L, "corrupt entity handle");
    return p;
}

EntityPayload* checkedPayload(lua_State* L, int idx) {
    auto* p = rawPayload(L, idx);
    if (!p)
        return nullptr;
    if (p->owner != L || !p->host || p->host != hostFromRegistry(L) || p->epoch != p->host->epoch())
        luaL_error(L, "entity handle belongs to a different Lua state or scene");
    return p;
}

entt::entity checkedLiveSelf(lua_State* L) {
    auto* p = checkedPayload(L, 1);
    if (!p) {
        luaL_error(L, "entity method called without an entity handle");
        return entt::null;
    }
    if (p->entity == entt::null || !p->host->w().reg.valid(p->entity)) {
        luaL_error(L, "entity(%u) is no longer valid",
                   static_cast<unsigned>(entt::to_integral(p->entity)));
        return entt::null;
    }
    return p->entity;
}

int forward(lua_State* L, const char* name, std::initializer_list<int> args, int results) {
    const int originalTop = lua_gettop(L);
    lua_pushlightuserdata(L, &kSceneKey);
    lua_rawget(L, LUA_REGISTRYINDEX);
    lua_getfield(L, -1, name);
    lua_remove(L, -2);
    if (!lua_isfunction(L, -1))
        return luaL_error(L, "scene.%s is unavailable", name);
    int count = 0;
    for (const int idx : args) {
        if (idx <= originalTop) {
            lua_pushvalue(L, idx);
            ++count;
        }
    }
    lua_call(L, count, results);
    return results;
}

void registerMethod(lua_State* L, const char* name, lua_CFunction fn) {
    lua_pushcfunction(L, fn);
    lua_setfield(L, -2, name);
}

/// scene.handle(target: entity|int|string|nil) -> entity|nil | return the interned handle for an entity, legacy integer
/// id, or world name; nil for nil, the null entity, or an unknown name. Unlike scene.get_entity, integer input may be
/// stale so the resulting handle can be inspected with is_valid().
int lHandle(lua_State* L) {
    if (luaIsEntity(L, 1)) {
        checkedPayload(L, 1);
        lua_pushvalue(L, 1);
        return 1;
    }
    if (lua_isnoneornil(L, 1)) {
        lua_pushnil(L);
        return 1;
    }
    entt::entity e = entt::null;
    if (lua_type(L, 1) == LUA_TSTRING) {
        e = findNamedEntity(hostFromRegistry(L)->w().reg, lua_tostring(L, 1));
    } else if (lua_type(L, 1) == LUA_TNUMBER) {
        e = luaReadEntRaw(L, 1);
    } else {
        return luaL_error(L, "scene.handle: expected an entity, integer id, world name, or nil");
    }
    luaPushEntityHandle(L, e);
    return 1;
}

int entityIndex(lua_State* L) {
    auto* p = rawPayload(L, 1);
    const char* key = luaL_checkstring(L, 2);
    if (std::string_view(key) == "id") {
        luaPushEntId(L, p->entity);
        return 1;
    }
    if (std::string_view(key).starts_with("__")) {
        lua_pushnil(L);
        return 1;
    }
    lua_getmetatable(L, 1);
    lua_pushvalue(L, 2);
    lua_rawget(L, -2);
    return 1;
}

int entityNewIndex(lua_State* L) {
    return luaL_error(L, "entity handles are read-only (assign component fields through get_component())");
}

int entityEqual(lua_State* L) {
    auto* a = rawPayload(L, 1);
    auto* b = rawPayload(L, 2);
    lua_pushboolean(L, a && b && a->host == b->host && a->owner == b->owner && a->epoch == b->epoch &&
                            a->entity == b->entity);
    return 1;
}

int entityToString(lua_State* L) {
    const auto* p = rawPayload(L, 1);
    char text[64];
    std::snprintf(text, sizeof(text), "entity(%u)", static_cast<unsigned>(entt::to_integral(p->entity)));
    lua_pushstring(L, text);
    return 1;
}

/// entity-method e:is_valid() -> bool | true only while this exact handle's scene epoch and full entity generation are
/// live. Destroyed, recycled, and previous-scene handles return false.
int lEntityIsValid(lua_State* L) {
    const auto* p = rawPayload(L, 1);
    const bool valid = p && p->host && p->owner == L && p->host == hostFromRegistry(L) &&
                       p->epoch == p->host->epoch() && p->entity != entt::null && p->host->w().reg.valid(p->entity);
    lua_pushboolean(L, valid);
    return 1;
}

/// entity-method e:get_component(type: string) -> table|nil | return a live view of component `type` (nil when absent).
/// Reads resolve on every access and writes go straight into the component; vector/quat/array reads are snapshots.
/// Absent-component writes and destroyed/recycled entity views error. Unknown and engine-state types are rejected.
int lEntityGetComponent(lua_State* L) {
    checkedLiveSelf(L);
    return luaGetComponentView(L);
}

/// entity-method e:has_component(type: string) -> bool | delegate to scene.has; unknown component types return false.
int lEntityHasComponent(lua_State* L) {
    checkedLiveSelf(L);
    return forward(L, "has", {1, 2}, 1);
}

/// entity-method e:get_components() -> string[] | delegate to scene.components for the reflected component names.
int lEntityGetComponents(lua_State* L) {
    checkedLiveSelf(L);
    return forward(L, "components", {1}, 1);
}

/// entity-method e:get_name() -> string|nil | delegate to scene.name; entities without a world name return nil.
int lEntityGetName(lua_State* L) {
    checkedLiveSelf(L);
    return forward(L, "name", {1}, 1);
}

/// entity-method e:get_parent() -> entity|nil | return the direct parent handle, nil when unparented, or an error when
/// the stored parent is stale.
int lEntityGetParent(lua_State* L) {
    const entt::entity e = checkedLiveSelf(L);
    auto& reg = hostFromRegistry(L)->w().reg;
    const auto* parent = reg.try_get<Parent>(e);
    if (!parent || parent->e == entt::null) {
        lua_pushnil(L);
        return 1;
    }
    if (!reg.valid(parent->e))
        return luaL_error(L, "entity(%u) has a stale parent", static_cast<unsigned>(entt::to_integral(e)));
    luaPushEntityHandle(L, parent->e);
    return 1;
}

/// entity-method e:get_children() -> entity[] | return a fresh array of direct children sorted by full entity integral;
/// grandchildren are excluded and mutating the array does not change the hierarchy.
int lEntityGetChildren(lua_State* L) {
    const entt::entity e = checkedLiveSelf(L);
    auto& reg = hostFromRegistry(L)->w().reg;
    std::vector<entt::entity> children;
    for (auto [child, parent] : reg.view<Parent>().each())
        if (parent.e == e)
            children.push_back(child);
    std::ranges::sort(children, [](entt::entity a, entt::entity b) {
        return entt::to_integral(a) < entt::to_integral(b);
    });
    lua_createtable(L, static_cast<int>(children.size()), 0);
    for (size_t i = 0; i < children.size(); ++i) {
        luaPushEntityHandle(L, children[i]);
        lua_seti(L, -2, static_cast<int>(i + 1));
    }
    return 1;
}

/// entity-method e:destroy() | delegate to scene.destroy; destroying an already-stale handle in the same scene is a
/// no-op, and a previous-scene handle is rejected before it can affect a recycled id.
int lEntityDestroy(lua_State* L) {
    auto* p = checkedPayload(L, 1);
    if (!p)
        return luaL_error(L, "entity method called without an entity handle");
    if (!p->host->w().reg.valid(p->entity))
        return 0;
    return forward(L, "destroy", {1}, 0);
}

/// entity-method e:add_child(child: entity, opts?: table) | delegate to scene.add_child with e as the parent.
int lEntityAddChild(lua_State* L) {
    checkedLiveSelf(L);
    return forward(L, "add_child", {1, 2, 3}, 0);
}

/// entity-method e:emplace(type: string, fields?: table) | delegate to scene.emplace.
int lEntityEmplace(lua_State* L) {
    checkedLiveSelf(L);
    return forward(L, "emplace", {1, 2, 3}, 0);
}

/// entity-method e:replace(type: string, fields?: table) | delegate to scene.replace.
int lEntityReplace(lua_State* L) {
    checkedLiveSelf(L);
    return forward(L, "replace", {1, 2, 3}, 0);
}

/// entity-method e:remove_component(type: string) | delegate to scene.remove.
int lEntityRemoveComponent(lua_State* L) {
    checkedLiveSelf(L);
    return forward(L, "remove", {1, 2}, 0);
}

/// entity-method e:get_pose() -> table | delegate to scene.get_pose.
int lEntityGetPose(lua_State* L) {
    checkedLiveSelf(L);
    return forward(L, "get_pose", {1}, 1);
}

/// entity-method e:set_pose(pos: vec3, quat: quat) | delegate to scene.set_pose.
int lEntitySetPose(lua_State* L) {
    checkedLiveSelf(L);
    return forward(L, "set_pose", {1, 2, 3}, 0);
}

/// entity-method e:get_world_pose() -> table | delegate to scene.world_pose.
int lEntityGetWorldPose(lua_State* L) {
    checkedLiveSelf(L);
    return forward(L, "world_pose", {1}, 1);
}

/// entity-method e:attach_script(file: string, params?: table) -> table|nil | delegate to scene.attach_script.
int lEntityAttachScript(lua_State* L) {
    checkedLiveSelf(L);
    return forward(L, "attach_script", {1, 2, 3}, 1);
}

/// entity-method e:get_script() -> table|nil | delegate to scene.get_script.
int lEntityGetScript(lua_State* L) {
    checkedLiveSelf(L);
    return forward(L, "get_script", {1}, 1);
}

/// entity-method e:find_components(component: string) -> entity[] | delegate to scene.find_components with e as root.
int lEntityFindComponents(lua_State* L) {
    checkedLiveSelf(L);
    return forward(L, "find_components", {2, 1}, 1);
}

/// entity-method e:get(field: string) -> number|table|string|entity|nil | delegate to the entity form of scene.get.
int lEntityGet(lua_State* L) {
    checkedLiveSelf(L);
    return forward(L, "get", {1, 2}, 1);
}

/// entity-method e:set(field: string, value: number|table|string|entity|nil) | delegate to the entity form of scene.set.
int lEntitySet(lua_State* L) {
    checkedLiveSelf(L);
    return forward(L, "set", {1, 2, 3}, 0);
}

} // namespace

SceneScript* luaEntityHost(lua_State* L) {
    return hostFromRegistry(L);
}

bool luaIsEntity(lua_State* L, int idx) {
    return rawPayload(L, idx) != nullptr;
}

entt::entity luaReadEntRaw(lua_State* L, int idx) {
    if (auto* p = checkedPayload(L, idx))
        return p->entity;
    const lua_Integer value = luaL_checkinteger(L, idx);
    if (value < 0 || static_cast<uint64_t>(value) > std::numeric_limits<uint32_t>::max()) {
        luaL_error(L, "entity id %lld is outside the unsigned 32-bit range", static_cast<long long>(value));
        return entt::null;
    }
    return static_cast<entt::entity>(static_cast<uint32_t>(value));
}

entt::entity luaReadEnt(lua_State* L, int idx) {
    const bool handle = luaIsEntity(L, idx);
    const entt::entity e = luaReadEntRaw(L, idx);
    if (handle && e != entt::null) {
        auto* host = hostFromRegistry(L);
        if (host && !host->w().reg.valid(e)) {
            luaL_error(L, "entity(%u) is no longer valid",
                       static_cast<unsigned>(entt::to_integral(e)));
            return entt::null;
        }
    }
    return e;
}

void luaPushEntId(lua_State* L, entt::entity e) {
    lua_pushinteger(L, static_cast<lua_Integer>(entt::to_integral(e)));
}

void luaPushEntityHandle(lua_State* L, entt::entity e) {
    if (e == entt::null) {
        lua_pushnil(L);
        return;
    }
    auto* host = hostFromRegistry(L);
    if (!host) {
        luaL_error(L, "entity handles require an initialized SceneScript");
        return;
    }
    const auto key = static_cast<lua_Integer>(entt::to_integral(e));
    lua_pushlightuserdata(L, &kInternKey);
    lua_rawget(L, LUA_REGISTRYINDEX);
    lua_pushinteger(L, key);
    lua_rawget(L, -2);
    if (!lua_isnil(L, -1)) {
        lua_remove(L, -2);
        return;
    }
    lua_pop(L, 1);
    auto* p = static_cast<EntityPayload*>(lua_newuserdatauv(L, sizeof(EntityPayload), 0));
    *p = {kEntityMagic, host, L, host->epoch(), e};
    luaL_getmetatable(L, kEntityMeta);
    lua_setmetatable(L, -2);
    lua_pushinteger(L, key);
    lua_pushvalue(L, -2);
    lua_rawset(L, -4);
    lua_remove(L, -2);
}

void luaPushEnt(lua_State* L, entt::entity e) {
    auto* host = hostFromRegistry(L);
    if (host && !host->legacyEntities())
        luaPushEntityHandle(L, e);
    else
        luaPushEntId(L, e);
}

void luaRegisterEntity(lua_State* L, SceneScript* host) {
    lua_pushlightuserdata(L, &kHostKey);
    lua_pushlightuserdata(L, host);
    lua_rawset(L, LUA_REGISTRYINDEX);
    lua_pushlightuserdata(L, &kSceneKey);
    lua_pushvalue(L, -2);
    lua_rawset(L, LUA_REGISTRYINDEX);

    lua_newtable(L);
    lua_newtable(L);
    lua_pushstring(L, "v");
    lua_setfield(L, -2, "__mode");
    lua_setmetatable(L, -2);
    lua_pushlightuserdata(L, &kInternKey);
    lua_pushvalue(L, -2);
    lua_rawset(L, LUA_REGISTRYINDEX);
    lua_pop(L, 1);

    luaL_newmetatable(L, kEntityMeta);
    lua_pushcfunction(L, entityIndex);
    lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, entityNewIndex);
    lua_setfield(L, -2, "__newindex");
    lua_pushcfunction(L, entityEqual);
    lua_setfield(L, -2, "__eq");
    lua_pushcfunction(L, entityToString);
    lua_setfield(L, -2, "__tostring");
    lua_pushboolean(L, 0);
    lua_setfield(L, -2, "__metatable");
    registerMethod(L, "is_valid", lEntityIsValid);
    registerMethod(L, "get_component", lEntityGetComponent);
    registerMethod(L, "has_component", lEntityHasComponent);
    registerMethod(L, "get_components", lEntityGetComponents);
    registerMethod(L, "get_name", lEntityGetName);
    registerMethod(L, "get_parent", lEntityGetParent);
    registerMethod(L, "get_children", lEntityGetChildren);
    registerMethod(L, "destroy", lEntityDestroy);
    registerMethod(L, "add_child", lEntityAddChild);
    registerMethod(L, "emplace", lEntityEmplace);
    registerMethod(L, "replace", lEntityReplace);
    registerMethod(L, "remove_component", lEntityRemoveComponent);
    registerMethod(L, "get_pose", lEntityGetPose);
    registerMethod(L, "set_pose", lEntitySetPose);
    registerMethod(L, "get_world_pose", lEntityGetWorldPose);
    registerMethod(L, "attach_script", lEntityAttachScript);
    registerMethod(L, "get_script", lEntityGetScript);
    registerMethod(L, "find_components", lEntityFindComponents);
    registerMethod(L, "get", lEntityGet);
    registerMethod(L, "set", lEntitySet);
    lua_pop(L, 1);

    reg(L, host, "handle", lHandle);
}
