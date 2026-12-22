#pragma once

#include "core/math.hpp"
#include <cstdint>
#include <vector>

enum class InstanceCullResult : uint8_t { Outside, Partial, Inside };

struct InstanceBVH {
    struct Node {
        uint32_t first = 0;
        uint32_t count = 0;
        V3 center{};
        float radius = 0.0f;
        int32_t left = -1;
        int32_t right = -1;

        bool leaf() const { return left < 0; }
    };

    std::vector<Node> nodes;
    std::vector<uint32_t> order;

    // Leaf budget bounds traversal and draw overhead; internal nodes provide coarser culling.
    void build(const std::vector<V3>& centers, const std::vector<float>& radii, uint32_t targetLeaves = 64);

    template <typename Cull, typename Emit>
    void visit(Cull&& cull, Emit&& emit) const {
        if (!nodes.empty())
            visitNode(0, cull, emit);
    }

private:
    uint32_t buildNode(uint32_t first, uint32_t count, const std::vector<V3>& centers,
                       const std::vector<float>& radii, uint32_t leafSize);

    template <typename Cull, typename Emit>
    void visitNode(uint32_t index, Cull& cull, Emit& emit) const {
        const Node& node = nodes[index];
        const InstanceCullResult result = cull(node.center, node.radius);
        if (result == InstanceCullResult::Outside)
            return;
        if (result == InstanceCullResult::Inside || node.leaf()) {
            emit(node.first, node.count);
            return;
        }
        visitNode((uint32_t)node.left, cull, emit);
        visitNode((uint32_t)node.right, cull, emit);
    }
};
