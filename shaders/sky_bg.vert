#version 450
// Fullscreen triangle for the sky background. It carries no varyings: sky_bg.frag rebuilds the view ray from
// gl_FragCoord, the same way fog_inject.comp does, so nothing can drift between the two.

void main() {
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
