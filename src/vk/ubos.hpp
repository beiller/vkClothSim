#pragma once
// GPU-side uniform / push-constant layouts. Padding is hand-computed for the
// std140 (UBO) and std430 (push constant) rules; the static_asserts pin each
// size to its shader counterpart — do not reorder fields without updating GLSL.

inline constexpr int kMaxLights = 8;

struct ModelUbo {
    float model[16];    // 0
    float baseColor[3]; // 64
    float metallic;     // 76
    float roughness;    // 80
    float baseAlpha;    // 84
    float alphaCutoff;  // 88
    float alphaMode;
    float emissive[3];   // 96
    float pad0;          // 108 (std140: the ssssWeight vec3 16-aligns to 112)
    float ssssWeight[3]; // 112
    float refraction;    // 124
    float ior;           // 128
    float normalScale;   // 132
    float ssssScale;     // 136
    float ssssSplit;     // 140
    float interpSoft;    // 144 (soft-body render interpolation: mix posPrev→pos in the vertex shader)
    float interpAlpha;   // 148
    float uvOffset[2];   // 152 (KHR_texture_transform: uv' = uvOffset + rotate(uv / uvScale))
    float uvScale[2];    // 160
    float uvRotation;    // 168 radians, counter-clockwise about the UV origin
    float pad1;          // 172
};
static_assert(sizeof(ModelUbo) == 176, "ModelUbo must match the shader std140 layout");

struct ViewUbo {
    float viewProj[16]; // 0
    float view[16];     // 64
    float camPos[3];    // 128 (std140: a vec3 is 12 bytes; the next scalar lands at 140)
    float envIntensity; // 140
    float shadowTexels; // 144
    float pad[3];
    float frustum[4];
    float zNear;        // 176
    float zFar;         // 180
    float screenSize[2];// 184
    float sssCurvScale;
    float pad2[3];      // 196
    float invView[16]; // 208 world = invView * viewPos; appended last so every shader written before it keeps
                        // its offsets (a block that does not declare it is simply smaller than the binding)
};
static_assert(sizeof(ViewUbo) == 272, "ViewUbo must match the shader std140 layout");

struct SssPc {
    float screenSize[2]; // 0
    float zNear;         // 8
    float zFar;          // 12
    float unitSizeH;
    float unitSizeV;
    float depthScale;    // 24
    float vertical;
    float depthReject;
};
static_assert(sizeof(SssPc) == 36, "SssPc must match the shader std430 layout");

// Volumetric fog: the froxel grid's world footprint comes from the view UBO (frustum tangents + zNear/zFar),
// so this carries only the grid shape and the scattering parameters. Both passes share it.
struct FogPc {
    float gridSize[2];  // 0   froxel grid XY (texels)
    float gridZ;        // 8   depth slices
    float resScale;     // 12  scene pixels per froxel edge
    float density;      // 16  extinction per metre
    float albedo[3];    // 20  single-scattering albedo (sigmaS = density * albedo)
    float g;            // 32  HG asymmetry
    float sunMul;       // 36
    float lightMul;     // 40
    float frame;        // 44  jitter decorrelation
    float minContrib;   // 48  skip a light below this inscatter contribution
    float ambient;     // 52  dome (skylight) in-scatter scale
    float pad[2];       // 56
};
static_assert(sizeof(FogPc) == 64, "FogPc must match the shader std430 layout");

struct LightGPU {
    float pos[3];
    float intensity;
    float color[3];
    float radius;
    float on;
    float shadowNear;
    float shadowFar;
    float shadowNormalBias;
    float biasBase;
    float biasSlope;
    float searchScale;
    float maxRadius;
};
static_assert(sizeof(LightGPU) == 64, "LightGPU must match the shader std430 layout");

struct LightsUbo {
    int count;
    float pad[3];
    LightGPU lights[kMaxLights];
};
static_assert(sizeof(LightsUbo) == 16 + kMaxLights * 64, "LightsUbo must match the shader std430 layout");

inline constexpr int kSunCascades = 4;

// std140: the mat4 array is 4 x 64 bytes and every vec4 slot maps to a float[4] here (a scalar
// array would stride by 16 in std140, so the packed groups below are deliberate)
struct SunUbo {
    float dir[3];                    // 0   direction the light travels (normalized)
    float on;                        // 12
    float color[3];                  // 16  color * intensity
    float angularRadius;             // 28  sun half-angle (radians)
    float viewProj[kSunCascades][16]; // 32 ortho view-proj per cascade
    float texelWorld[kSunCascades];  // 288 world meters per shadow texel, per cascade
    float splitFar[kSunCascades];    // 304 view-space far distance of each cascade slice
    float params[4];                 // 320 normalBias, biasBase, searchScale, maxRadius
    float params2[4];                // 336 shadowTexels, cascadeBlend, pad, pad
};
static_assert(sizeof(SunUbo) == 352, "SunUbo must match the shader std140 layout");
