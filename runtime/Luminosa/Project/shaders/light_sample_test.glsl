#version 330 core
// =============================================================================
//  Project/shaders/light_sample_test.glsl —— C-014 场景 shader 受光采样自检
//
//  【用途】WAG_LIGHT_SELFTEST=1 时，光通道把一盏光画进光图后，自检用这个
//  自定义场景 shader 采样 u_light 并输出，再读回中心像素确认非零。
//  【不是示例】它只用于验证 u_light 的绑定与 u_light_uv 变换。
// =============================================================================

in vec2 v_uv;
uniform sampler2D u_light;
uniform vec4 u_light_uv;
out vec4 frag_color;

void main() {
    vec2 light_uv = v_uv * u_light_uv.xy + u_light_uv.zw;
    frag_color = vec4(texture(u_light, light_uv).rgb, 1.0);
}
