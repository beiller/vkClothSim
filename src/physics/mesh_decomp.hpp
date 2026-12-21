#pragma once
#include "core/mesh.hpp"
#include "core/math.hpp"
#include <cstdint>
#include <vector>

enum class DecompFillMode : uint8_t { Flood, Raycast, Surface };

struct DecompParams {
    int maxHulls = -1;
    int maxVertsPerHull = 256;
    float threshold = 0.05f;
    uint32_t resolution = 100000;
    DecompFillMode fillMode = DecompFillMode::Flood;
    bool shrinkWrap = true;
    uint32_t maxRecursionDepth = 10;
    uint32_t minEdgeLength = 2;
};

// Decompose a triangle mesh into convex parts with VHACD. Returns each part's vertices as a flat xyz-triple
// array in the mesh's local space, ready for ConvexHullShape. Input goes directly to VHACD without welding or
// manifold rejection. `threshold` is a normalized volume-error fraction mapped to VHACD's percentage
// parameter. Small degenerate meshes fall back to one hull of all vertices; large ones return empty instead.
std::vector<std::vector<float>> convexDecompose(const Mesh& mesh, const DecompParams& p);
