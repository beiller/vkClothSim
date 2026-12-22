#pragma once
#include <entt/entt.hpp>
#include <lua.hpp>

struct SceneScript;

SceneScript* luaEntityHost(lua_State* L);
bool luaIsEntity(lua_State* L, int idx);
entt::entity luaReadEntRaw(lua_State* L, int idx);
entt::entity luaReadEnt(lua_State* L, int idx);
void luaPushEntityHandle(lua_State* L, entt::entity e);
void luaPushEntId(lua_State* L, entt::entity e);
void luaPushEnt(lua_State* L, entt::entity e);
int luaGetComponentView(lua_State* L);
