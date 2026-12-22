#pragma once
#include "reflect.hpp"
#include <entt/entt.hpp>
#include <string>
#include <vector>

struct UrlRef {
    const FieldDesc* field = nullptr;
    void* base = nullptr;
};

// "name.Component.field" resolution; entity names may contain dots (the last two dot
// segments are Component.field). Global settings use the full form too, e.g.
// "settings.RenderSettings.exposure". "name.LuaScript.var" resolves to a slot in the
// script's vars mirror (synced by the script host): numbers as float, booleans, 3/4-number
// tables as vec3/quat (subvars like "pos.x" are member views), entity handles as refs; string vars go through
// scene.get/scene.set instead. Direct entity targets use "@full-id.Component.field".
// Results are cached per URL: the entity/component liveness is re-checked on every hit and
// the base pointer is derived from it, so dead targets self-heal. Call urlInvalidateAll()
// when names change (Name writes) or the registry is cleared; .LuaScript. targets are never
// cached (map-backed, no stable pointer).
bool resolveUrl(const entt::registry& reg, const std::string& url, UrlRef& out, std::string& err);
void urlInvalidateAll();
bool resolveEntityField(const entt::registry& reg, entt::entity ent, const std::string& field, const std::string& label,
                        UrlRef& out, std::string& err);
bool sceneSet(const entt::registry& reg, const std::string& url, const float* vals, int n, std::string& err);
bool sceneGet(const entt::registry& reg, const std::string& url, float* vals, int maxN, int& n, std::string& err);
bool sceneSetEnt(const entt::registry& reg, entt::entity ent, const std::string& field, const float* vals, int n,
                 std::string& err);
bool sceneGetEnt(const entt::registry& reg, entt::entity ent, const std::string& field, float* vals, int maxN, int& n,
                 std::string& err);
bool sceneSetRef(const entt::registry& reg, const std::string& url, entt::entity value, std::string& err);
bool sceneGetRef(const entt::registry& reg, const std::string& url, entt::entity& out, std::string& err);
bool sceneSetEntRef(const entt::registry& reg, entt::entity ent, const std::string& field, entt::entity value,
                    std::string& err);
bool sceneGetEntRef(const entt::registry& reg, entt::entity ent, const std::string& field, entt::entity& out,
                    std::string& err);
