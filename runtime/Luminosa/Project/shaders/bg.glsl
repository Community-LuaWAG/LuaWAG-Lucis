#version 330 core
// =============================================================================
//  Project/shaders/bg.glsl —— 光池实机测试背景
//
//  【为什么需要它】
//    光池测试本身不依赖背景；但画面全黑会让“引擎有没有在跑”难以判断。
//    这里画一个简单的渐变 + 光斑，让实机测试有可见输出。
//
//  【它不是光照】
//    这只是普通场景 shader（走 Lumi.Basic.shader 的自定义 shader 路径），
//    不是光 shader，也不参与光图。光图由 wag.light 的 light.vs/light.fs
//    画；本文件只是背景。
//
//  【uniform 约定（来自 Lumi.Basic.shader）】
//    v_uv          0..1 覆盖这个四边形
//    v_color       顶点色（本例白）
//    u_params.x    脚本传入的秒数（这里不使用）
// =============================================================================

in vec2 v_uv;
in vec4 v_color;
uniform sampler2D u_texture;
uniform float u_time;
uniform vec2 u_resolution;
uniform vec4 u_box;
uniform vec4 u_params;
out vec4 frag_color;

void main() {
    // 垂直渐变：上暗下亮，便于看出画面上下方向正确。
    vec3 top = vec3(0.03, 0.04, 0.07);
    vec3 bottom = vec3(0.20, 0.24, 0.30);
    vec3 col = mix(bottom, top, v_uv.y);

    // 一点中心光斑，证明背景在渲染（与光照无关）。
    vec2 c = v_uv - vec2(0.5, 0.5);
    float glow = exp(-dot(c, c) * 18.0);
    col += vec3(0.20, 0.24, 0.30) * glow;

    frag_color = vec4(col, 1.0);
}
