#version 450

layout(location = 0) in vec3 vN;
layout(location = 1) in vec2 vUv;
layout(location = 2) in vec3 vWorldPos;
layout(location = 0) out vec4 outColor;
layout(location = 1) out vec4 outDiff; // the pre-scatter half of the diffuse (A^p, A = max ssssWeight): the SSS pass blurs only this
layout(location = 2) out vec4 outW; // the per-channel ssssWeight (R/G/B = blur distance per color channel)
layout(location = 3) out vec4 outPost; // the post-scatter albedo half (A^(1-p)): re-applied by the SSS pass after the blur

layout(binding = 3) uniform UBO {
    mat4 viewProj;
    mat4 view;
    vec3 camPos;
    float envIntensity;
    float shadowTexels;
    vec4 frustum; // tanL tanR tanU tanD (signed, supports the asymmetric VR frustums)
    float zNear;
    float zFar;
    vec2 screenSize;
    vec4 pad2;
} ubo;
layout(binding = 4) uniform Model { mat4 model; vec3 baseColor; float metallic; float roughness; float baseAlpha; float alphaCutoff; float alphaMode; vec3 emissive; float pad0; vec3 ssssWeight; float refraction; float ior; float normalScale; float ssssScale; float ssssSplit; float interpSoft; float interpAlpha; vec2 uvOffset; vec2 uvScale; float uvRotation; float pad1; }
    modelU;
layout(binding = 6) uniform sampler2D albedoTex;
layout(binding = 7) uniform sampler2D mrTex; // glTF metallicRoughness: G = roughness, B = metallic
layout(binding = 9) uniform samplerCube envPrefilter;
layout(binding = 10) uniform samplerCube envIrradiance;
layout(binding = 11) uniform sampler2D normalTex; // tangent-space normal; (0.5, 0.5, 1) = off
layout(binding = 2) uniform sampler2D sceneDepth; // scene depth copy (glass refraction)
layout(binding = 12) uniform samplerCubeArray shadowCube;
layout(binding = 14) uniform sampler2D emissiveTex;
layout(binding = 16) uniform sampler2D texTransmission; // KHR transmission weight (G); white when absent
layout(binding = 15) uniform sampler2D sceneColor; // the SSS-blurred scene (glass refraction; mips = roughness blur)
layout(binding = 17) uniform sampler2DArray sunShadow; // one layer per cascade: linear depth along the sun direction
layout(binding = 18) uniform Sun {
    vec3 sunDir;             // direction the light travels
    float sunOn;
    vec3 sunColor;           // color * intensity
    float sunAngularRadius;  // sun half-angle (radians)
    mat4 sunViewProj[4];     // ortho view-proj per cascade
    vec4 sunTexelWorld;      // world meters per shadow texel, per cascade
    vec4 sunSplitFar;        // view-space far distance of each cascade slice
    vec4 sunParams;          // normalBias, biasBase, searchScale, maxRadius
    vec4 sunParams2;         // shadowTexels, cascadeBlend, pad, pad
} sunU;
layout(push_constant) uniform PassId { float passId; } passU; // 0 = opaque (alpha out = the ssssWeight side channel), 1 = transparent (alpha out = blend factor)

const int MAX_LIGHTS = 8;
struct Light {
    vec4 posIntensity;
    vec4 colorRadius;
    vec4 onNearFar;
    vec4 biasParams;
};
layout(binding = 13) uniform Lights {
    int count;
    Light lights[MAX_LIGHTS];
} lts;

const float PI = 3.14159265359;

float dGGX(float NoH, float a) {
    float a2 = a * a;
    float d = NoH * NoH * (a2 - 1.0) + 1.0;
    return a2 / (PI * d * d);
}

float vSmith(float NoV, float NoL, float a) {
    float a2 = a * a;
    float gv = NoL * sqrt(NoV * NoV * (1.0 - a2) + a2);
    float gl = NoV * sqrt(NoL * NoL * (1.0 - a2) + a2);
    return 0.5 / max(gv + gl, 1e-4);
}

vec3 fSchlick(vec3 F0, float cosTheta) {
    return F0 + (1.0 - F0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

float shadowSample(vec3 dir, float dist, float bias, int idx) {
    return step(dist - bias, texture(shadowCube, vec4(dir, idx)).r);
}

vec3 shadowTangent(vec3 N, vec3 L) {
    vec3 ref = abs(N.x) > 0.5 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
    return normalize(cross(ref, L));
}

const vec2 POISSON[16] = {
    vec2(0.0, 0.0),
    vec2(0.5, -0.5),
    vec2(-0.5, -0.5),
    vec2(-0.5, 0.5),
    vec2(0.5, 0.5),
    vec2(-1.0, -0.2),
    vec2(-0.4, -0.9),
    vec2(-0.6, 0.8),
    vec2(-0.9, -0.1),
    vec2(0.4, 0.2),
    vec2(-0.2, 0.9),
    vec2(0.7, -0.6),
    vec2(0.8, 0.3),
    vec2(0.2, -0.7),
    vec2(0.9, 0.6),
    vec2(0.5, -0.4)
};

float pcfShadow(vec3 Ngeo, vec3 L, float dist, float bias, float radius, int idx) {
    vec3 t = shadowTangent(Ngeo, L);
    vec3 b = cross(L, t);
    float texel = PI / (2.0 * ubo.shadowTexels);
    float sum = 0.0;
    for (int i = 0; i < 16; ++i) {
        vec3 dir = normalize(L + (t * POISSON[i].x + b * POISSON[i].y) * texel * radius);
        sum += shadowSample(dir, dist, bias, idx);
    }
    return sum / 16.0;
}

float pcssShadow(vec3 Ngeo, vec3 L, float dist, Light li, int idx) {
    if (dist > li.onNearFar.z || dist < li.onNearFar.y)
        return 1.0;
    // the geometric normal drives the bias + sample basis: the shadow map renders the
    // geometric surface, and normal-map detail must not modulate acne/leakage
    float NoL = max(dot(Ngeo, L), 0.0);
    float bias = li.biasParams.x + li.biasParams.y * (1.0 - NoL);
    vec3 t = shadowTangent(Ngeo, L);
    vec3 b = cross(L, t);
    float texel = PI / (2.0 * ubo.shadowTexels);
    float sum = 0.0;
    int count = 0;
    for (int y = -2; y <= 2; ++y)
        for (int x = -2; x <= 2; ++x) {
            float d = texture(shadowCube, vec4(normalize(L + (t * float(x) + b * float(y)) * texel * li.biasParams.z), idx)).r;
            if (d < dist) {
                sum += d;
                ++count;
            }
        }
    if (count == 0)
        return 1.0;
    float avg = sum / float(count);
    float penumbra = (li.colorRadius.w * (dist - avg) / max(avg * dist, 1e-4)) / texel;
    float scale = ubo.shadowTexels / 256.0;
    float radius = clamp(penumbra, (1.0 + li.colorRadius.w * 3.0) * scale, li.biasParams.w * scale);
    return pcfShadow(Ngeo, L, dist, bias, radius, idx);
}

// Cascaded directional shadows: each cascade is an ortho slab fitted to a frustum slice, stored as
// linear depth along the light direction in one layer of sunShadow. Depth is compared in world
// units (never NDC), so bias is resolution-independent and the read matches shadow_sun.frag exactly.
vec2 shadowRot(vec2 p) {
    float a = fract(sin(dot(p, vec2(12.9898, 78.233))) * 43758.5453) * 6.2831853;
    return vec2(cos(a), sin(a));
}

bool sunUvInside(vec2 uv) {
    return all(greaterThanEqual(uv, vec2(0.0))) && all(lessThanEqual(uv, vec2(1.0)));
}

float sunMapDepth(vec2 uv, int c, float outside) {
    if (!sunUvInside(uv))
        return outside;
    return texture(sunShadow, vec3(uv, float(c))).r;
}

float sunCascadeShadow(int c, vec3 P, vec3 Ngeo, vec3 L, out float valid) {
    valid = 0.0;
    float texel = sunU.sunTexelWorld[c];  // world meters per texel in this cascade
    float stex = 1.0 / sunU.sunParams2.x; // one texel in uv
    vec4 cp = sunU.sunViewProj[c] * vec4(P, 1.0);
    vec3 ndc = cp.xyz / max(abs(cp.w), 1e-4);
    vec2 uv = ndc.xy * 0.5 + 0.5;
    if (ndc.z < 0.0 || ndc.z > 1.0 || !sunUvInside(uv))
        return 1.0;
    valid = 1.0;
    // the normal offset moves the receiver's own reference depth toward the light: applied here and
    // not to the caster, so a surface can never occlude itself, and only blockers deeper than the
    // offset still cast
    float NoL = max(dot(Ngeo, L), 0.0);
    float refD = -dot(P, L) - NoL * sunU.sunParams.x;
    float bias = sunU.sunParams.y + texel * (1.0 - NoL) * 0.5;
    vec2 rot = shadowRot(P.xy + P.zz);
    mat2 rb = mat2(rot.x, rot.y, -rot.y, rot.x);
    // fixed-size PCSS pass 1: average the blockers under a small rotated kernel (rotation per
    // fragment, so the kernel's structure never bands across the surface)
    float sumD = 0.0;
    int n = 0;
    for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x) {
            float d = sunMapDepth(uv + rb * vec2(float(x), float(y)) * sunU.sunParams.z * stex, c, refD);
            if (d < refD) {
                sumD += d;
                ++n;
            }
        }
    if (n == 0)
        return 1.0;
    // pass 2: the penumbra widens with the blocker-receiver gap (contact hardening), then a
    // rotated Poisson PCF over that radius
    float penTex = clamp(sunU.sunAngularRadius * max(refD - sumD / float(n), 0.0) / max(texel, 1e-4), 1.0,
                         sunU.sunParams.w);
    float sum = 0.0;
    for (int i = 0; i < 16; ++i)
        sum += step(refD - bias, sunMapDepth(uv + rb * POISSON[i] * penTex * stex, c, 1e20));
    return sum / 16.0;
}

float sunShadowFactor(vec3 P, vec3 Ngeo, vec3 L) {
    float vz = -(ubo.view * vec4(P, 1.0)).z;
    if (vz > sunU.sunSplitFar[3])
        return 1.0;
    int c = 3;
    for (int i = 0; i < 4; ++i)
        if (vz <= sunU.sunSplitFar[i]) {
            c = i;
            break;
        }
    float valid = 0.0;
    float s = sunCascadeShadow(c, P, Ngeo, L, valid);
    // cross-fade into the next cascade before its near edge: without this the resolution change
    // shows as a hard arc across the ground
    float blend = sunU.sunParams2.y;
    if (c < 3 && blend > 0.0) {
        float f0 = c == 0 ? max(ubo.zNear, 0.05) : sunU.sunSplitFar[c - 1];
        float band = max((sunU.sunSplitFar[c] - f0) * blend, 1e-4);
        float t = clamp((vz - (sunU.sunSplitFar[c] - band)) / band, 0.0, 1.0);
        if (t > 0.0) {
            float nextValid = 0.0;
            float next = sunCascadeShadow(c + 1, P, Ngeo, L, nextValid);
            float weight = valid < 0.5 ? nextValid : t * nextValid;
            s = mix(s, next, weight);
        }
    }
    return s;
}

// Vulkan depth is zero-to-one (near = 0, far = 1); invert to a positive view distance.
float depthToDist(float db) {
    return (ubo.zNear * ubo.zFar) / (ubo.zFar - db * (ubo.zFar - ubo.zNear));
}

// View-space point -> sceneColor/sceneDepth uv. Same convention as the refraction projection: frustum.xy
// are the horizontal planes at unit depth and .zw the vertical ones, and the image is Y-flipped. Taking a
// point rather than a direction is what makes the parallax term appear (a direction alone projects the
// same way no matter how far the surface it belongs to is).
vec2 viewToUv(vec3 q) {
    float tanH = 0.5 * (ubo.frustum.y - ubo.frustum.x);
    float tanV = 0.5 * (ubo.frustum.z - ubo.frustum.w);
    return vec2(0.5 + 0.5 * (q.x / -q.z / tanH - (ubo.frustum.x + ubo.frustum.y) / (ubo.frustum.y - ubo.frustum.x)),
                0.5 - 0.5 * ((q.y / -q.z - 0.5 * (ubo.frustum.z + ubo.frustum.w)) / tanV));
}

// clip (-1..1 after the viewport flip) + distance -> view space (z = -dist); the signed
// frustum tangents make this exact for the asymmetric VR eye projections
vec3 clipToView(vec2 clip, float dist) {
    vec4 f = ubo.frustum;
    return vec3(((f.x + f.y) + clip.x * (f.y - f.x)) * 0.5 * dist,
                ((f.z + f.w) + clip.y * (f.w - f.z)) * 0.5 * dist,
                -dist);
}


// KHR_texture_transform: uv' = uvOffset + rotate(uv / uvScale). One transform per material, applied to every slot
// it samples (glTF carries one per texture slot; assets share a single UV set in practice).
vec2 uvXform(vec2 uv) {
    vec2 p = uv / max(modelU.uvScale, vec2(1e-5));
    float s = sin(modelU.uvRotation), c = cos(modelU.uvRotation);
    return modelU.uvOffset + vec2(c * p.x - s * p.y, s * p.x + c * p.y);
}

// perturb N by the normal map; the 8-bit neutral texel (128,128,255) is not exactly (0,0,1)
void applyNormalMap(inout vec3 N, vec2 uv, vec3 worldPos) {
    // derivatives before any early-out: in a 2x2 quad where a neighbor takes the
    // neutral-texel path, data-dependent dFdx/dFdy would be undefined here
    vec3 dpdx = dFdx(worldPos);
    vec3 dpdy = dFdy(worldPos);
    vec2 dudx = dFdx(uv);
    vec2 dudy = dFdy(uv);
    vec3 nT = texture(normalTex, uv).rgb * 2.0 - 1.0;
    const float neu = 0.004; // 128/255 * 2 - 1
    if (abs(nT.x) <= neu && abs(nT.y) <= neu && abs(nT.z - 1.0) <= neu)
        return;
    nT.xy *= modelU.normalScale; // gltf normalTexture.scale (0 = normal map off)
    // derivative-based TBN (no tangent attribute in the geometry)
    // relative degeneracy: the position*uv product's magnitude scales with distance, so only
    // the uv derivatives' own scale is a valid threshold
    float uvdet = dudx.x * dudy.y - dudy.x * dudx.y;
    if (uvdet * uvdet < 1e-12 * max(dot(dudx, dudx) * dot(dudy, dudy), 1e-30))
        return; // degenerate uv on this pixel: keep the analytic normal
    // guarded normalizes: a zero/parallel T gives a NaN normal, and a NaN N kills every
    // light and the IBL lookup (dark pixel)
    vec3 T = dpdx * dudy.y - dpdy * dudx.y;
    float tl = dot(T, T);
    if (tl < 1e-20)
        return;
    T = T * inversesqrt(tl);
    T = T - N * dot(T, N);
    tl = dot(T, T);
    if (tl < 1e-12)
        return;
    T = T * inversesqrt(tl);
    vec3 B = cross(N, T);
    vec3 n = T * nT.x + B * nT.y + N * nT.z;
    tl = dot(n, n);
    if (tl < 1e-12)
        return;
    N = n * inversesqrt(tl);
}

void main() {
    vec3 N = normalize(vN);
    if (!gl_FrontFacing)
        N = -N; // two-sided: light the back face as front-facing
    vec3 Ngeo = N; // shadow bias/basis use the geometric normal (the shadow map renders it)
    vec3 V = normalize(ubo.camPos - vWorldPos);
    vec2 uvT = uvXform(vUv); // every texture fetch below uses the material's UV transform
    applyNormalMap(N, uvT, vWorldPos);
    // view-side: a bump tilted away from the viewer (dot(N,V) < 0) falls back to the
    // geometric normal for Fresnel + reflection, so the terminator stays soft and the
    // reflection never samples into the surface
    float nV = dot(N, V);
    float NoV = nV > 0.0 ? nV : max(dot(Ngeo, V), 1e-4);
    vec3 Nv = nV > 0.0 ? N : Ngeo;
    // variance-based roughness widening against normal-map specular aliasing;
    // computed before the alpha discard so dFdx stays uniform in the 2x2 quad
    vec3 dndx = dFdx(N);
    vec3 dndy = dFdy(N);
    float variance = 0.25 * (dot(dndx, dndx) + dot(dndy, dndy));

    vec4 mr = texture(mrTex, uvT);
    vec4 alb = texture(albedoTex, uvT);
    vec3 albedo = modelU.baseColor * alb.rgb;
    float alpha = modelU.baseAlpha * alb.a;
    if (modelU.alphaMode > 0.5 && modelU.alphaMode < 1.5 && alpha < modelU.alphaCutoff)
        discard; // MASK: alpha test
    float metal = modelU.metallic * mr.b;
    float rough = clamp(modelU.roughness * mr.g, 0.04, 1.0);
    float a = max(rough * rough, 0.002); // glTF perceptual roughness -> GGX alpha; the floor keeps the D peak (1/(PI*a^2)) bounded
    a = sqrt(clamp(a * a + min(2.0 * variance, 0.18), 0.0, 1.0)); // normal-map variance widening
    vec3 F0 = mix(vec3(0.04), albedo, metal);

    const float sssMax = max(modelU.ssssWeight.x, max(modelU.ssssWeight.y, modelU.ssssWeight.z));
    // SSS: the albedo splits into a pre-scatter half (A^p — what the SSS pass blurs) and a
    // post-scatter half (A^(1-p) — re-applied after the blur); p = 0 keeps the pigment fully
    // sharp, p = 1 is the old full-blur behavior. Non-SSS: both halves are identity.
    vec3 albSss = sssMax > 0.0 ? pow(albedo, vec3(modelU.ssssSplit)) : albedo;

    vec3 R = reflect(-V, Nv);
    vec3 irr = texture(envIrradiance, Nv).rgb;
    vec3 prefilt = textureLod(envPrefilter, R, rough * 4.0).rgb;
    vec3 specF = fSchlick(F0, NoV);
    vec3 indirectDiffuse = irr * albSss * (1.0 - metal) * ubo.envIntensity / PI;
    vec3 indirectSpecular = prefilt * specF * ubo.envIntensity;

    // the diff/spec are accumulated separately: the glass scales the diffuse by (1 - refraction)
    vec3 diffSum = indirectDiffuse;
    vec3 specSum = indirectSpecular;
    for (int i = 0; i < MAX_LIGHTS; ++i) {
        if (i >= lts.count)
            break;
        Light li = lts.lights[i];
        if (li.onNearFar.x < 0.5)
            continue;
        vec3 Ld = li.posIntensity.xyz - vWorldPos;
        float d2 = dot(Ld, Ld);
        float dist = sqrt(d2);
        vec3 L = Ld / max(dist, 1e-4);
        // terminator: hard-gate on the geometric normal; a bump tilted away from the
        // light fades to the soft floor instead of a hard dark speck
        if (dot(Ngeo, L) <= 0.0)
            continue;
        float NoL = max(dot(N, L), 1e-4);
        vec3 H = normalize(V + L);
        float NoH = max(dot(N, H), 0.0);
        float VoH = max(dot(V, H), 0.0);
        vec3 F = fSchlick(F0, VoH);
        // vSmith is G/4 (like Godot's V_GGX), so the Cook-Torrance 4*NoL*NoV factor is already
        // included: the final NoL * spec below supplies the NoL, no extra division (dividing by
        // 4*NoL*NoH double-counted and diverged at grazing, producing fireflies)
        // Karis sphere-light widening: widen the lobe by the light's angular radius
        // (consistent with the PCSS penumbra) and rescale for energy; also removes
        // the sub-pixel highlight shimmer and keeps spec out of the fp16 inf range
        float aL = clamp(a + li.colorRadius.w / (3.0 * max(dist, 1e-3)), 0.0, 1.0);
        float norm = (a / aL) * (a / aL);
        vec3 spec = dGGX(NoH, aL) * vSmith(NoV, NoL, a) * F * norm;
        vec3 kd = (1.0 - F) * (1.0 - metal);
        vec3 diff = kd * albSss / PI;
        float shadow = pcssShadow(Ngeo, L, dist, li, i);
        vec3 radiance = li.colorRadius.xyz * li.posIntensity.w / max(d2, 0.01);
        diffSum += radiance * NoL * diff * shadow;
        specSum += radiance * NoL * spec * shadow;
    }

    // the sun: a directional source with no distance falloff. Its disc feeds the same Karis
    // lobe-widening the point lights use (a zero-width source shimmers on smooth surfaces), and
    // one PCSS lookup drives both the diffuse and the specular term
    if (sunU.sunOn > 0.5) {
        vec3 Ls = normalize(-sunU.sunDir);
        if (dot(Ngeo, Ls) > 0.0) {
            float NoLs = max(dot(N, Ls), 1e-4);
            vec3 Hs = normalize(V + Ls);
            vec3 Fs = fSchlick(F0, max(dot(V, Hs), 0.0));
            float aS = clamp(a + sunU.sunAngularRadius / 3.0, 0.0, 1.0);
            vec3 specS = dGGX(max(dot(N, Hs), 0.0), aS) * vSmith(NoV, NoLs, a) * Fs * (a / aS) * (a / aS);
            vec3 radS = sunU.sunColor * sunShadowFactor(vWorldPos, Ngeo, Ls);
            diffSum += radS * NoLs * ((1.0 - Fs) * (1.0 - metal) * albSss / PI);
            specSum += radS * NoLs * specS;
        }
    }

    // glass: a refracted ray (manual Snell, ior from the material, deviation scaled by
    // refStrength to compensate the flat-screen approximation on a curved refractor) projected to
    // a screen uv (y-sign corrected), weighted by the dielectric ior fresnel; the hard occlusion
    // test (with a tolerance for the thin shell + content gap) keeps the transmission only when
    // the hit is not clearly in front of the fragment; the refraction field (0..1) scales the
    // transmission energy; an off-screen or backwards ray falls back to the environment
    vec3 trans = vec3(0.0);
    float refAmount = modelU.refraction * texture(texTransmission, uvT).g;
    if (refAmount > 0.0) {
        float refEnergy = refAmount;
        diffSum *= 1.0 - refEnergy;
        vec3 pV = (ubo.view * vec4(vWorldPos, 1.0)).xyz;
        vec3 viewN = normalize((ubo.view * vec4(N, 0.0)).xyz);
        // manual Snell (cosI = -dot(IV, N)): the true identity at ior = 1.0 and the correct
        // bend otherwise. The built-in refract() is not the identity at eta = 1 under the
        // "normal faces the ray" convention (dot < 0), so it is avoided here.
        float eta = 1.0 / modelU.ior;
        vec3 straight = normalize(pV);
        float cI = -dot(viewN, straight);
        float cosT2 = 1.0 - eta * eta * (1.0 - cI * cI);
        // refraction strength: scales the bend found by the march below (1.0 = the physical offset)
        const float refStrength = 1.0;
        vec3 refDir;
        if (cosT2 > 0.0) {
            refDir = eta * straight + (eta * cI - sqrt(cosT2)) * viewN;
        } else {
            refDir = vec3(0.0); // total internal reflection
        }
        if (dot(refDir, refDir) < 1e-8)
            refDir = straight; // degenerate (TIR or back face): straight through
        float iorF = (modelU.ior - 1.0) / (modelU.ior + 1.0);
        iorF *= iorF;
        vec3 refF = fSchlick(vec3(iorF), NoV);
        // March the refracted ray against sceneDepth and sample the surface it reaches. Projecting the
        // direction alone (the previous approach) is equivalent to putting the screen one metre behind the
        // fragment, so the displacement stayed fixed in pixels while the object shrank with distance: a
        // 24 mm eyeball across the room bent by more than its own diameter and the sample walked off the
        // silhouette onto the background. Sampling the surface the ray actually arrives at makes the offset
        // what physics says it is - thickness * tan(deviation) - so it falls off with distance on its own.
        vec2 straightUv = viewToUv(pV);
        vec2 refUv = straightUv;
        float hitD = depthToDist(textureLod(sceneDepth, straightUv, 0.0).r);
        bool inScreen = refDir.z < 0.0;
        if (inScreen) {
            float t = 0.0;
            for (int i = 0; i < 6; ++i) {
                vec3 q = pV + refDir * t;
                vec2 uv = viewToUv(q);
                if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) {
                    inScreen = false;
                    break;
                }
                refUv = uv;
                hitD = depthToDist(textureLod(sceneDepth, uv, 0.0).r);
                float adv = (hitD + q.z) / -refDir.z; // metres along the ray to that surface
                if (adv <= 0.002) break;              // arrived: this is the hit
                t += min(adv, 1.0) * 0.85;            // advance, leaving a margin to step on it
            }
        }
        refUv = mix(straightUv, refUv, refStrength);
        if (inScreen) {
            // reconstruct the hit's true view-space position (that pixel's frustum tan - the refracted ray
            // and the pixel ray only coincide near the screen centre) and keep the transmission only when
            // the hit is not clearly in front of the fragment.
            vec3 hit = vec3(mix(ubo.frustum.x, ubo.frustum.y, refUv.x),
                           mix(ubo.frustum.z, ubo.frustum.w, refUv.y),
                           -1.0) * hitD;
            float see = step(-0.01, dot(hit - pV, refDir));
            vec3 refCol = textureLod(sceneColor, refUv, rough * 8.0).rgb;
            trans += (1.0 - refF) * see * (1.0 - metal) * refEnergy * refCol;
        } else { // off-screen or backwards ray: the environment, sampled in the refracted direction
            vec3 refCol = textureLod(envPrefilter, refDir, rough * 4.0).rgb * ubo.envIntensity;
            trans += (1.0 - refF) * (1.0 - metal) * refEnergy * refCol;
        }
    }

    // the pre-scatter half (glass-scaled, like the color) is what the SSS pass blurs; the post
    // half is re-applied by the vertical pass: result = sharp + post * blur(pre) — the light is
    // blurred, the pigment stays sharp
    vec3 postHalf = sssMax > 0.0 ? pow(albedo, vec3(1.0 - modelU.ssssSplit)) : vec3(1.0);
    vec3 color = diffSum * postHalf + specSum + trans;
    color += modelU.emissive * texture(emissiveTex, uvT).rgb; // unlit HDR emission, tonemapped with the rest
    // opaque pass: the alpha is the max ssssWeight side channel (the background clears to 0); the
    // transparent pass: the alpha is the blend factor (the glass self-composites over the scene)
    outColor = vec4(color, passU.passId < 0.5 ? sssMax : alpha);
    outDiff = passU.passId < 0.5 ? vec4(diffSum, sssMax) : vec4(0.0);
    outPost = passU.passId < 0.5 ? vec4(postHalf, 0.0) : vec4(0.0);
    outW = passU.passId < 0.5 ? vec4(modelU.ssssWeight * modelU.ssssScale, 1.0) : vec4(0.0); // the per-material scale multiplies the per-channel weights
}
