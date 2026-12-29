#version 330 core
// light_sample_uv.glsl —— C-014 验收夹具：用契约推荐的 gl_FragCoord/u_box 公式采样 u_light。
// 与 light_sample_test.glsl 的区别：不依赖 v_uv 覆盖整屏，任意大小四边形都按渲染盒取样。
in vec2 v_uv;
uniform sampler2D u_light;
uniform vec4 u_light_uv;
uniform vec4 u_box;
out vec4 frag_color;

void main() {
    vec2 render_uv = (gl_FragCoord.xy - u_box.xy) / u_box.zw;
    vec2 light_uv = render_uv * u_light_uv.xy + u_light_uv.zw;
    frag_color = vec4(texture(u_light, light_uv).rgb, 1.0);
}
