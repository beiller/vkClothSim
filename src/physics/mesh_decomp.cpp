#include "physics/mesh_decomp.hpp"

#include "coacd.h"
#include <array>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

struct CoutGuard {
    std::streambuf* old;
    CoutGuard() : old(std::cout.rdbuf(nullptr)) {}
    ~CoutGuard() { std::cout.rdbuf(old); }
};

namespace {

// Quantized position, the key for welding seam duplicates together.
struct QKey {
    int64_t x = 0, y = 0, z = 0;
    bool operator==(const QKey& o) const = default;
};
struct QHash {
    size_t operator()(const QKey& k) const {
        const uint64_t h1 = (uint64_t)k.x * 0x9E3779B97F4A7C15ull;
        const uint64_t h2 = (uint64_t)k.y * 0xC2B2AE3D27D4EB4Full;
        const uint64_t h3 = (uint64_t)k.z * 0x165667B19E3779F9ull;
        return (size_t)(h1 ^ (h2 >> 29) ^ (h3 >> 58));
    }
};

struct Clean {
    std::vector<std::array<double, 3>> verts;
    std::vector<std::array<int, 3>> tris;
};

// Baked game meshes duplicate every vertex per face (UV and normal seams), so the edge adjacency CoACD walks is
// split across coincident vertices and it rejects the mesh as non-manifold; exports also carry degenerate and
// exactly duplicated faces. CoACD's own repair pass is a CGAL voxelisation this build does not link
// (WITH_3RD_PARTY_LIBS=0 makes it throw instead), so clean the input here: weld positions on a tolerance grid
// scaled to the mesh's own extent, then drop faces that came out degenerate or that repeat a directed edge.
Clean weldAndClean(const Mesh& m) {
    const int nV = (int)(m.pos.size() / 3);
    double lo[3] = {1e30, 1e30, 1e30}, hi[3] = {-1e30, -1e30, -1e30};
    for (int i = 0; i < nV; ++i)
        for (int c = 0; c < 3; ++c) {
            const double v = m.pos[(size_t)i * 3 + c];
            lo[c] = std::min(lo[c], v);
            hi[c] = std::max(hi[c], v);
        }
    double extent = 0.0;
    for (int c = 0; c < 3; ++c)
        extent = std::max(extent, hi[c] - lo[c]);
    const double invTol = 1.0 / std::max(extent * 1e-5, 1e-9); // one hundred-thousandth of the model's size

    Clean out;
    out.verts.reserve(nV);
    std::unordered_map<QKey, int, QHash> weld;
    weld.reserve((size_t)nV * 2);
    std::vector<int> remap((size_t)nV);
    for (int i = 0; i < nV; ++i) {
        const QKey k{llround(m.pos[(size_t)i * 3] * invTol), llround(m.pos[(size_t)i * 3 + 1] * invTol),
                     llround(m.pos[(size_t)i * 3 + 2] * invTol)};
        const auto it = weld.find(k);
        if (it != weld.end()) {
            remap[(size_t)i] = it->second;
            continue;
        }
        remap[(size_t)i] = (int)out.verts.size();
        weld.emplace(k, (int)out.verts.size());
        out.verts.push_back({m.pos[(size_t)i * 3], m.pos[(size_t)i * 3 + 1], m.pos[(size_t)i * 3 + 2]});
    }

    const int nT = (int)m.indices.size() / 3;
    out.tris.reserve((size_t)nT);
    std::unordered_set<uint64_t> directed;
    directed.reserve((size_t)nT * 6);
    for (int t = 0; t < nT; ++t) {
        const int a = remap[m.indices[(size_t)t * 3]], b = remap[m.indices[(size_t)t * 3 + 1]],
                  c = remap[m.indices[(size_t)t * 3 + 2]];
        if (a == b || b == c || a == c)
            continue; // collapsed by the weld, or authored degenerate
        const uint64_t e[3] = {(uint64_t)a << 32 | (uint32_t)b, (uint64_t)b << 32 | (uint32_t)c,
                               (uint64_t)c << 32 | (uint32_t)a};
        if (directed.count(e[0]) || directed.count(e[1]) || directed.count(e[2]))
            continue; // repeated directed edge: doubled face or a winding conflict CoACD rejects outright
        directed.insert(e[0]);
        directed.insert(e[1]);
        directed.insert(e[2]);
        out.tris.push_back({a, b, c});
    }
    return out;
}

} // namespace

std::vector<std::vector<float>> convexDecompose(const Mesh& mesh, const DecompParams& p) {
    const int nV = (int)(mesh.pos.size() / 3);
    const int nT = (int)mesh.indices.size() / 3;
    if (nV < 4 || mesh.indices.empty())
        return {};

    Clean clean = weldAndClean(mesh);
    coacd::Mesh cm;
    cm.vertices = std::move(clean.verts);
    cm.indices = std::move(clean.tris);

    const auto toHulls = [](const std::vector<coacd::Mesh>& parts) {
        std::vector<std::vector<float>> out;
        out.reserve(parts.size());
        for (const auto& part : parts) {
            std::vector<float> pts;
            pts.reserve(part.vertices.size() * 3);
            for (const auto& v : part.vertices)
                pts.insert(pts.end(), {(float)v[0], (float)v[1], (float)v[2]});
            out.push_back(std::move(pts));
        }
        return out;
    };

    CoutGuard guard;
    const int nW = (int)cm.vertices.size(), nWT = (int)cm.indices.size();
    try {
        // Search effort is deliberately modest: CoACD's own defaults (2000 samples, 150 MCTS iterations) spend
        // about 25 s on a 4k-vert rock, which is unaffordable at load time. These settings reach the same hull
        // counts in roughly a third of that. maxHulls and threshold remain the quality knobs.
        auto parts = coacd::CoACD(cm, p.threshold, p.maxHulls, "auto", 50, 512, 12, 25, 3, false, true, false,
                                  p.maxVertsPerHull, false, 0.01, "ch", 0, false);
        if (!parts.empty())
            return toHulls(parts);
        std::fprintf(stderr, "3dsim: convex_decompose: no parts from %d tris (welded %d/%d verts/tris)\n", nT, nW, nWT);
    } catch (const std::exception& e) {
        // CoACD wants a watertight, self-intersection-free shell; single-sided baked architecture (wall planes
        // with no thickness) can never satisfy that without the voxelising preprocess this build does not link
        std::fprintf(stderr, "3dsim: convex_decompose: rejected %d tris (welded to %d verts / %d tris): %s\n", nT, nW,
                     nWT, e.what());
    }

    if (nV > p.maxVertsPerHull)
        return {};
    return {mesh.pos};
}
