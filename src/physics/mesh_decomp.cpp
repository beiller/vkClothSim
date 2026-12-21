#include "physics/mesh_decomp.hpp"

#define ENABLE_VHACD_IMPLEMENTATION 1
#include "VHACD.h"
#include <algorithm>
#include <cstdio>
#include <memory>
#include <thread>

namespace {

struct VhacdDeleter {
    void operator()(VHACD::IVHACD* instance) const {
        if (instance) {
            instance->Clean();
            instance->Release();
        }
    }
};

using VhacdPtr = std::unique_ptr<VHACD::IVHACD, VhacdDeleter>;

bool validMesh(const Mesh& mesh, int& vertexCount, int& triangleCount) {
    if (mesh.pos.size() % 3 != 0 || mesh.indices.size() % 3 != 0)
        return false;
    vertexCount = (int)(mesh.pos.size() / 3);
    triangleCount = (int)(mesh.indices.size() / 3);
    if (vertexCount < 4 || triangleCount == 0)
        return false;
    if (!std::ranges::all_of(mesh.indices, [&](uint32_t index) { return index < (uint32_t)vertexCount; }))
        return false;
    return true;
}

} // namespace

std::vector<std::vector<float>> convexDecompose(const Mesh& mesh, const DecompParams& p) {
    int vertexCount = 0, triangleCount = 0;
    if (!validMesh(mesh, vertexCount, triangleCount))
        return {};

    const auto fallback = [&] -> std::vector<std::vector<float>> {
        if (vertexCount > p.maxVertsPerHull)
            return {};
        return {mesh.pos};
    };

    VHACD::IVHACD::Parameters params;
    if (p.maxHulls > 0)
        params.m_maxConvexHulls = (uint32_t)p.maxHulls;
    params.m_maxNumVerticesPerCH = (uint32_t)std::max(p.maxVertsPerHull, 1);
    params.m_minimumVolumePercentErrorAllowed = std::clamp(p.threshold * 100.0f, 0.001f, 10.0f);
    params.m_resolution = std::clamp(p.resolution, 10000u, 10000000u);
    params.m_maxRecursionDepth = std::clamp(p.maxRecursionDepth, 2u, 64u);
    params.m_minEdgeLength = std::clamp(p.minEdgeLength, 1u, 32u);
    params.m_shrinkWrap = p.shrinkWrap;
    switch (p.fillMode) {
    case DecompFillMode::Flood:
        params.m_fillMode = VHACD::FillMode::FLOOD_FILL;
        break;
    case DecompFillMode::Raycast:
        params.m_fillMode = VHACD::FillMode::RAYCAST_FILL;
        break;
    case DecompFillMode::Surface:
        params.m_fillMode = VHACD::FillMode::SURFACE_ONLY;
        break;
    }
    params.m_asyncACD = false;

    VhacdPtr instance(VHACD::CreateVHACD());
    if (!instance)
        return fallback();

    try {
        if (!instance->Compute(mesh.pos.data(), (uint32_t)vertexCount, mesh.indices.data(), (uint32_t)triangleCount,
                               params)) {
            std::fprintf(stderr, "3dsim: convex_decompose: VHACD could not start decomposition\n");
            return fallback();
        }
        while (!instance->IsReady())
            std::this_thread::yield();

        std::vector<std::vector<float>> out;
        const uint32_t hullCount = instance->GetNConvexHulls();
        out.reserve(hullCount);
        for (uint32_t i = 0; i < hullCount; ++i) {
            VHACD::IVHACD::ConvexHull hull;
            if (!instance->GetConvexHull(i, hull) || hull.m_points.size() < 4)
                continue;
            std::vector<float> points;
            points.reserve(hull.m_points.size() * 3);
            for (const auto& v : hull.m_points)
                points.insert(points.end(), {(float)v.mX, (float)v.mY, (float)v.mZ});
            out.push_back(std::move(points));
        }
        if (!out.empty())
            return out;
        std::fprintf(stderr, "3dsim: convex_decompose: VHACD produced no hulls\n");
    } catch (const std::exception& e) {
        std::fprintf(stderr, "3dsim: convex_decompose: VHACD failed: %s\n", e.what());
    }
    return fallback();
}
