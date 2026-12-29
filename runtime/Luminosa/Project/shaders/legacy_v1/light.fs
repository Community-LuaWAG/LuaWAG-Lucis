#version 330 core
// legacy_v1/light.fs —— 旧 v1 光 shader 兼容性测试夹具（C-019）
// 不声明 u_gobo / u_mask_color / u_katakoruphos / a_params0/1；
// 引擎对 location=-1 的 uniform / 属性应跳过，行为与升级前一致。
uniform sampler2D u_mask;
uniform sampler2D u_band_mask;
uniform vec2 u_mask_size;
uniform vec4 u_light_space;
uniform vec4 u_band_space;

in vec2 v_world;
flat in vec2 v_center;
flat in vec2 v_size;
flat in vec4 v_color;
flat in float v_intensity;
flat in vec2 v_soft_falloff;
flat in float v_shape;

out vec4 frag;

void main() {
    float radius = max(v_size.x * 0.5, 0.001);
    float d = length(v_world - v_center);
    if (d > radius) discard;

    float t = clamp(d / radius, 0.0, 1.0);
    float fall = 1.0 - smoothstep(0.0, 1.0, t);
    fall *= fall;

    float att = 1.0;
    if (v_shape >= 9.0) {
        vec2 buv = (v_world - u_band_space.xy) / u_band_space.zw;
        att *= texture(u_band_mask, buv).r;
    }
    for (int i = 1; i <= 48; ++i) {
        vec2 p = mix(v_world, v_center, float(i) / 48.0);
        vec2 muv = (p - u_light_space.xy) / u_light_space.zw;
        vec4 m = texture(u_mask, muv);
        att *= (1.0 - m.r * (1.0 - m.b));
        if (att < 0.02) { att = 0.0; break; }
    }

    vec3 col = v_color.rgb * v_intensity * fall * att;
    frag = vec4(col, 1.0);
}
