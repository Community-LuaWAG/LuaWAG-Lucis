#version 330 core
// Debug board light shader v2: soft radial light + mask + gobo + params.
uniform sampler2D u_mask;
uniform sampler2D u_band_mask;
uniform sampler2D u_gobo;
uniform sampler2D u_katakoruphos;
uniform sampler2D u_mask_color;
uniform vec2 u_mask_size;
uniform vec4 u_light_space;
uniform vec4 u_band_space;

in vec2 v_world;
in vec2 v_corner;
flat in vec2 v_center;
flat in vec2 v_size;
flat in vec4 v_color;
flat in float v_intensity;
flat in vec2 v_soft_falloff;
flat in float v_shape;
flat in vec4 v_params0;
flat in vec4 v_params1;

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

    // C-016: gobo texture sampled by the light quad corner.
    // C-018: occluder colour mask sampled by light-map UV (RGB).
    vec2 luv = (v_world - u_light_space.xy) / u_light_space.zw;
    vec3 col = v_color.rgb * v_intensity * fall * att;
    col *= texture(u_gobo, v_corner).rgb;
    col *= texture(u_mask_color, luv).rgb;

    // C-012/C-019: normal buffer (unit 3, same rect as light map).
    // A=0 => no normal data, keep the formula without a normal term.
    // A=1 => decode n = rgb*2-1 and apply N·L with the light direction.
    vec4 nbuf = texture(u_katakoruphos, luv);
    if (nbuf.a > 0.5) {
        vec3 n = nbuf.rgb * 2.0 - 1.0;
        // 2D: light direction toward the light; keep z strong so the flat
        // normal (0,0,1) stays neutral instead of darkening the scene.
        vec2 delta = v_center - v_world;
        float dist = length(delta);
        vec2 ld = (dist > 0.0001) ? delta / dist : vec2(0.0);
        vec3 L = normalize(vec3(ld * 0.25, 1.0));
        // Normalize by L.z so (0,0,1) gives exactly 1.0; a normal tilted
        // toward the light brightens up to 1/L.z, away from it goes to 0.
        col *= max(dot(n, L), 0.0) / max(L.z, 0.0001);
    }

    frag = vec4(col, 1.0);
}
