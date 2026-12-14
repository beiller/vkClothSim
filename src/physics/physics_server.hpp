#pragma once
#include <entt/entt.hpp>
#include <functional>

#include "physics/rigid.hpp"

class PhysicsServer {
public:
    RigidScene& scene() { return m_scene; }
    void init();
    void setPhysicsHook(std::function<void(float)> fn) { m_hook = std::move(fn); }
    // sensor enter/exit events, called on the main thread right after each Jolt step
    void setTriggerHook(std::function<void(const std::vector<TriggerEvent>&)> fn) { m_triggerHook = std::move(fn); }
    void update(entt::registry& reg, float dt);
    // Per-frame render-rate pose: lerp(prevTick, currTick, alpha) into dynamic bodies' Transforms.
    void interpolatePoses(entt::registry& reg, float alpha) { m_scene.interpolateInto(reg, alpha); }
    RayHit raycast(const V3& origin, const V3& dir, float maxDist,
                   const std::vector<entt::entity>& excludes = {}, int layer = -1) const;
    // Swept-convex / overlap queries against solid bodies (see RigidScene for semantics). Non-const: they build and
    // cache the Jolt shape of the queried shape entity.
    std::vector<ShapeCastHit> shapeCast(entt::registry& reg, entt::entity shapeEnt, const V3& from, const V3& dir,
                                        float dist, const std::vector<entt::entity>& excludes = {}, int layer = -1) {
        return m_scene.shapeCast(reg, shapeEnt, from, dir, dist, excludes, layer);
    }
    std::vector<PenetrationHit> penetrate(entt::registry& reg, entt::entity shapeEnt, const V3& pos,
                                         const std::vector<entt::entity>& excludes = {}, int layer = -1) {
        return m_scene.penetrate(reg, shapeEnt, pos, excludes, layer);
    }
    Transform pose(entt::entity e) const { return m_scene.pose(e); }
    entt::entity entityFor(JPH::BodyID id) const { return m_scene.entityFor(id); }
    void reset() { m_scene.reset(); }
    void watch(entt::registry& reg) { m_scene.watch(reg); }
    float takeJoltMs() {
        const float t = m_joltMs;
        m_joltMs = 0.0f;
        return t;
    }

private:
    RigidScene m_scene;
    std::function<void(float)> m_hook;
    std::function<void(const std::vector<TriggerEvent>&)> m_triggerHook;
    float m_joltMs = 0.0f;
};
