#pragma once
#include "components.hpp"

inline entt::entity findNamedEntity(const entt::registry& reg, const std::string& name) {
    for (auto [e, n] : reg.view<Name>().each())
        if (n.id == name)
            return e;
    return entt::null;
}

inline bool worldTransformChecked(const entt::registry& reg, entt::entity e, Transform& out) {
    Transform acc{};
    bool have = false;
    size_t steps = 0;
    const size_t maxSteps = reg.storage<entt::entity>()->size();
    while (e != entt::null) {
        if (++steps > maxSteps || !reg.valid(e))
            return false;
        const auto* t = reg.try_get<Transform>(e);
        if (!t)
            return false;
        acc = have ? transformCompose(*t, acc) : *t;
        have = true;
        const auto* p = reg.try_get<Parent>(e);
        e = p ? p->e : entt::null;
    }
    if (!have)
        return false;
    out = acc;
    return true;
}

inline Transform worldTransform(const entt::registry& reg, entt::entity e) {
    Transform out{};
    worldTransformChecked(reg, e, out);
    return out;
}
