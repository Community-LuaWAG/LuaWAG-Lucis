#version 330 core
// =============================================================================
//  Project/shaders/composite_identity.glsl —— 合成 shader 示例：恒等
//
//  【是什么】C-015 的示例合成 shader：把光图乘曝光后原样输出。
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
    // v_uv 覆盖渲染盒；u_light_uv 把它映射到光图 UV（与场景 shader 同一套）。
    vec2 light_uv = v_uv * u_light_uv.xy + u_light_uv.zw;
    vec3 light = texture(u_light, light_uv).rgb;
    frag_color = vec4(light * u_exposure, 1.0);
}
