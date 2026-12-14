#pragma once
#include "core/mesh.hpp"
#include "core/math.hpp"
#include <vector>

struct DecompParams {
    int maxHulls = -1;
    int maxVertsPerHull = 256;
    float threshold = 0.05f;
};

// Decompose a triangle mesh into convex parts (CoACD, SIGGRAPH'22). Returns each part's vertices as a flat
// xyz-triple array in the mesh's local space (ready to feed a ConvexHullShape). Input is welded and cleaned
// first, because baked game meshes duplicate their vertices per face. What still cannot be decomposed: anything
// that is not a closed shell - single-sided architecture, open bags, planes - since CoACD demands a watertight,
// self-intersection-free surface and the voxelising repair pass is not linked into this build. On degenerate
// input, small meshes (<= maxVertsPerHull verts) fall back to a single hull of all vertices; large ones return
// empty instead (a full-mesh hull is unusable in Jolt). Also returns empty with no usable geometry (< 4 verts).
std::vector<std::vector<float>> convexDecompose(const Mesh& mesh, const DecompParams& p);
