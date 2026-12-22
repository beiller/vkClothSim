#include "vk/instance_bvh.hpp"

#include <algorithm>
#include <cassert>
#include <numeric>

namespace {

uint32_t quantizeCoordinate(float value, float low, float extent) {
    if (extent <= 1e-6f)
        return 0;
    const float t = std::clamp((value - low) / extent, 0.0f, 1.0f);
    return (uint32_t)(t * 1023.0f);
}

uint64_t mortonCode(uint32_t x, uint32_t y, uint32_t z) {
    uint64_t code = 0;
    for (uint32_t bit = 0; bit < 10; ++bit) {
        code |= (uint64_t)((x >> bit) & 1u) << (bit * 3);
        code |= (uint64_t)((y >> bit) & 1u) << (bit * 3 + 1);
        code |= (uint64_t)((z >> bit) & 1u) << (bit * 3 + 2);
    }
    return code;
}

void encloseSphere(V3& center, float& radius, const V3& otherCenter, float otherRadius) {
    const V3 delta = otherCenter - center;
    const float distance = glm::length(delta);
    if (radius >= distance + otherRadius)
        return;
    if (otherRadius >= distance + radius) {
        center = otherCenter;
        radius = otherRadius;
        return;
    }
    const float enclosedRadius = (distance + radius + otherRadius) * 0.5f;
    center += delta * ((enclosedRadius - radius) / distance);
    radius = enclosedRadius;
}

} // namespace

void InstanceBVH::build(const std::vector<V3>& centers, const std::vector<float>& radii, uint32_t targetLeaves) {
    nodes.clear();
    order.clear();
    const auto n = (uint32_t)centers.size();
    if (n == 0)
        return;
    assert(radii.size() == centers.size());

    V3 lo = centers[0], hi = lo;
    for (uint32_t i = 1; i < n; ++i) {
        lo = glm::min(lo, centers[i]);
        hi = glm::max(hi, centers[i]);
    }
    const V3 extent = hi - lo;
    std::vector<uint64_t> keys(n);
    order.resize(n);
    std::iota(order.begin(), order.end(), 0u);
    for (uint32_t i = 0; i < n; ++i) {
        const V3& center = centers[i];
        keys[i] = mortonCode(quantizeCoordinate(center.x, lo.x, extent.x),
                             quantizeCoordinate(center.y, lo.y, extent.y),
                             quantizeCoordinate(center.z, lo.z, extent.z));
    }
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
        if (keys[a] != keys[b])
            return keys[a] < keys[b];
        return a < b;
    });

    const uint32_t leafBudget = std::max(1u, targetLeaves);
    const uint32_t leafSize = std::max(1u, (n + leafBudget - 1) / leafBudget);
    nodes.reserve(2 * std::min(n, leafBudget));
    buildNode(0, n, centers, radii, leafSize);
}

uint32_t InstanceBVH::buildNode(uint32_t first, uint32_t count, const std::vector<V3>& centers,
                                const std::vector<float>& radii, uint32_t leafSize) {
    const uint32_t index = (uint32_t)nodes.size();
    nodes.emplace_back();
    nodes[index].first = first;
    nodes[index].count = count;

    const uint32_t firstInstance = order[first];
    V3 center = centers[firstInstance];
    float radius = radii[firstInstance];
    for (uint32_t i = first + 1; i < first + count; ++i) {
        const uint32_t instance = order[i];
        encloseSphere(center, radius, centers[instance], radii[instance]);
    }
    nodes[index].center = center;
    nodes[index].radius = radius;
    if (count <= leafSize)
        return index;

    const uint32_t leftCount = count / 2;
    const uint32_t left = buildNode(first, leftCount, centers, radii, leafSize);
    const uint32_t right = buildNode(first + leftCount, count - leftCount, centers, radii, leafSize);
    nodes[index].left = (int32_t)left;
    nodes[index].right = (int32_t)right;
    return index;
}
