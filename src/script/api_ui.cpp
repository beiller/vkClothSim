#include "script/scene_script.hpp"
#include "script/lua_util.hpp"

#include "app/engine.hpp"
#include "ui.hpp"

#include "scene.hpp"

namespace {

void reg(lua_State* L, SceneScript* host, const char* name, lua_CFunction fn) {
    lua_pushlightuserdata(L, host);
    lua_pushcclosure(L, fn, 1);
    lua_setfield(L, -2, name);
}

/// ui.seq() -> number | the next UI layout order number. Call it once per widget you create and store it in the
/// widget's "order" field (the `ui` stdlib does this for you); the counter is shared with the C++ spawn functions so
/// layout stays stable across frames.
int lUiSeq(lua_State* L) {
    lua_pushnumber(L, SceneScript::sSelf(L)->w().uiSeq++);
    return 1;
}

/// ui.fire_button(url: string) | call the function named by a "name.LuaScript.fn" URL - the headless stand-in for a
/// button click or widget change (used by tests). The URL may carry one literal argument, "name.LuaScript.fn(3)" or
/// "fn(kind)": it arrives as the first parameter, ahead of the widget entity, so a grid of N buttons needs one
/// function rather than N wrappers that only say which cell was pressed. The widget entity is a handle; it is nil for
/// ui.fire_button, without changing the callback's argument positions.
int lFireButton(lua_State* L) {
    SceneScript::sSelf(L)->callUrl(luaL_checkstring(L, 1), entt::null);
    return 0;
}

/// ui.theme(o [, canvas]) | default look for UI windows created *after* this call:
/// o = { font = "fonts/Cinzel-Bold.ttf", px = 18, rounding = 12, frame = 4, borderPx = 1.5,
///       bg = {r,g,b,a}, border = {r,g,b,a}, accent = {r,g,b,a}, btn = {r,g,b,a} }.
/// Font paths resolve from the assets root; bg alpha < 1 makes the panel glass (the canvas blends). `rounding`
/// is the panel's corner radius, `frame` the cell's (omit it to follow `rounding`). border/accent/btn are the
/// game palette: the panel outline and cell hairlines, the outline of whichever cell is active, and the cell
/// fill (hover/active are brightenings of it). borderPx > 0 strokes the panel edge plus a soft glow inside it.
/// With a canvas the theme applies to that window only (per-window fonts); without it becomes the default for
/// later windows. ImGui keeps style and fonts per canvas context, so already-drawn windows keep their look.
int lTheme(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    UiTheme t;
    lua_getfield(L, 1, "font");
    if (lua_isstring(L, -1))
        t.font = lua_tostring(L, -1);
    lua_pop(L, 1);
    for (auto [key, out] : {std::pair{"px", &t.fontPx}, {"rounding", &t.rounding}, {"frame", &t.frame},
                            {"borderPx", &t.borderPx}}) {
        lua_getfield(L, 1, key);
        if (lua_isnumber(L, -1))
            *out = (float)lua_tonumber(L, -1);
        lua_pop(L, 1);
    }
    // a colour table left out keeps its default: bg opaque black (a solid panel), the palette invisible (an
    // editor theme that only sets font and rounding still looks like ImGui's own)
    const auto readCol = [L](const char* key, float out[4]) {
        lua_getfield(L, 1, key);
        const bool got = lua_istable(L, -1);
        if (got)
            for (int i = 0; i < 4; ++i) {
                lua_rawgeti(L, -1, i + 1);
                if (lua_isnumber(L, -1))
                    out[i] = (float)lua_tonumber(L, -1);
                lua_pop(L, 1);
            }
        lua_pop(L, 1);
        return got;
    };
    t.hasBg = readCol("bg", t.bg);
    // bitwise or: all three must still be read when an earlier one is present
    t.hasPalette = readCol("border", t.border) | readCol("accent", t.accent) | readCol("btn", t.btn);
    uiSetTheme(t, lua_isnoneornil(L, 2) ? entt::null : luaReadEnt(L, 2));
    return 0;
}

}

void luaRegisterUi(lua_State* L, SceneScript* host) {
    reg(L, host, "seq", lUiSeq);
    reg(L, host, "fire_button", lFireButton);
    reg(L, host, "theme", lTheme);
}
