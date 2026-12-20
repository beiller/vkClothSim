#version 450
// Sky background: one fetch from the environment equirect per pixel, plus the sun disc drawn analytically.
// The disc cannot come from the equirect: at 1024x512 a physically sized sun is ~3 texels, which bilinear
// filtering smears into a faint smudge exactly where the eye expects the brightest thing on screen. Reflections
// and irradiance still get their sun from the baked texels.
//
// The view ray is rebuilt from gl_FragCoord with the same clip-to-view helper fog_inject.comp uses, so the sky,
// the fog froxels and the meshes agree on what a pixel means. The four colour outputs match the scene render
// pass's attachments; a sky pixel has no subsurface scatter, so the SSS buffers stay cleared.

layout(location = 0) out vec4 outColor;
layout(location = 1) out vec4 outDiff;
layout(location = 2) out vec4 outW;
layout(location = 3) out vec4 outPost;

layout(binding = 0) uniform sampler2D equirect;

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
    vec4 pad2; // sssCurvScale plus its padding: a bare vec3 here would re-align and shift invView
    mat4 invView;
} ubo;

// std430: must match SkyBgPc in src/vk/ubos.hpp
layout(push_constant, std430) uniform Pc {
    vec3 sunDir;        // direction the light travels; the disc sits at -sunDir
    float exposure;     // Sky.luminance
    vec3 sunColor;      // SunLight.color * SunLight.intensity
    float sunDiscMul;
    float angularRadius;
    float pad0;
    float pad1;
    float pad2;
} pc;

const float PI = 3.14159265;

// Same as mesh_frag's and fog_inject's: signed frustum tangents make this exact for asymmetric VR frustums.
vec3 clipToView(vec2 clip, float dist) {
    vec4 f = ubo.frustum;
    return vec3(((f.x + f.y) + clip.x * (f.y - f.x)) * 0.5 * dist,
                ((f.z + f.w) + clip.y * (f.w - f.z)) * 0.5 * dist, -dist);
}

// The exact forward of env_cube.comp's dirToEquirect: the background and the lighting cubes are the same picture.
vec2 dirToEquirect(vec3 dir) {
    float phi = atan(dir.z, dir.x);
    float theta = asin(clamp(dir.y, -1.0, 1.0));
    return vec2(phi / (2.0 * PI) + 0.5, 0.5 - theta / PI);
}

void main() {
    // Same convention as fog_inject: framebuffer row 0 is up, so clip.y = +1 is the bottom of the view and lands
    // on frustum.w (tanD), pointing down.
    vec2 clip = 2.0 * (gl_FragCoord.xy / ubo.screenSize) - 1.0;
    vec3 dir = normalize((ubo.invView * vec4(clipToView(clip, 1.0), 0.0)).xyz);
    vec3 col = texture(equirect, dirToEquirect(dir)).rgb;
    if (pc.sunDiscMul > 0.0) {
        float ang = acos(clamp(dot(dir, -normalize(pc.sunDir)), -1.0, 1.0));
        float r = max(pc.angularRadius, 0.0035);
        // Screen-space antialiasing: the disc edge is one pixel wide rather than a hard geometric cutoff.
        float px = r * 0.06;
        col += pc.sunColor * (pc.sunDiscMul * 2600.0) * (1.0 - smoothstep(r - px, r + px, ang));
    }
    outColor = vec4(col * pc.exposure, 1.0);
    outDiff = vec4(0.0);
    outW = vec4(0.0);
    outPost = vec4(0.0);
}
