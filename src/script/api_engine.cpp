#include "script/scene_script.hpp"
#include "script/lua_util.hpp"

#include "app/engine.hpp"
#include "vk/vkapp.hpp"

namespace {

void reg(lua_State* L, SceneScript* host, const char* name, lua_CFunction fn) {
    lua_pushlightuserdata(L, host);
    lua_pushcclosure(L, fn, 1);
    lua_setfield(L, -2, name);
}

/// engine.performance_metrics() -> string | fps, additive CPU phase ms averages with last/max frame times and draw counts,
/// refreshed by the engine every frame; gpu is separate and requires VKSIM_PROFILE=1. Poll from _animate for a UI text widget.
int lPerformanceMetrics(lua_State* L) {
    const std::string& s = SceneScript::sSelf(L)->w().perfText;
    lua_pushstring(L, s.c_str());
    return 1;
}

/// engine.viewport() -> {w,h} | the rendered framebuffer size in physical pixels (Retina-scaled, so this is
/// what the renderer actually rasterizes - not glfw window size). nil under --no-graphics: callers that lay
/// out HUD panels must fall back to a default distance.
int lViewport(lua_State* L) {
    Engine& w = SceneScript::sSelf(L)->w();
    if (!w.app) {
        lua_pushnil(L);
        return 1;
    }
    const auto ext = w.app->extent();
    lua_createtable(L, 0, 2);
    lua_pushinteger(L, ext.width);
    lua_setfield(L, -2, "w");
    lua_pushinteger(L, ext.height);
    lua_setfield(L, -2, "h");
    return 1;
}

}

void luaRegisterEngineTable(lua_State* L, SceneScript* host) {
    reg(L, host, "performance_metrics", lPerformanceMetrics);
    reg(L, host, "viewport", lViewport);
}
