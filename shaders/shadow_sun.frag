#version 450

layout(location = 0) in vec3 vN;
layout(location = 1) in vec2 vUv;
layout(location = 2) in vec3 vWorldPos;
layout(location = 0) out vec4 outColor;

// lightPosBias.xyz = direction TOWARDS the sun (its .w is unused: the normal offset belongs on the
// receiver, so a caster's stored depth stays the true surface depth)
layout(push_constant) uniform PushVP { mat4 viewProj; vec4 lightPosBias; } pc;

// a prefix of the mesh Model UBO: MASK materials cut their own shadow silhouette
layout(binding = 4) uniform Model { mat4 model; vec3 baseColor; float metallic; float roughness; float baseAlpha; float alphaCutoff; float alphaMode; vec3 emissive; float pad0; vec3 ssssWeight; float refraction; float ior;
float normalScale; float ssssScale; float ssssSplit;
 float interpSoft; float interpAlpha; vec2 uvOffset; vec2 uvScale; float uvRotation; float pad1; }
    modelU;
// KHR_texture_transform: uv' = uvOffset + rotate(uv / uvScale). One transform per material, applied to every slot
// it samples (glTF carries one per texture slot; assets share a single UV set in practice).
vec2 uvXform(vec2 uv) {
    vec2 p = uv / max(modelU.uvScale, vec2(1e-5));
    float s = sin(modelU.uvRotation), c = cos(modelU.uvRotation);
    return modelU.uvOffset + vec2(c * p.x - s * p.y, s * p.x + c * p.y);
}

layout(binding = 6) uniform sampler2D albedoTex;

void main() {
    if (modelU.alphaMode > 0.5 && modelU.alphaMode < 1.5 && modelU.baseAlpha * texture(albedoTex, uvXform(vUv)).a < modelU.alphaCutoff)
        discard; // MASK: alpha test, same rule as the main pass
    // linear depth along the travel direction: the read side uses the same expression, so no
    // projection convention or non-linear depth is involved
    outColor = vec4(-dot(vWorldPos, pc.lightPosBias.xyz), 0.0, 0.0, 1.0);
}
