#include "vk/instance_bvh.hpp"

#include <cstdio>
#include <utility>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const char* message) {
    if (condition)
        return;
    std::fprintf(stderr, "FAIL: %s\n", message);
    ++failures;
}

using Range = std::pair<uint32_t, uint32_t>;

} // namespace

int main() {
    InstanceBVH empty;
    empty.build({}, {});
    check(empty.nodes.empty() && empty.order.empty(), "empty build");

    std::vector<V3> centers;
    for (uint32_t i = 0; i < 8; ++i)
        centers.push_back(i < 4 ? V3(-100.0f - (float)i, 0.0f, 0.0f) : V3(100.0f + (float)i, 0.0f, 0.0f));
    const std::vector<float> radii(centers.size(), 0.5f);
    InstanceBVH bvh;
    bvh.build(centers, radii, 8);
    check(bvh.order.size() == centers.size(), "order size");
    check(bvh.nodes.size() > 1, "tree has internal nodes");

    std::vector<bool> seen(centers.size(), false);
    for (uint32_t index : bvh.order) {
        check(index < centers.size() && !seen[index], "order is a permutation");
        if (index < seen.size())
            seen[index] = true;
    }

    for (const auto& node : bvh.nodes) {
        check(node.first + node.count <= centers.size(), "node range is valid");
        for (uint32_t i = node.first; i < node.first + node.count; ++i) {
            const uint32_t instance = bvh.order[i];
            const float distance = glm::length(node.center - centers[instance]);
            check(distance + radii[instance] <= node.radius + 1e-3f, "node encloses every instance");
        }
        if (!node.leaf()) {
            check(node.left >= 0 && node.right >= 0, "internal node has two children");
            const auto& left = bvh.nodes[node.left];
            const auto& right = bvh.nodes[node.right];
            check(left.first == node.first && right.first == node.first + left.count &&
                      left.count + right.count == node.count,
                  "children preserve contiguous ranges");
        }
    }

    std::vector<Range> ranges;
    auto emit = [&](uint32_t first, uint32_t count) { ranges.emplace_back(first, count); };
    bvh.visit([](const V3&, float) { return InstanceCullResult::Inside; }, emit);
    check(ranges.size() == 1 && ranges[0] == Range(0, centers.size()), "inside root is one draw range");

    ranges.clear();
    bvh.visit([](const V3&, float) { return InstanceCullResult::Outside; }, emit);
    check(ranges.empty(), "outside root emits nothing");

    ranges.clear();
    bvh.visit([](const V3&, float) { return InstanceCullResult::Partial; }, emit);
    check(ranges.size() == centers.size(), "partial traversal reaches individual leaves");
    for (uint32_t i = 0; i < ranges.size(); ++i)
        check(ranges[i] == Range(i, 1), "leaf ranges are ordered and contiguous");

    ranges.clear();
    bvh.visit(
        [](const V3& center, float radius) {
            if (center.x - radius > 0.0f)
                return InstanceCullResult::Outside;
            if (center.x + radius < 0.0f)
                return InstanceCullResult::Inside;
            return InstanceCullResult::Partial;
        },
        emit);
    uint32_t visibleCount = 0;
    for (const auto& [first, count] : ranges) {
        visibleCount += count;
        for (uint32_t i = first; i < first + count; ++i)
            check(centers[bvh.order[i]].x < 0.0f, "outside cluster is culled");
    }
    check(visibleCount == 4, "only the visible cluster is emitted");

    std::printf(failures ? "FAIL\n" : "PASS\n");
    return failures == 0 ? 0 : 1;
}
