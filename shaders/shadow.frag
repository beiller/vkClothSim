#version 450

layout(location = 0) in vec3 vN;
layout(location = 1) in vec2 vUv;
layout(location = 2) in vec3 vWorldPos;
layout(location = 0) out vec4 outColor;

layout(push_constant) uniform PushVP { mat4 viewProj; vec4 lightPosBias; } pc;

// a prefix of the mesh Model UBO: MASK materials must cut their own shadow silhouette, or a grass
// billboard (an alpha-tested cross of quads) drops a solid dark rectangle on the ground
layout(binding = 4) uniform Model { mat4 model; vec3 baseColor; float metallic; float roughness; float baseAlpha; float alphaCutoff; float alphaMode; }
    modelU;
layout(binding = 6) uniform sampler2D albedoTex;

void main() {
    if (modelU.alphaMode > 0.5 && modelU.alphaMode < 1.5 && modelU.baseAlpha * texture(albedoTex, vUv).a < modelU.alphaCutoff)
        discard; // MASK: alpha test, same rule as the main pass
    vec3 toLight = pc.lightPosBias.xyz - vWorldPos;
    float dist = length(toLight);
    vec3 L = toLight / max(dist, 1e-4);
    float facing = max(dot(normalize(vN), L), 0.0);
    dist -= facing * pc.lightPosBias.w;
    outColor = vec4(dist, 0.0, 0.0, 1.0);
}
