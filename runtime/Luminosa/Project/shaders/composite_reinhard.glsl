#version 330 core
// =============================================================================
//  Project/shaders/composite_reinhard.glsl —— 合成 shader 示例：Reinhard
//
//  【是什么】C-015 的示例合成 shader：x / (1 + x) 的 Reinhard 色调映射。
//  【不是默认值】引擎不内置任何合成公式；脚本必须显式 load_composite。
//  【混合档】通常配 blend = "AddNoAlpha"（纯加法）；也可配别的档位。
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
    vec3 x = light * u_exposure;
    // Reinhard：负值保持，正值 x/(1+x)。
    vec3 mapped = sign(x) * (abs(x) / (1.0 + abs(x)));
    frag_color = vec4(mapped, 1.0);
}
