#version 330 core
// =============================================================================
//  Project/shaders/composite_soft_knee.glsl —— 合成 shader 示例：软膝
//
//  【是什么】C-015 的示例合成 shader：曝光后用 1 - exp(-x) 做高光压缩，
//  避免过曝硬截断。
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
    // 软膝：负值保持（黑光/减光），正值用 1-exp(-x) 压缩。
    vec3 compressed = sign(x) * (1.0 - exp(-abs(x)));
    frag_color = vec4(compressed, 1.0);
}
