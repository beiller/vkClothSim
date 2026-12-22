#pragma once
#include "components.hpp"
#include "json.hpp"
#include "math.hpp"
#include "mesh.hpp"
#include <cstdint>
#include <entt/entt.hpp>
#include <map>
#include <string>
#include <utility>
#include <vector>

struct lua_State;
struct Engine;

class SceneScript {
public:
    SceneScript() = default;
    ~SceneScript() { shutdown(); }
    SceneScript(const SceneScript&) = delete;
    SceneScript& operator=(const SceneScript&) = delete;

    void init(Engine& w);
    void watch(entt::registry& reg);
    void shutdown();

    void activateScripts();
    int activateOne(entt::entity e);
    void animateAll(float dt);
    void physicsAll(float dt);
    // dispatch sensor enter/exit events to the trigger entities' scripts (_on_trigger_enter/exit)
    void triggerEvents(const std::vector<TriggerEvent>& evs);
    float time() const { return m_time; }
    uint64_t epoch() const { return m_epoch; }
    bool legacyEntities() const { return m_legacyEntities; }

    bool loadMeshStdlib(std::string& err);
    void loadTestStdlib();
    void buildUi(const nlohmann::json& spec);
    void callUrl(const std::string& url, entt::entity arg);
    void destroyScript(int inst, int params, int onReady, int animate, int physics, int triggerEnter, int triggerExit);
    int includeModule(const std::string& relPath, std::string& err);
    static bool varStr(const entt::registry& reg, const std::string& url, std::string& out, std::string& err);
    static bool varStrForEntity(const entt::registry& reg, entt::entity scriptEntity, const std::string& path,
                                std::string& out, std::string& err);
    bool setVarStr(const entt::registry& reg, const std::string& url, const std::string& val, std::string& err);
    bool setVarValue(const entt::registry& reg, const std::string& url, int idx, std::string& err);
    bool setVarValueForEntity(const entt::registry& reg, entt::entity scriptEntity, const std::string& path, int idx,
                              std::string& err);

    static SceneScript* sSelf(lua_State* L);
    Engine& w() const { return *m_w; }
    int newRef(lua_State* L, int idx);
    void dropRef(int ref);
    void reportError(const char* what);
    bool noteFailure(int fnRef, const char* what);

private:
    bool callOnReady(int fnRef, int instRef);
    bool callHook(int fnRef, int instRef, float dt);
    bool callTrigger(int fnRef, int instRef, entt::entity other);
    void stepHook(float dt, int LuaScript::* hook);
    void syncVars(entt::registry& reg, bool pushToLua);
    void onScriptDestroy(entt::registry& reg, entt::entity e);
    static Mesh readGeom(lua_State* L, int idx, std::string& err);

    Engine* m_w = nullptr;
    lua_State* L = nullptr;
    std::vector<int> m_refs;
    std::vector<int> m_failed; // hook fnRefs that threw: one error silences the hook for good
    std::map<std::string, int> m_modules;
    int m_globalsRef = -1;
    float m_time = 0.0f;
    uint64_t m_epoch = 0;
    bool m_legacyEntities = false;
};

void luaRegisterEntity(lua_State* L, SceneScript* host);
void luaRegisterMath(lua_State* L, SceneScript* host);
void luaRegisterFitTable(lua_State* L, SceneScript* host);
void luaRegisterComponents(lua_State* L, SceneScript* host);
void luaRegisterScene(lua_State* L, SceneScript* host);
void luaRegisterUi(lua_State* L, SceneScript* host);
void luaRegisterEngineTable(lua_State* L, SceneScript* host);
void luaRegisterGraphicsTable(lua_State* L, SceneScript* host);
void luaRegisterPhysicsTable(lua_State* L, SceneScript* host);
void luaRegisterAnimationTable(lua_State* L, SceneScript* host);
void luaRegisterSoftTable(lua_State* L, SceneScript* host);
void luaRegisterInputTable(lua_State* L, SceneScript* host);
