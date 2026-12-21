#version 450

layout(binding = 0) buffer Pos { float p[]; } posB;
layout(binding = 1) buffer Nrm { float p[]; } nrmB;
layout(binding = 8) buffer PosPrev { float p[]; } posPrevB; // previous tick's positions (soft-body interpolation)
layout(binding = 3) uniform UBO { mat4 viewProj; mat4 view; vec3 camPos; } ubo;
// std140 layout must match ModelUbo in src/vk/ubos.hpp — do not reorder without updating both.
layout(binding = 4) uniform Model { mat4 model; vec3 baseColor; float metallic; float roughness;
    float baseAlpha; float alphaCutoff; float alphaMode; vec3 emissive; float pad0; vec3 ssssWeight;
    float refraction; float ior; float normalScale; float ssssScale; float ssssSplit;
    float interpSoft; float interpAlpha; vec2 uvOffset; vec2 uvScale; float uvRotation; float pad1;
    vec4 normalMode; } modelU;
layout(binding = 5) buffer Uv { float p[]; } uvB;
// Per-instance model matrices (std430 mat4[], stride 64). A lone renderable is a single instance holding its own
// world transform, so there is no non-instanced branch here.
layout(binding = 19) buffer Inst { mat4 m[]; } instB;

layout(location = 0) out vec3 vN;
layout(location = 1) out vec2 vUv;
layout(location = 2) out vec3 vWorldPos;

void main() {
    int o = gl_VertexIndex * 3;
    int u = gl_VertexIndex * 2;
    mat4 model = instB.m[gl_InstanceIndex];
    vec3 pv = vec3(posB.p[o], posB.p[o + 1], posB.p[o + 2]);
    if (modelU.interpSoft > 0.5) // soft body: mix the last two tick positions at the frame's alpha
        pv = mix(vec3(posPrevB.p[o], posPrevB.p[o + 1], posPrevB.p[o + 2]), pv, modelU.interpAlpha);
    vec4 wp = model * vec4(pv, 1.0);
    vec3 n = vec3(nrmB.p[o], nrmB.p[o + 1], nrmB.p[o + 2]);
    if (modelU.normalMode.x > 0.5)
        vN = mat3(model) * n;
    else
        vN = transpose(mat3(inverse(model))) * n;
    vUv = vec2(uvB.p[u], uvB.p[u + 1]);
    vWorldPos = wp.xyz;
    gl_Position = ubo.viewProj * wp;
}
