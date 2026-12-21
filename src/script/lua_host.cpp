#include "script/scene_script.hpp"
#include "script/lua_util.hpp"

#include "assets.hpp"
#include "scene.hpp"
#include "app/engine.hpp"
#include "util.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <lua.hpp>
#include <vector>

namespace {

struct ScriptTimeScope {
    ScriptMs& ms;
    float ScriptMs::* field;
    std::chrono::steady_clock::time_point start;
    ScriptTimeScope(ScriptMs& ms, float ScriptMs::* field) : ms(ms), field(field) {
        if (ms.enabled)
            start = std::chrono::steady_clock::now();
    }
    ~ScriptTimeScope() {
        if (ms.enabled)
            ms.*field += msBetween(start, std::chrono::steady_clock::now());
    }
};

int scenePanic(lua_State* L) {
    luaL_traceback(L, L, lua_tostring(L, -1), 1);
    std::fprintf(stderr, "3dsim: lua panic:\n%s\n", lua_tostring(L, -1));
    std::abort();
    return 0;
}

void pushJson(lua_State* L, const nlohmann::json& j) {
    if (j.is_object()) {
        lua_newtable(L);
        for (const auto& [k, v] : j.items()) {
            pushJson(L, v);
            lua_setfield(L, -2, k.c_str());
        }
    } else if (j.is_array()) {
        lua_newtable(L);
        int i = 0;
        for (const auto& e : j) {
            pushJson(L, e);
            lua_rawseti(L, -2, ++i);
        }
    } else if (j.is_string()) {
        lua_pushstring(L, j.get<std::string>().c_str());
    } else if (j.is_boolean()) {
        lua_pushboolean(L, j.get<bool>());
    } else if (j.is_number()) {
        lua_pushnumber(L, j.get<double>());
    } else {
        lua_pushnil(L);
    }
}

int uiTraceback(lua_State* L) {
    luaL_traceback(L, L, lua_tostring(L, -1), 0);
    return 1;
}

bool safeIncludePath(const std::string& p, std::string& err) {
    if (p.empty() || p.front() == '/') {
        err = "path must be relative to the assets dir";
        return false;
    }
    for (size_t i = 0;;) {
        const size_t j = p.find('/', i);
        const std::string c = p.substr(i, j == std::string::npos ? j : j - i);
        if (c == "..") {
            err = "path must not contain '..'";
            return false;
        }
        if (j == std::string::npos)
            return true;
        i = j + 1;
    }
}

int luaRequire(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    auto* self = (SceneScript*)lua_touserdata(L, lua_upvalueindex(1));
    std::string err;
    const int ref = self->includeModule(name, err);
    if (ref < 0)
        return luaL_error(L, "require '%s': %s", name, err.c_str());
    lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
    return 1;
}

}

SceneScript* SceneScript::sSelf(lua_State* L) {
    return (SceneScript*)lua_touserdata(L, lua_upvalueindex(1));
}

void SceneScript::init(Engine& w) {
    m_w = &w;
    L = luaL_newstate();
    lua_atpanic(L, scenePanic);
    luaL_openlibs(L);
    if (luaL_loadbuffer(L, "return _ENV", 11, "env") == LUA_OK) {
        lua_pcall(L, 0, 1, 0);
        if (lua_istable(L, -1))
            m_globalsRef = newRef(L, -1);
        lua_pop(L, 1);
    }
    lua_pushlightuserdata(L, this);
    lua_pushcclosure(L, luaRequire, 1);
    lua_setglobal(L, "require");
    lua_newtable(L);
    luaRegisterComponents(L, this);
    luaRegisterScene(L, this);
    lua_setglobal(L, "scene");

    lua_getglobal(L, "math");
    luaRegisterMath(L, this);
    lua_settop(L, -1);

    lua_newtable(L);
    luaRegisterGraphicsTable(L, this);
    lua_setglobal(L, "graphics");

    lua_newtable(L);
    luaRegisterPhysicsTable(L, this);
    luaRegisterFitTable(L, this);
    lua_setglobal(L, "physics");

    lua_newtable(L);
    luaRegisterAnimationTable(L, this);
    lua_setglobal(L, "animation");

    lua_newtable(L);
    luaRegisterSoftTable(L, this);
    lua_setglobal(L, "soft");

    lua_newtable(L);
    luaRegisterUi(L, this);
    lua_setglobal(L, "ui");

    lua_newtable(L);
    luaRegisterEngineTable(L, this);
    lua_setglobal(L, "engine");

    lua_newtable(L);
    luaRegisterInputTable(L, this);
    lua_setglobal(L, "input");
    m_time = 0.0f;
}

void SceneScript::watch(entt::registry& reg) {
    reg.on_destroy<LuaScript>().connect<&SceneScript::onScriptDestroy>(this);
}

int SceneScript::includeModule(const std::string& rel, std::string& err) {
    if (!safeIncludePath(rel, err))
        return -1;
    // "scenes/..." refs are shipped scripts (camera, mesh, ...): always the assets root.
    std::string full = rel.starts_with("scenes/") ? assetsRoot() + "/" + rel : scenesDir() + "/" + rel;
    if (!full.ends_with(".lua"))
        full += ".lua";
    if (const auto it = m_modules.find(full); it != m_modules.end())
        return it->second;
    std::ifstream in(full);
    if (!in && !rel.starts_with("scenes/")) {
        full = assetsRoot() + "/scenes/" + rel;
        if (!full.ends_with(".lua"))
            full += ".lua";
        if (const auto it2 = m_modules.find(full); it2 != m_modules.end())
            return it2->second;
        in = std::ifstream(full);
    }
    if (!in) {
        err = "cannot open '" + full + "'";
        return -1;
    }
    const std::string code((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (luaL_loadbuffer(L, code.data(), code.size(), full.c_str()) != LUA_OK) {
        err = lua_tostring(L, -1) ? lua_tostring(L, -1) : "unknown error";
        std::fprintf(stderr, "3dsim: %s: %s\n", full.c_str(), err.c_str());
        lua_pop(L, 1);
        return -1;
    }
    lua_newtable(L);
    const int modRef = newRef(L, -1);
    if (m_globalsRef > 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, m_globalsRef);
        lua_setfield(L, -2, "_G");
        lua_newtable(L);
        lua_rawgeti(L, LUA_REGISTRYINDEX, m_globalsRef);
        lua_setfield(L, -2, "__index");
        lua_setmetatable(L, -2);
    }
    lua_setupvalue(L, -2, 1);
    if (lua_pcall(L, 0, 1, 0) != LUA_OK) {
        err = lua_tostring(L, -1) ? lua_tostring(L, -1) : "unknown error";
        std::fprintf(stderr, "3dsim: %s: %s\n", full.c_str(), err.c_str());
        dropRef(modRef);
        lua_pop(L, 1);
        return -1;
    }
    int ref = modRef;
    if (lua_istable(L, -1))
        ref = newRef(L, -1);
    lua_pop(L, 1);
    m_modules[full] = ref;
    return ref;
}

bool SceneScript::loadMeshStdlib(std::string& err) {
    const int ref = includeModule("scenes/mesh", err);
    if (ref < 0)
        return false;
    lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
    lua_setglobal(L, "mesh");
    return true;
}

void SceneScript::loadTestStdlib() {
    std::string err;
    const int ref = includeModule("t", err);
    if (ref < 0)
        return;
    lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
    lua_setglobal(L, "t");
}

void SceneScript::buildUi(const nlohmann::json& spec) {
    std::string err;
    const int ref = includeModule("scenes/ui", err);
    if (ref < 0)
        throw SceneError(err);
    lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
    lua_getfield(L, -1, "main");
    lua_remove(L, -2);
    pushJson(L, spec);
    lua_pushcclosure(L, uiTraceback, 0);
    lua_insert(L, 1);
    if (lua_pcall(L, 1, 0, 1) != LUA_OK) {
        const char* msg = lua_tostring(L, -1);
        std::fprintf(stderr, "3dsim: buildUi error:\n%s\n", msg ? msg : "?");
        throw SceneError(msg ? msg : "unknown error");
    }
    lua_pop(L, 1);
}

Mesh SceneScript::readGeom(lua_State* L, int idx, std::string& err) {
    if (!lua_istable(L, idx)) {
        err = "expected a geometry table";
        return {};
    }
    Mesh m;
    if (!luaReadGeomField(L, idx, "pos", 3, m.pos, true, err))
        return m;
    if (!luaReadGeomField(L, idx, "nrm", 3, m.nrm, false, err))
        return m;
    if (!luaReadGeomField(L, idx, "uv", 2, m.uv, false, err))
        return m;
    if (!luaReadGeomField(L, idx, "idx", 1, m.indices, true, err))
        return m;
    std::vector<float> jf, wf;
    if (!luaReadGeomField(L, idx, "joints", 4, jf, false, err))
        return m;
    if (!luaReadGeomField(L, idx, "weights", 4, wf, false, err))
        return m;
    const int n = m.vertexCount();
    if (m.nrm.empty())
        m.nrm.assign((size_t)3 * n, 0.0f);
    if (m.uv.empty())
        m.uv.assign((size_t)2 * n, 0.0f);
    for (uint32_t i : m.indices)
        if (i >= (uint32_t)n) {
            err = "geometry: index out of range";
            return {};
        }
    if (!jf.empty() || !wf.empty()) {
        if (jf.size() != (size_t)4 * n || wf.size() != (size_t)4 * n) {
            err = "geometry: 'joints' and 'weights' must each have 4 * vertexCount entries";
            return {};
        }
        for (float v : jf)
            m.joints.push_back((uint32_t)v);
        m.weights = std::move(wf);
    }
    if (!luaReadShapesTable(L, idx, n, m.shapes, err))
        return {};
    return m;
}

bool SceneScript::callOnReady(int fnRef, int instRef) {
    if (std::ranges::find(m_failed, fnRef) != m_failed.end())
        return false; // already silenced by its error: see noteFailure
    lua_rawgeti(L, LUA_REGISTRYINDEX, fnRef);
    lua_rawgeti(L, LUA_REGISTRYINDEX, instRef);
    if (lua_pcall(L, 1, 0, 0) != LUA_OK) {
        noteFailure(fnRef, "_on_ready");
        return false;
    }
    return true;
}

bool SceneScript::callHook(int fnRef, int instRef, float dt) {
    if (std::ranges::find(m_failed, fnRef) != m_failed.end())
        return false; // already silenced by its error: see noteFailure
    lua_rawgeti(L, LUA_REGISTRYINDEX, fnRef);
    lua_rawgeti(L, LUA_REGISTRYINDEX, instRef);
    lua_pushnumber(L, dt);
    if (lua_pcall(L, 2, 0, 0) != LUA_OK) {
        noteFailure(fnRef, "script hook");
        return false;
    }
    return true;
}

void SceneScript::destroyScript(int inst, int params, int onReady, int animate, int physics, int triggerEnter,
                                int triggerExit) {
    for (int ref : {inst, params, onReady, animate, physics, triggerEnter, triggerExit})
        if (ref > 0)
            dropRef(ref);
}

bool SceneScript::callTrigger(int fnRef, int instRef, entt::entity other) {
    if (std::ranges::find(m_failed, fnRef) != m_failed.end())
        return false; // already silenced by its error: see noteFailure
    lua_rawgeti(L, LUA_REGISTRYINDEX, fnRef);
    lua_rawgeti(L, LUA_REGISTRYINDEX, instRef);
    luaPushEnt(L, other);
    if (lua_pcall(L, 2, 0, 0) != LUA_OK) {
        noteFailure(fnRef, "script hook");
        return false;
    }
    return true;
}

void SceneScript::triggerEvents(const std::vector<TriggerEvent>& evs) {
    if (!L)
        return;
    ScriptTimeScope timer(w().scriptMs, &ScriptMs::trigger);
    struct Call {
        entt::entity e;
        int fn;
        int inst;
        entt::entity other;
        int LuaScript::* field;
    };
    std::vector<Call> calls;
    for (const auto& ev : evs) {
        const auto* ls = w().reg.try_get<LuaScript>(ev.trigger);
        if (!ls || !ls->ready)
            continue;
        const int fn = ev.enter ? ls->triggerEnter : ls->triggerExit;
        if (fn <= 0)
            continue;
        calls.push_back({ev.trigger, fn, ls->inst, ev.other,
                         ev.enter ? &LuaScript::triggerEnter : &LuaScript::triggerExit});
    }
    for (auto& c : calls) {
        if (callTrigger(c.fn, c.inst, c.other))
            continue;
        if (auto* ls = w().reg.try_get<LuaScript>(c.e)) { // a hook may attach/destroy scripts: re-fetch
            dropRef(c.fn);
            ls->*c.field = -1;
        }
    }
}

static bool parseVarUrl(const std::string& url, std::string& name, std::string& path) {
    const size_t m = url.rfind(".LuaScript.");
    if (m == std::string::npos || m == 0 || m + 11 >= url.size())
        return false;
    name = url.substr(0, m);
    path = url.substr(m + 11);
    return true;
}

static void setDotted(lua_State* L, int baseIdx, const std::string& key, int valAbs);

static const LuaScript* findVarScript(const entt::registry& reg, const std::string& name, std::string& err) {
    entt::entity ent = entt::null;
    int found = 0;
    for (auto [e, n] : reg.view<Name>().each()) {
        if (n.id == name) {
            ent = e;
            ++found;
        }
        if (found > 1) {
            err = "entity name '" + name + "' is not unique";
            return nullptr;
        }
    }
    if (found == 0) {
        err = "unknown entity '" + name + "'";
        return nullptr;
    }
    const auto* ls = reg.try_get<LuaScript>(ent);
    if (!ls || ls->inst < 0) {
        err = "entity '" + name + "' has no script";
        return nullptr;
    }
    return ls;
}

bool SceneScript::varStr(const entt::registry& reg, const std::string& url, std::string& out, std::string& err) {
    std::string name, path;
    if (!parseVarUrl(url, name, path)) {
        err = "expected 'name.LuaScript.var'";
        return false;
    }
    const auto* ls = findVarScript(reg, name, err);
    if (!ls)
        return false;
    auto it = ls->varsS.find(path);
    if (it == ls->varsS.end()) {
        err = "no var '" + path + "' in script of '" + name + "'";
        return false;
    }
    out = it->second;
    return true;
}

void SceneScript::setVarStr(const entt::registry& reg, const std::string& url, const std::string& val, std::string& err) {
    std::string name, path;
    if (!parseVarUrl(url, name, path)) {
        err = "expected 'name.LuaScript.var'";
        return;
    }
    auto* ls = const_cast<LuaScript*>(findVarScript(reg, name, err));
    if (!ls)
        return;
    if (L && ls->mod > 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, ls->mod);
        lua_pushstring(L, val.c_str());
        setDotted(L, lua_gettop(L) - 1, path, lua_gettop(L));
        lua_pop(L, 2);
    }
    ls->varsS[path] = val;
}

void SceneScript::callUrl(const std::string& url, entt::entity arg) {
    if (url == "demo-window") { w().showDemo = true; return; }
    if (!L)
        return;
    ScriptTimeScope timer(w().scriptMs, &ScriptMs::ui);
    // A target may carry one literal argument: "game.LuaScript.use_slot(3)". UI grids build these URLs in a loop,
    // so without this a row of N cells needs N wrapper functions whose only job is to say which cell was pressed.
    // Digits are a number, anything else the bare word as a string ("use_kind(stamina)" -> "stamina").
    std::string target = url, lit;
    bool hasArg = false;
    if (const size_t open = url.find('('); open != std::string::npos && url.back() == ')') {
        lit = url.substr(open + 1, url.size() - open - 2);
        target = url.substr(0, open);
        hasArg = !lit.empty();
    }
    std::string name, path, err;
    if (!parseVarUrl(target, name, path)) {
        std::fprintf(stderr, "3dsim: bad target url '%s' (expected 'name.LuaScript.fn')\n", url.c_str());
        return;
    }
    const auto* ls = findVarScript(w().reg, name, err);
    if (!ls) {
        std::fprintf(stderr, "3dsim: target url '%s': %s\n", url.c_str(), err.c_str());
        return;
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, ls->mod);
    lua_getfield(L, -1, path.c_str());
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 2);
        std::fprintf(stderr, "3dsim: '%s' is not a function in the script of '%s'\n", path.c_str(), name.c_str());
        return;
    }
    int nargs = 1;
    if (hasArg) {
        const bool numeric = lit.find_first_not_of("0123456789.-+") == std::string::npos;
        if (numeric)
            lua_pushnumber(L, std::atof(lit.c_str()));
        else
            lua_pushstring(L, lit.c_str());
        nargs = 2;
    }
    lua_pushinteger(L, entt::to_integral(arg));
    if (lua_pcall(L, nargs, 0, 0) != LUA_OK)
        reportError("target url");
    lua_pop(L, 1);
}

void SceneScript::onScriptDestroy(entt::registry& reg, entt::entity e) {
    if (const auto* ls = reg.try_get<LuaScript>(e))
        destroyScript(ls->inst, ls->params, ls->onReady, ls->animate, ls->physics, ls->triggerEnter, ls->triggerExit);
}

/// script-instance | per-attach instance table passed as self to every hook; fields: entity (the attached entity), params (the table passed to scene.attach_script, when given); its __index metatable is the module, so module functions act as methods and inst fields hold per-instance state
/// script-hook _on_ready(inst) | called once when the attached module has loaded
/// script-hook _animate(inst, dt) | called every frame with the frame delta time in seconds
/// script-hook _physics(inst, dt) | called every physics tick (fixed rate, default 60 Hz, --phys-hz) before the Jolt step, with the tick dt; the place to write kinematic poses
/// script-hook _on_trigger_enter(inst, other) | called when a body enters this entity's sensor volume (KinematicBody.sensor = true); other is the entering entity; edge-triggered, once per entry
/// script-hook _on_trigger_exit(inst, other) | called when a body leaves that sensor volume
int SceneScript::activateOne(entt::entity e) {
    if (!w().reg.valid(e))
        return -1;
    std::string file;
    int paramsRef = -1;
    {
        const auto& ls = w().reg.get<LuaScript>(e);
        file = ls.file;
        paramsRef = ls.params;
    }
    std::string err;
    const int mod = includeModule(file, err);
    if (mod < 0) {
        std::fprintf(stderr, "3dsim: script '%s': %s\n", file.c_str(), err.c_str());
        if (auto* ls = w().reg.try_get<LuaScript>(e))
            ls->ready = true;
        return -1;
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, mod);
    lua_newtable(L);
    luaPushEnt(L, e);
    lua_setfield(L, -2, "entity");
    if (paramsRef > 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, paramsRef);
        lua_setfield(L, -2, "params");
    }
    lua_newtable(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, mod);
    lua_setfield(L, -2, "__index");
    lua_setmetatable(L, -2);
    const int instRef = newRef(L, -1);
    int onReadyRef = -1, animateRef = -1, physicsRef = -1, triggerEnterRef = -1, triggerExitRef = -1;
    const auto grab = [this, mod](const char* name, int& out) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, mod);
        lua_getfield(L, -1, name);
        if (lua_isfunction(L, -1))
            out = newRef(L, -1);
        lua_pop(L, 2);
    };
    grab("_on_ready", onReadyRef);
    grab("_animate", animateRef);
    grab("_physics", physicsRef);
    grab("_on_trigger_enter", triggerEnterRef);
    grab("_on_trigger_exit", triggerExitRef);
    lua_pop(L, 2);
    auto* ls = w().reg.try_get<LuaScript>(e);
    if (!ls) {
        dropRef(instRef);
        dropRef(onReadyRef);
        dropRef(animateRef);
        dropRef(physicsRef);
        dropRef(triggerEnterRef);
        dropRef(triggerExitRef);
        return -1;
    }
    ls->mod = mod;
    ls->inst = instRef;
    syncVars(w().reg, false);
    const bool ok = (onReadyRef <= 0) || callOnReady(onReadyRef, instRef);
    // _on_ready may emplace/destroy LuaScript components (attach_script, scene.destroy): the pool can
    // reallocate, so never write back through a pointer held across it
    ls = w().reg.try_get<LuaScript>(e);
    if (!ls) {
        dropRef(instRef);
        dropRef(paramsRef);
        dropRef(onReadyRef);
        dropRef(animateRef);
        dropRef(physicsRef);
        dropRef(triggerEnterRef);
        dropRef(triggerExitRef);
        return -1;
    }
    if (!ok) {
        // Terminal on purpose. activateScripts() keeps coming back for anything not marked ready, so leaving this one
        // pending re-ran a _on_ready that had already thrown - every frame, recreating entities each time. The
        // traceback above already names the script file, so nothing further is printed here.
        ls->ready = true;
        dropRef(instRef);
        dropRef(paramsRef);
        dropRef(onReadyRef);
        dropRef(animateRef);
        dropRef(physicsRef);
        dropRef(triggerEnterRef);
        dropRef(triggerExitRef);
        ls->inst = ls->params = ls->onReady = ls->animate = ls->physics = -1;
        ls->triggerEnter = ls->triggerExit = -1;
        return -1;
    }
    syncVars(w().reg, false);
    ls->onReady = onReadyRef;
    ls->animate = animateRef;
    ls->physics = physicsRef;
    ls->triggerEnter = triggerEnterRef;
    ls->triggerExit = triggerExitRef;
    ls->ready = true;
    return instRef;
}

void SceneScript::activateScripts() {
    if (!L)
        return;
    ScriptTimeScope timer(w().scriptMs, &ScriptMs::ready);
    for (;;) {
        std::vector<entt::entity> pending;
        for (auto [e, ls] : w().reg.view<LuaScript>().each())
            if (!ls.ready)
                pending.push_back(e);
        if (pending.empty())
            break;
        for (auto e : pending)
            activateOne(e);
    }
}

/// script-vars | a script's top-level non-locals are its vars (a `local` stays private); they are mirrored into typed C++ maps every frame — pulled after every hook pass, pushed back before — and are bindable through `name.LuaScript.var` URLs; numbers map to float, booleans and strings stay typed, and flat 3/4-number tables become vec3/quat slots. Nested tables are data, not vars: they are never walked (keep them local).
static void pullValue(lua_State* L, int idx, const std::string& key, LuaScript& ls) {
    if (lua_isnumber(L, idx)) {
        ls.varsF[key] = (float)lua_tonumber(L, idx);
        return;
    }
    if (lua_isboolean(L, idx)) {
        ls.varsB[key] = lua_toboolean(L, idx);
        return;
    }
    if (lua_isstring(L, idx)) {
        ls.varsS[key] = lua_tostring(L, idx);
        return;
    }
    if (!lua_istable(L, idx))
        return;
    // flat number arrays only (vec3/quat): probing by index keeps sync off table walks entirely
    const int len = (int)lua_rawlen(L, idx);
    if (len != 3 && len != 4)
        return;
    float vals[4]{};
    for (int i = 0; i < len; ++i) {
        lua_geti(L, idx, i + 1);
        const bool num = lua_isnumber(L, -1);
        vals[i] = (float)lua_tonumber(L, -1);
        lua_pop(L, 1);
        if (!num)
            return;
    }
    if (len == 3)
        ls.varsV3[key] = V3(vals[0], vals[1], vals[2]);
    else
        ls.varsQ[key] = Quat(vals[0], vals[1], vals[2], vals[3]);
}

static void setDotted(lua_State* L, int baseIdx, const std::string& key, int valAbs) {
    // relative cur goes stale once key/value are pushed: pin absolute indexes before pushing
    int cur = baseIdx;
    int pushed = 0;
    size_t start = 0;
    for (;;) {
        const size_t dot = key.find('.', start);
        const bool last = dot == std::string::npos;
        const std::string seg = key.substr(start, last ? std::string::npos : dot - start);
        if (last) {
            const int tAbs = lua_absindex(L, cur);
            lua_pushstring(L, seg.c_str());
            lua_pushvalue(L, valAbs);
            lua_settable(L, tAbs);
            break;
        }
        lua_getfield(L, cur, seg.c_str());
        if (!lua_istable(L, -1)) {
            const int pAbs = lua_absindex(L, cur);
            lua_pop(L, 1);
            lua_newtable(L);
            lua_pushstring(L, seg.c_str());
            lua_settable(L, pAbs);
            lua_getfield(L, pAbs, seg.c_str());
        }
        ++pushed;
        cur = -1;
        start = dot + 1;
    }
    for (int i = 0; i < pushed; ++i)
        lua_pop(L, 1);
}

// pull never erases mirror entries (keeps bound UrlRef slots stable)
void SceneScript::syncVars(entt::registry& reg, bool pushToLua) {
    if (!L)
        return;
    for (auto [e, ls] : reg.view<LuaScript>().each()) {
        if (ls.mod <= 0)
            continue;
        lua_rawgeti(L, LUA_REGISTRYINDEX, ls.mod);
        const int varsAbs = lua_gettop(L);
        {
            if (pushToLua) {
                for (const auto& [k, v] : ls.varsF) {
                    lua_pushnumber(L, v);
                    setDotted(L, varsAbs, k, lua_gettop(L));
                    lua_pop(L, 1);
                }
                for (const auto& [k, v] : ls.varsB) {
                    lua_pushboolean(L, v);
                    setDotted(L, varsAbs, k, lua_gettop(L));
                    lua_pop(L, 1);
                }
                for (const auto& [k, v] : ls.varsS) {
                    lua_pushstring(L, v.c_str());
                    setDotted(L, varsAbs, k, lua_gettop(L));
                    lua_pop(L, 1);
                }
                for (const auto& [k, v] : ls.varsV3) {
                    LuaTable t(L, 3, 0);
                    t.appendNum(v.x);
                    t.appendNum(v.y);
                    t.appendNum(v.z);
                    setDotted(L, varsAbs, k, t.idx);
                    lua_pop(L, 1);
                }
                for (const auto& [k, v] : ls.varsQ) {
                    LuaTable t(L, 4, 0);
                    t.appendNum(v.x);
                    t.appendNum(v.y);
                    t.appendNum(v.z);
                    t.appendNum(v.w);
                    setDotted(L, varsAbs, k, t.idx);
                    lua_pop(L, 1);
                }
            } else {
                lua_pushnil(L);
                while (lua_next(L, varsAbs) != 0) {
                    if (const char* k = lua_tostring(L, -2))
                        if (std::strcmp(k, "_G") != 0)  // never walk the global environment
                            pullValue(L, -1, k, ls);
                    lua_pop(L, 1);
                }
            }
        }
        lua_pop(L, 1);
    }
}

void SceneScript::stepHook(float dt, int LuaScript::* hook) {
    struct Call {
        entt::entity e;
        int fn;
        int inst;
    };
    std::vector<Call> calls;
    for (auto [e, ls] : w().reg.view<LuaScript>().each())
        if (ls.ready && ls.*hook > 0)
            calls.push_back({e, ls.*hook, ls.inst});
    for (auto& c : calls) {
        if (callHook(c.fn, c.inst, dt))
            continue;
        if (auto* ls = w().reg.try_get<LuaScript>(c.e)) {
            dropRef(ls->*hook);
            ls->*hook = -1;
        }
    }
}

void SceneScript::animateAll(float dt) {
    if (!L)
        return;
    ScriptTimeScope timer(w().scriptMs, &ScriptMs::animate);
    m_time += dt;
    syncVars(w().reg, true);
    stepHook(dt, &LuaScript::animate);
    syncVars(w().reg, false);
}

void SceneScript::physicsAll(float dt) {
    if (!L)
        return;
    ScriptTimeScope timer(w().scriptMs, &ScriptMs::physics);
    syncVars(w().reg, true);
    stepHook(dt, &LuaScript::physics);
    syncVars(w().reg, false);
}

void SceneScript::shutdown() {
    if (!L)
        return;
    for (int ref : m_refs)
        luaL_unref(L, LUA_REGISTRYINDEX, ref);
    m_refs.clear();
    m_failed.clear();
    m_modules.clear();
    lua_close(L);
    L = nullptr;
    m_w = nullptr;
}

int SceneScript::newRef(lua_State* L, int idx) {
    lua_pushvalue(L, idx);
    const int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    m_refs.push_back(ref);
    return ref;
}

void SceneScript::dropRef(int ref) {
    luaL_unref(L, LUA_REGISTRYINDEX, ref);
    m_refs.erase(std::ranges::remove(m_refs, ref).begin(), m_refs.end());
}

void SceneScript::reportError(const char* what) {
    luaL_traceback(L, L, lua_tostring(L, -1), 1);
    const char* tb = lua_tostring(L, -1);
    std::fprintf(stderr, "3dsim: script %s: %s\n", what, tb ? tb : "?");
    lua_pop(L, 2);
}

// Reports a hook error once and silences that hook. Re-running a hook that threw is never useful: a _on_ready that
// failed partway through went on recreating the entities it could not finish building every frame, which hung the app
// with nothing but the first traceback to show for it. The message stays on screen as the only diagnosis.
bool SceneScript::noteFailure(int fnRef, const char* what) {
    m_failed.push_back(fnRef);
    reportError(what);
    std::fprintf(stderr, "3dsim: script %s is disabled after this error\n", what);
    return true;
}
