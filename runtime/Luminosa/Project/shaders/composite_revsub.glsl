#version 330 core
// =============================================================================
//  Project/shaders/composite_revsub.glsl —— 合成 shader 示例：反透光（RevSub）
//
//  【它演示什么】blend = "RevSub" 的公式是 `src·a − dst·(1−a)`，其中 a 是
//  本 shader 输出的 alpha（见 renderer.cpp 的混合表）。示例输出 a=0.5：
//  结果 = 0.5·(light·exposure) − 0.5·scene。
//  【不是默认值】引擎不内置任何合成公式；脚本必须显式 load_composite。
// =============================================================================

in vec2 v_uv;
uniform sampler2D u_light;
uniform vec2 u_light_size;
uniform vec4 u_light_uv;
uniform float u_exposure;
uniform vec2 u_resolution;
uniform vec4 u_box;
out vec4 frag_color;

void main() {
    vec2 light_uv = v_uv * u_light_uv.xy + u_light_uv.zw;
    vec3 light = texture(u_light, light_uv).rgb;
    frag_color = vec4(light * u_exposure, 0.5);
}
