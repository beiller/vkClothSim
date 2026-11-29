#include "collision_shape_solver.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <vector>

using namespace css;

namespace {

int gFailures = 0;

void Check(bool pass, const char* name, float value, float limit) {
    if (!pass)
        ++gFailures;
    std::printf("  %-26s %s  value %9.4f  limit %9.4f\n", name, pass ? "PASS" : "FAIL", value, limit);
}

float AxisAngleDeg(Vec3 a, Vec3 b) {
    const float d = std::fabs(Dot(Normalize(a), Normalize(b)));
    return std::acos(std::min(1.0f, d)) * 57.2957795131f;
}

// the solver may return either sign of the axis; expected values mirror accordingly
bool AxisFlipped(const Vec3& fitAxis, const Vec3& gtAxis) { return Dot(fitAxis, gtAxis) < 0.f; }

void MakePerpendicularFrame(Vec3 axis, Vec3& outU, Vec3& outV) {
    const Vec3 ref = std::fabs(axis.z) < 0.9f ? Vec3{0.f, 0.f, 1.f} : Vec3{1.f, 0.f, 0.f};
    outU = Normalize(Cross(axis, ref));
    outV = Cross(axis, outU);
}

// samples the surface of revolution: p = axis * s + (u * cos + v * sin) * radiusOf(s)
std::vector<float> MakeMesh(const std::function<float(float)>& radiusOf, float sMin, float sMax, const Vec3& axis, int sSteps, int thetaSteps, float noise, std::mt19937& rnd) {
    Vec3 u, v;
    MakePerpendicularFrame(axis, u, v);
    std::vector<float> data;
    std::normal_distribution<float> noiseDist(0.f, noise);
    const auto jitter = [&]() { return Vec3{noiseDist(rnd), noiseDist(rnd), noiseDist(rnd)}; };
    for (int a = 0; a < sSteps; ++a) {
        const float s = sMin + (sMax - sMin) * (float)a / (float)(sSteps - 1);
        const float r = radiusOf(s);
        for (int b = 0; b < thetaSteps; ++b) {
            const float th = 6.28318530718f * (float)b / (float)thetaSteps;
            const Vec3 p = axis * s + u * (r * std::cos(th)) + v * (r * std::sin(th)) + jitter();
            data.push_back(p.x);
            data.push_back(p.y);
            data.push_back(p.z);
        }
    }
    return data;
}

struct MeshWithNormals {
    std::vector<float> pos;
    std::vector<float> nrm;
};

// samples the surface of revolution with the true outward normals (radial direction)
MeshWithNormals MakeMeshWithNormals(const std::function<float(float)>& radiusOf, float sMin, float sMax, const Vec3& axis, int sSteps, int thetaSteps, float noise, std::mt19937& rnd) {
    Vec3 u, v;
    MakePerpendicularFrame(axis, u, v);
    MeshWithNormals mesh;
    std::normal_distribution<float> noiseDist(0.f, noise);
    const auto jitter = [&]() { return Vec3{noiseDist(rnd), noiseDist(rnd), noiseDist(rnd)}; };
    for (int a = 0; a < sSteps; ++a) {
        const float s = sMin + (sMax - sMin) * (float)a / (float)(sSteps - 1);
        const float r = radiusOf(s);
        for (int b = 0; b < thetaSteps; ++b) {
            const float th = 6.28318530718f * (float)b / (float)thetaSteps;
            const Vec3 radial = u * std::cos(th) + v * std::sin(th);
            const Vec3 ideal = axis * s + radial * r;
            const Vec3 p = ideal + jitter();
            mesh.pos.push_back(p.x);
            mesh.pos.push_back(p.y);
            mesh.pos.push_back(p.z);
            const Vec3 n = Normalize(ideal - axis * s);
            mesh.nrm.push_back(n.x);
            mesh.nrm.push_back(n.y);
            mesh.nrm.push_back(n.z);
        }
    }
    return mesh;
}

// a spherical cap (polar angle < maxPhiDeg) around +z at the given center, with the true
// outward normals
MeshWithNormals MakeSphereCap(Vec3 center, float radius, float maxPhiDeg, int phiSteps, int thetaSteps, float noise, std::mt19937& rnd) {
    const Vec3 axis{0.f, 0.f, 1.f};
    Vec3 u, v;
    MakePerpendicularFrame(axis, u, v);
    MeshWithNormals mesh;
    std::normal_distribution<float> noiseDist(0.f, noise);
    const auto jitter = [&]() { return Vec3{noiseDist(rnd), noiseDist(rnd), noiseDist(rnd)}; };
    const float deg2rad = 3.14159265f / 180.f;
    for (int a = 0; a < phiSteps; ++a) {
        const float phi = deg2rad * maxPhiDeg * (float)a / (float)(phiSteps - 1);
        const float r = radius * std::sin(phi);
        const float h = radius * std::cos(phi);
        for (int b = 0; b < thetaSteps; ++b) {
            const float th = 6.28318530718f * (float)b / (float)thetaSteps;
            const Vec3 radial = u * std::cos(th) + v * std::sin(th);
            const Vec3 ideal = center + axis * h + radial * r;
            const Vec3 p = ideal + jitter();
            mesh.pos.push_back(p.x);
            mesh.pos.push_back(p.y);
            mesh.pos.push_back(p.z);
            const Vec3 n = Normalize(ideal - center);
            mesh.nrm.push_back(n.x);
            mesh.nrm.push_back(n.y);
            mesh.nrm.push_back(n.z);
        }
    }
    return mesh;
}

std::function<float(float)> TaperedCapsuleProfile(float r0, float r1, float cylinderLength) {
    return [r0, r1, cylinderLength](float s) {
        if (s < 0.f)
            return std::sqrt(std::max(0.f, r0 * r0 - s * s));
        if (s > cylinderLength)
            return std::sqrt(std::max(0.f, r1 * r1 - (s - cylinderLength) * (s - cylinderLength)));
        return r0 + (r1 - r0) * s / cylinderLength;
    };
}

void RandomAxis(std::mt19937& rnd, Vec3& outAxis) {
    std::normal_distribution<float> g(0.f, 1.f);
    do {
        outAxis = Vec3{g(rnd), g(rnd), g(rnd)};
    } while (Length(outAxis) < 0.1f);
    outAxis = Normalize(outAxis);
}

float MaxProfileRadius(const CapsuleFit& fit) {
    float mx = 0.f;
    for (const Taper& t : fit.tapers)
        mx = std::max(mx, std::max(t.r0, t.r1));
    return mx;
}

void RunFrustumTest() {
    std::printf("frustum (tapered cylinder) r0=0.6 r1=1.4 length=3.0 noise=0.02\n");
    std::mt19937 rnd(42);
    Vec3 axis;
    RandomAxis(rnd, axis);
    const float r0 = 0.6f;
    const float r1 = 1.4f;
    const float length = 3.0f;
    const std::vector<float> data = MakeMesh([r0, r1, length](float s) { return r0 + (r1 - r0) * s / length; }, 0.f, length, axis, 200, 36, 0.02f, rnd);
    const CapsuleFit fit = FitTaperedCapsule(data.data(), data.size() / 3);
    std::printf("%s", FormatFitReport(fit).c_str());
    const bool flipped = AxisFlipped(fit.axis, axis);
    const float expR0 = flipped ? r1 : r0;
    const float expR1 = flipped ? r0 : r1;
    const Vec3 expectedOrigin = flipped ? axis * length : Vec3{0.f, 0.f, 0.f};
    Check(fit.ok, "fit ok", (float)fit.ok, 1.0f);
    Check(AxisAngleDeg(fit.axis, axis) < 2.0f, "axis angle deg", AxisAngleDeg(fit.axis, axis), 2.0f);
    Check(std::fabs(fit.length - length) / length < 0.08f, "length rel err", std::fabs(fit.length - length) / length, 0.08f);
    Check(std::fabs(fit.tapers.front().r0 - expR0) / expR0 < 0.12f, "r0 rel err", std::fabs(fit.tapers.front().r0 - expR0) / expR0, 0.12f);
    Check(std::fabs(fit.tapers.back().r1 - expR1) / expR1 < 0.12f, "r1 rel err", std::fabs(fit.tapers.back().r1 - expR1) / expR1, 0.12f);
    Check(Length(fit.origin - expectedOrigin) < 0.2f, "origin dist", Length(fit.origin - expectedOrigin), 0.2f);
    Check(fit.rmsError < 0.07f, "rms error", fit.rmsError, 0.07f);
    Check(fit.segments == 1, "single segment", (float)fit.segments, 1.0f);
}

void RunCapsuleTest() {
    std::printf("capsule r=1.0 cylinder=3.0 (full extent 5.0) noise=0.02\n");
    std::mt19937 rnd(7);
    Vec3 axis;
    RandomAxis(rnd, axis);
    const float r = 1.0f;
    const std::vector<float> data = MakeMesh(TaperedCapsuleProfile(r, r, 3.0f), -r, 3.0f + r, axis, 200, 36, 0.02f, rnd);
    const CapsuleFit fit = FitTaperedCapsule(data.data(), data.size() / 3);
    std::printf("%s", FormatFitReport(fit).c_str());
    const bool flipped = AxisFlipped(fit.axis, axis);
    const float fullExtent = 3.0f + 2.0f * r;
    const Vec3 expectedOrigin = flipped ? axis * (3.0f + r) : axis * -r;
    Check(fit.ok, "fit ok", (float)fit.ok, 1.0f);
    Check(AxisAngleDeg(fit.axis, axis) < 2.0f, "axis angle deg", AxisAngleDeg(fit.axis, axis), 2.0f);
    Check(std::fabs(fit.length - fullExtent) / fullExtent < 0.08f, "length rel err", std::fabs(fit.length - fullExtent) / fullExtent, 0.08f);
    Check(Length(fit.origin - expectedOrigin) < 0.25f, "origin dist", Length(fit.origin - expectedOrigin), 0.25f);
    Check(std::fabs(MaxProfileRadius(fit) - r) / r < 0.12f, "max radius rel err", std::fabs(MaxProfileRadius(fit) - r) / r, 0.12f);
    Check(fit.rmsError < 0.15f, "rms error", fit.rmsError, 0.15f);
    Check(fit.segments >= 2, "multi segment", (float)fit.segments, 2.0f);
}

void RunTaperedCapsuleTest() {
    std::printf("tapered capsule r0=0.7 r1=1.3 cylinder=3.0 noise=0.02\n");
    std::mt19937 rnd(13);
    Vec3 axis;
    RandomAxis(rnd, axis);
    const float r0 = 0.7f;
    const float r1 = 1.3f;
    const std::vector<float> data = MakeMesh(TaperedCapsuleProfile(r0, r1, 3.0f), -r0, 3.0f + r1, axis, 200, 36, 0.02f, rnd);
    const CapsuleFit fit = FitTaperedCapsule(data.data(), data.size() / 3);
    std::printf("%s", FormatFitReport(fit).c_str());
    const bool flipped = AxisFlipped(fit.axis, axis);
    const float fullExtent = 3.0f + r0 + r1;
    const Vec3 expectedOrigin = flipped ? axis * (3.0f + r1) : axis * -r0;
    Check(fit.ok, "fit ok", (float)fit.ok, 1.0f);
    Check(AxisAngleDeg(fit.axis, axis) < 2.0f, "axis angle deg", AxisAngleDeg(fit.axis, axis), 2.0f);
    Check(std::fabs(fit.length - fullExtent) / fullExtent < 0.08f, "length rel err", std::fabs(fit.length - fullExtent) / fullExtent, 0.08f);
    Check(Length(fit.origin - expectedOrigin) < 0.25f, "origin dist", Length(fit.origin - expectedOrigin), 0.25f);
    Check(std::fabs(MaxProfileRadius(fit) - r1) / r1 < 0.12f, "max radius rel err", std::fabs(MaxProfileRadius(fit) - r1) / r1, 0.12f);
    Check(fit.rmsError < 0.2f, "rms error", fit.rmsError, 0.2f);
}

void RunNoisyFrustumTest() {
    std::printf("noisy frustum r0=0.6 r1=1.4 length=3.0 noise=0.08\n");
    std::mt19937 rnd(99);
    Vec3 axis;
    RandomAxis(rnd, axis);
    const float r0 = 0.6f;
    const float r1 = 1.4f;
    const float length = 3.0f;
    const std::vector<float> data = MakeMesh([r0, r1, length](float s) { return r0 + (r1 - r0) * s / length; }, 0.f, length, axis, 200, 36, 0.08f, rnd);
    const CapsuleFit fit = FitTaperedCapsule(data.data(), data.size() / 3);
    std::printf("%s", FormatFitReport(fit).c_str());
    Check(fit.ok, "fit ok", (float)fit.ok, 1.0f);
    Check(AxisAngleDeg(fit.axis, axis) < 3.0f, "axis angle deg", AxisAngleDeg(fit.axis, axis), 3.0f);
    Check(std::fabs(fit.length - length) / length < 0.18f, "length rel err", std::fabs(fit.length - length) / length, 0.18f);
    Check(fit.rmsError < 0.15f, "rms error", fit.rmsError, 0.15f);
    Check(std::fabs(fit.profileScore) >= 0.f, "profile score finite", fit.profileScore, 1e30f);
}

void RunDegenerateTests() {
    std::printf("degenerate inputs\n");
    std::vector<float> constant(300, 1.f);
    for (size_t i = 1; i < constant.size(); i += 3)
        constant[i] = 2.f;
    const CapsuleFit flat = FitTaperedCapsule(constant.data(), constant.size() / 3);
    Check(!flat.ok, "constant points rejected", (float)flat.ok, 0.0f);
    const float two[6] = {0, 0, 0, 1, 0, 0};
    const CapsuleFit twoPts = FitTaperedCapsule(two, 2);
    Check(!twoPts.ok, "two points rejected", (float)twoPts.ok, 0.0f);
    const CapsuleFit nil = FitTaperedCapsule(nullptr, 10);
    Check(!nil.ok, "null input rejected", (float)nil.ok, 0.0f);
}

void RunFrustumNormalsTest() {
    std::printf("frustum (tapered cylinder) r0=0.6 r1=1.4 length=3.0 noise=0.02 [with normals]\n");
    std::mt19937 rnd(42);
    Vec3 axis;
    RandomAxis(rnd, axis);
    const float r0 = 0.6f;
    const float r1 = 1.4f;
    const float length = 3.0f;
    const MeshWithNormals mesh = MakeMeshWithNormals([r0, r1, length](float s) { return r0 + (r1 - r0) * s / length; }, 0.f, length, axis, 200, 36, 0.02f, rnd);
    const CapsuleFit fit = FitTaperedCapsule(mesh.pos.data(), mesh.nrm.data(), mesh.pos.size() / 3);
    std::printf("%s", FormatFitReport(fit).c_str());
    const bool flipped = AxisFlipped(fit.axis, axis);
    const float expR0 = flipped ? r1 : r0;
    const float expR1 = flipped ? r0 : r1;
    const Vec3 expectedOrigin = flipped ? axis * length : Vec3{0.f, 0.f, 0.f};
    Check(fit.ok, "fit ok", (float)fit.ok, 1.0f);
    Check(AxisAngleDeg(fit.axis, axis) < 2.0f, "axis angle deg", AxisAngleDeg(fit.axis, axis), 2.0f);
    Check(std::fabs(fit.length - length) / length < 0.08f, "length rel err", std::fabs(fit.length - length) / length, 0.08f);
    Check(std::fabs(fit.tapers.front().r0 - expR0) / expR0 < 0.12f, "r0 rel err", std::fabs(fit.tapers.front().r0 - expR0) / expR0, 0.12f);
    Check(std::fabs(fit.tapers.back().r1 - expR1) / expR1 < 0.12f, "r1 rel err", std::fabs(fit.tapers.back().r1 - expR1) / expR1, 0.12f);
    Check(Length(fit.origin - expectedOrigin) < 0.2f, "origin dist", Length(fit.origin - expectedOrigin), 0.2f);
    Check(fit.rmsError < 0.07f, "rms error", fit.rmsError, 0.07f);
    Check(fit.segments == 1, "single segment", (float)fit.segments, 1.0f);
}

void RunTaperedCapsuleNormalsTest() {
    std::printf("tapered capsule r0=0.7 r1=1.3 cylinder=3.0 noise=0.02 [with normals]\n");
    std::mt19937 rnd(13);
    Vec3 axis;
    RandomAxis(rnd, axis);
    const float r0 = 0.7f;
    const float r1 = 1.3f;
    const MeshWithNormals mesh = MakeMeshWithNormals(TaperedCapsuleProfile(r0, r1, 3.0f), -r0, 3.0f + r1, axis, 200, 36, 0.02f, rnd);
    const CapsuleFit fit = FitTaperedCapsule(mesh.pos.data(), mesh.nrm.data(), mesh.pos.size() / 3);
    std::printf("%s", FormatFitReport(fit).c_str());
    const bool flipped = AxisFlipped(fit.axis, axis);
    const float fullExtent = 3.0f + r0 + r1;
    const Vec3 expectedOrigin = flipped ? axis * (3.0f + r1) : axis * -r0;
    Check(fit.ok, "fit ok", (float)fit.ok, 1.0f);
    Check(AxisAngleDeg(fit.axis, axis) < 2.0f, "axis angle deg", AxisAngleDeg(fit.axis, axis), 2.0f);
    Check(std::fabs(fit.length - fullExtent) / fullExtent < 0.08f, "length rel err", std::fabs(fit.length - fullExtent) / fullExtent, 0.08f);
    Check(Length(fit.origin - expectedOrigin) < 0.25f, "origin dist", Length(fit.origin - expectedOrigin), 0.25f);
    Check(std::fabs(MaxProfileRadius(fit) - r1) / r1 < 0.12f, "max radius rel err", std::fabs(MaxProfileRadius(fit) - r1) / r1, 0.12f);
    Check(fit.rmsError < 0.2f, "rms error", fit.rmsError, 0.2f);
}

void RunCylinderBlobNormalsTest() {
    std::printf("short cylinder (blob) r=1.0 length=2.2 noise=0.02 [normal-aware vs chord sphere]\n");
    std::mt19937 rnd(21);
    const float r = 1.0f;
    const float length = 2.2f;
    // blob-like (aspect 2.2 < 2.5): the chord sphere overestimates (its radius spans the
    // chord through the hollow); the normal-aware sphere uses the inward depth along the
    // normals, which is the true radius of the shell
    const MeshWithNormals mesh = MakeMeshWithNormals([r](float) { return r; }, -length / 2.f, length / 2.f, Vec3{0.f, 0.f, 1.f}, 80, 72, 0.02f, rnd);
    const CapsuleFit fit = FitTaperedCapsule(mesh.pos.data(), mesh.nrm.data(), mesh.pos.size() / 3);
    std::printf("%s", FormatFitReport(fit).c_str());
    Check(fit.ok, "fit ok", (float)fit.ok, 1.0f);
    Check(fit.length <= 1e-9f, "sphere (length 0)", fit.length, 1e-9f);
    Check(std::fabs(MaxProfileRadius(fit) - r) / r < 0.05f, "radius rel err", std::fabs(MaxProfileRadius(fit) - r) / r, 0.05f);
    Check(Length(fit.origin) < 0.1f, "center dist", Length(fit.origin), 0.1f);
    const CapsuleFit chordFit = FitTaperedCapsule(mesh.pos.data(), mesh.pos.size() / 3);
    std::printf("%s", FormatFitReport(chordFit).c_str());
    Check(chordFit.ok && MaxProfileRadius(chordFit) > 1.15f, "chord overestimates (sanity)", MaxProfileRadius(chordFit), 1.15f);
}

void RunSphereCapNormalsTest() {
    std::printf("spherical cap r=1.0 phi<55deg noise=0.03 [normal-aware sphere]\n");
    std::mt19937 rnd(33);
    const Vec3 center{0.5f, -0.3f, 0.2f};
    const float radius = 1.0f;
    const MeshWithNormals mesh = MakeSphereCap(center, radius, 55.f, 40, 60, 0.03f, rnd);
    const CapsuleFit fit = FitTaperedCapsule(mesh.pos.data(), mesh.nrm.data(), mesh.pos.size() / 3);
    std::printf("%s", FormatFitReport(fit).c_str());
    Check(fit.ok, "fit ok", (float)fit.ok, 1.0f);
    Check(fit.length <= 1e-9f, "sphere (length 0)", fit.length, 1e-9f);
    Check(Length(fit.origin - center) < 0.1f, "center dist", Length(fit.origin - center), 0.1f);
    Check(std::fabs(MaxProfileRadius(fit) - radius) / radius < 0.05f, "radius rel err", std::fabs(MaxProfileRadius(fit) - radius) / radius, 0.05f);
}

void RunCompoundBulgeTest() {
    std::printf("cylinder r=1.0 length=3.0 + fused side bulge r=0.8 [compound vs single]\n");
    std::mt19937 rnd(55);
    const float r = 1.0f;
    const float length = 3.0f;
    const Vec3 axis{0.f, 0.f, 1.f};
    Vec3 u, v;
    MakePerpendicularFrame(axis, u, v);
    std::vector<float> pos, nrm;
    const MeshWithNormals tube = MakeMeshWithNormals([r, length](float) { return r; }, -length / 2.f, length / 2.f, axis, 120, 48, 0.02f, rnd);
    pos.insert(pos.end(), tube.pos.begin(), tube.pos.end());
    nrm.insert(nrm.end(), tube.nrm.begin(), tube.nrm.end());
    // the "calf": a sphere r=0.8 fused on the +u side, centered 1.1 along u (tip at 1.9)
    const Vec3 bulgeCenter = u * 1.1f;
    const float bulgeR = 0.8f;
    std::normal_distribution<float> noiseDist(0.f, 0.02f);
    for (int a = 1; a < 24; ++a) {
        const float phi = 3.14159265f * (float)a / 24.f;
        const float ring = bulgeR * std::sin(phi);
        const float h = bulgeR * std::cos(phi);
        for (int b = 0; b < 48; ++b) {
            const float th = 6.28318530718f * (float)b / 48.f;
            const Vec3 radial = u * std::cos(th) + v * std::sin(th);
            const Vec3 ideal = bulgeCenter + axis * h + radial * ring;
            const Vec3 p = ideal + Vec3{noiseDist(rnd), noiseDist(rnd), noiseDist(rnd)};
            pos.push_back(p.x);
            pos.push_back(p.y);
            pos.push_back(p.z);
            const Vec3 n = Normalize(ideal - bulgeCenter);
            nrm.push_back(n.x);
            nrm.push_back(n.y);
            nrm.push_back(n.z);
        }
    }
    FitOptions opts;
    opts.profilePercentile = 1.0f; // per-bin max, as the probe uses
    const CompoundFit compound = FitTaperedCapsuleCompound(pos.data(), nrm.data(), pos.size() / 3, opts);
    const CapsuleFit single = FitTaperedCapsule(pos.data(), nrm.data(), pos.size() / 3, opts);
    const auto unionSdf = [](const CompoundFit& c, Vec3 p) {
        float d = 1e30f;
        for (const CapsuleFit& part : c.parts)
            d = std::min(d, DistanceToShape(part, p));
        return d;
    };
    const Vec3 farSide = u * (-(r + 0.4f)); // 0.4 beyond the tube skin, on the bulge-free side
    const Vec3 bulgeTip = u * (1.1f + bulgeR);
    std::printf("  compound: %zu parts, underfit %.4f, overhang %.4f\n", compound.parts.size(), compound.underfit, compound.overhang);
    std::printf("%s", FormatFitReport(single).c_str());
    Check(compound.ok, "compound ok", (float)compound.ok, 1.0f);
    Check(compound.parts.size() >= 2, "split into parts", (float)compound.parts.size(), 2.0f);
    Check(compound.underfit < 0.1f, "bulge covered (underfit)", compound.underfit, 0.1f);
    Check(unionSdf(compound, farSide) > 0.1f, "far side not over-covered", unionSdf(compound, farSide), 0.1f);
    Check(unionSdf(compound, bulgeTip) < 0.05f, "bulge tip inside", unionSdf(compound, bulgeTip), 0.05f);
    Check(DistanceToShape(single, farSide) < 0.f, "single fit over-covers (sanity)", DistanceToShape(single, farSide), 0.0f);
}

} // namespace

// --cloud <file>: load a dumped bone cloud (header "nV hasNormals", pos line, optional nrm
// line) and run the compound fit with the gen8_ragdoll options; prints diagnostics + report
int RunCloudProbe(const char* path) {
    std::ifstream in(path);
    if (!in) {
        std::printf("cannot open %s\n", path);
        return 1;
    }
    int nV = 0, hasNrm = 0;
    in >> nV >> hasNrm;
    std::vector<float> pos(3 * (size_t)nV), nrm(hasNrm ? 3 * (size_t)nV : 0);
    for (auto& v : pos)
        in >> v;
    if (hasNrm)
        for (auto& v : nrm)
            in >> v;
    if (!in || nV < 3) {
        std::printf("bad cloud file %s\n", path);
        return 1;
    }

    // diagnostics: bbox, centroid, PCA, normal-depth spread
    Vec3 mn{1e30f, 1e30f, 1e30f}, mx{-1e30f, -1e30f, -1e30f}, sum{0.f, 0.f, 0.f};
    for (int i = 0; i < nV; ++i) {
        const Vec3 p{pos[3 * i], pos[3 * i + 1], pos[3 * i + 2]};
        mn = {std::min(mn.x, p.x), std::min(mn.y, p.y), std::min(mn.z, p.z)};
        mx = {std::max(mx.x, p.x), std::max(mx.y, p.y), std::max(mx.z, p.z)};
        sum = sum + p;
    }
    const Vec3 c = sum * (1.f / nV);
    float xx = 0, yy = 0, zz = 0, xy = 0, xz = 0, yz = 0;
    for (int i = 0; i < nV; ++i) {
        const float dx = pos[3 * i] - c.x, dy = pos[3 * i + 1] - c.y, dz = pos[3 * i + 2] - c.z;
        xx += dx * dx; yy += dy * dy; zz += dz * dz; xy += dx * dy; xz += dx * dz; yz += dy * dz;
    }
    std::printf("cloud %s: n %d  bbox %.3f %.3f %.3f\n", path, nV, Length(mx - mn), (mx.x - mn.x) / Length(mx - mn),
                (mx.y - mn.y) / Length(mx - mn));
    std::printf("  centroid %.4f %.4f %.4f  var x %.5f y %.5f z %.5f  xy %.5f xz %.5f yz %.5f\n", c.x, c.y, c.z, xx / nV,
                yy / nV, zz / nV, xy / nV, xz / nV, yz / nV);
    {
        std::vector<float> dist(nV);
        for (int i = 0; i < nV; ++i) {
            const float dx = pos[3 * i] - c.x, dy = pos[3 * i + 1] - c.y, dz = pos[3 * i + 2] - c.z;
            dist[i] = std::sqrt(dx * dx + dy * dy + dz * dz);
        }
        std::sort(dist.begin(), dist.end());
        const auto q = [&](float f) { return dist[(size_t)(f * (dist.size() - 1))]; };
        int beyond5 = 0, beyond8 = 0;
        for (float d : dist) {
            if (d > 0.05f)
                ++beyond5;
            if (d > 0.08f)
                ++beyond8;
        }
        std::printf("  |v-c| min %.4f P50 %.4f P90 %.4f P99 %.4f max %.4f  n>5cm %d  n>8cm %d\n", dist.front(), q(0.5f), q(0.9f),
                    q(0.99f), dist.back(), beyond5, beyond8);
    }
    if (hasNrm) {
        std::vector<float> depth(nV);
        for (int i = 0; i < nV; ++i)
            depth[i] = (pos[3 * i] - c.x) * nrm[3 * i] + (pos[3 * i + 1] - c.y) * nrm[3 * i + 1] + (pos[3 * i + 2] - c.z) * nrm[3 * i + 2];
        std::sort(depth.begin(), depth.end());
        const auto q = [&](float f) { return depth[(size_t)(f * (depth.size() - 1))]; };
        float mean = 0;
        for (float d : depth)
            mean += d;
        std::printf("  normal depth (centroid) min %.4f P10 %.4f P50 %.4f P90 %.4f max %.4f mean %.4f\n", depth.front(), q(0.1f),
                    q(0.5f), q(0.9f), depth.back(), mean / nV);
    }

    // spatial connectivity diagnostic: union-find with link distance h, print component sizes
    {
        // ASCII projections: x-y (top) and y-z (side), 48x24 cells
        const auto plot = [&](int ax, int ay, const char* title) {
            float mn[3] = {1e30f, 1e30f, 1e30f}, mx[3] = {-1e30f, -1e30f, -1e30f};
            for (int i = 0; i < nV; ++i)
                for (int k = 0; k < 3; ++k) {
                    const float v = pos[3 * i + k];
                    mn[k] = std::min(mn[k], v);
                    mx[k] = std::max(mx[k], v);
                }
            std::printf("  %s (x %.2f..%.2f y %.2f..%.2f z %.2f..%.2f)\n", title, mn[0], mx[0], mn[1], mx[1], mn[2], mx[2]);
            const int W = 64, Hh = 20;
            std::vector<char> cells((size_t)W * Hh, 0);
            for (int i = 0; i < nV; ++i) {
                const float a = pos[3 * i + ax], b = pos[3 * i + ay];
                const int ca = (int)((a - mn[ax]) / (mx[ax] - mn[ax] + 1e-9f) * (W - 1));
                const int cb = (int)((b - mn[ay]) / (mx[ay] - mn[ay] + 1e-9f) * (Hh - 1));
                cells[(size_t)(Hh - 1 - cb) * W + ca] = 1;
            }
            for (int r = 0; r < Hh; ++r) {
                std::string line;
                for (int c2 = 0; c2 < W; ++c2)
                    line += cells[(size_t)r * W + c2] ? "#" : ".";
                std::printf("  |%s|\n", line.c_str());
            }
        };
        plot(0, 1, "top x-y");
        plot(1, 2, "side y-z");
    }

    // spatial connectivity diagnostic: union-find with link distance h, print component sizes
    {
        const float h = getenv("CSS_LINK_H") ? (float)atof(getenv("CSS_LINK_H")) : 0.03f;
        std::vector<int> parent(nV);
        for (int i = 0; i < nV; ++i)
            parent[i] = i;
        const auto find = [&](int a) {
            while (parent[a] != a) {
                parent[a] = parent[parent[a]];
                a = parent[a];
            }
            return a;
        };
        // grid hash
        std::map<std::array<int, 3>, std::vector<int>> grid;
        for (int i = 0; i < nV; ++i) {
            const auto key = std::array<int, 3>{(int)std::floor(pos[3 * i] / h), (int)std::floor(pos[3 * i + 1] / h),
                                                 (int)std::floor(pos[3 * i + 2] / h)};
            grid[key].push_back(i);
        }
        for (int i = 0; i < nV; ++i) {
            const auto key = std::array<int, 3>{(int)std::floor(pos[3 * i] / h), (int)std::floor(pos[3 * i + 1] / h),
                                                 (int)std::floor(pos[3 * i + 2] / h)};
            for (int dx = -1; dx <= 1; ++dx)
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dz = -1; dz <= 1; ++dz) {
                        const auto it = grid.find({key[0] + dx, key[1] + dy, key[2] + dz});
                        if (it == grid.end())
                            continue;
                        for (int j : it->second) {
                            if (j <= i)
                                continue;
                            const float ddx = pos[3 * i] - pos[3 * j], ddy = pos[3 * i + 1] - pos[3 * j + 1],
                                  ddz = pos[3 * i + 2] - pos[3 * j + 2];
                            if (ddx * ddx + ddy * ddy + ddz * ddz <= h * h) {
                                const int ra = find(i), rb = find(j);
                                if (ra != rb)
                                    parent[ra] = rb;
                            }
                        }
                    }
        }
        std::map<int, std::pair<int, Vec3>> comps; // root -> (count, sum)
        for (int i = 0; i < nV; ++i) {
            auto& cp = comps[find(i)];
            cp.first++;
            cp.second = cp.second + Vec3{pos[3 * i], pos[3 * i + 1], pos[3 * i + 2]};
        }
        std::vector<std::pair<int, Vec3>> sorted;
        for (auto& [r, cp] : comps)
            sorted.push_back({cp.first, cp.second * (1.f / cp.first)});
        std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        std::printf("  components (h=%.2fcm):", h * 100.f);
        for (int i = 0; i < (int)sorted.size() && i < 8; ++i)
            std::printf(" [%d @ %.2f %.2f %.2f]", sorted[i].first, sorted[i].second.x, sorted[i].second.y, sorted[i].second.z);
        std::printf("\n");
    }

    FitOptions opts; // gen8_ragdoll kFitOptions
    opts.profileBins = 64;
    opts.maxSegments = 8;
    opts.profilePercentile = 1.0f;
    opts.sphereAspect = 5.0f;
    if (getenv("CSS_MAX_CLUSTERS"))
        opts.maxClusters = atoi(getenv("CSS_MAX_CLUSTERS"));
    const CompoundFit fit = FitTaperedCapsuleCompound(pos.data(), hasNrm ? nrm.data() : nullptr, (size_t)nV, opts);
    if (!fit.ok) {
        std::printf("compound fit failed\n");
        return 1;
    }
    std::printf("compound: %zu parts  underfit %.4f  overhang %.4f  score %.4f\n", fit.parts.size(), fit.underfit, fit.overhang,
                fit.score);
    for (const CapsuleFit& p : fit.parts)
        std::printf("%s", FormatFitReport(p).c_str());
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 3 && std::string(argv[1]) == "--cloud")
        return RunCloudProbe(argv[2]);
    std::printf("collision shape solver tests\n");
    RunFrustumTest();
    RunCapsuleTest();
    RunTaperedCapsuleTest();
    RunNoisyFrustumTest();
    RunDegenerateTests();
    RunFrustumNormalsTest();
    RunTaperedCapsuleNormalsTest();
    RunCylinderBlobNormalsTest();
    RunSphereCapNormalsTest();
    RunCompoundBulgeTest();
    std::printf("%s\n", gFailures == 0 ? "ALL TESTS PASSED" : "TESTS FAILED");
    return gFailures == 0 ? 0 : 1;
}
