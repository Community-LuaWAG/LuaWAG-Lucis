// =============================================================================
//  draw/light/accept.cpp —— 光照验收闭环自检（WAG_LIGHT_ACCEPT_SELFTEST=1）
//
//  【它补什么】C-014 / C-015 / C-019 / C-021 / C-022 的画面级验收：
//    · 旧 v1 光 shader 仍可加载并渲染（未声明 v2 uniform/属性被忽略）；
//    · band 隔离下，场景 shader 的 u_light 各采样本带光图；
//    · 自定义 light space 不偏（u_light_uv / light.read 与 world→map 一致）；
//    · 合成档位：软膝、MulAlpha、RevSub 的真实像素结果；曝光只作用一次；
//    · light.read 在 band 隔离下读到各自光图；
//    · light.cast 的几何命中与遮蔽图 / 光图遮挡一致；
//    · 法线方向：+X 法线朝光更亮、背光变暗，+Z 默认法线保持中性。
//
//  【它不是正式帧】在 begin_frame 的临时自检链里跑，跑完恢复现场。
// =============================================================================

#include "draw/renderer.hpp"

#include "draw/gl_api.hpp"
#include "error/error.hpp"
#include "log/log.hpp"

#if defined(WAG_HAVE_SDL3)
#include <SDL3/SDL_opengl.h>
#endif

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

namespace wag::draw {

void renderer::debug_light_accept_selftest_() {
    static bool done = false;
    if (done) {
        return;
    }
    const char* env = std::getenv("WAG_LIGHT_ACCEPT_SELFTEST");
    if (env == nullptr || env[0] == '\0' || env[0] == '0') {
        return;
    }
    done = true;

    // ---- 保存现场（自检结束后恢复，避免污染正式帧 / Project 测试）----
    const space::rect saved_light_space = light_space_;
    const bool saved_light_explicit = light_space_explicit_;
    const bool saved_light_initialized = light_space_initialized_;
    const float saved_exposure = exposure_;
    const std::vector<draw_item> saved_items = draw_items_;
    const std::vector<vertex> saved_verts = frame_vertices_;
    const std::uint64_t saved_counter = creation_counter_;
    const std::uint32_t saved_commits = frame_commits_;
    const std::uint64_t saved_fill = frame_fill_px_;
    const double saved_cpu_ms = frame_light_cpu_ms_;
    const double saved_mask_ms = frame_light_mask_ms_;
    const double saved_comp_ms = frame_light_composite_ms_;
    const bool saved_warned_lights = warned_light_count_;
    const bool saved_warned_fill = warned_fill_;
    const bool saved_warned_commits = warned_commits_;
    const bool saved_warned_textures = warned_textures_;
    const bool saved_over_lights = new_over_lights_;
    const bool saved_over_fill = new_over_fill_;
    const bool saved_over_commits = new_over_commits_;
    const bool saved_over_textures = new_over_textures_;
    const std::uint32_t saved_textures = frame_light_textures_;
    const std::vector<gl_api::uint_t> saved_tex_ids = frame_light_texture_ids_;
    const std::uint32_t saved_reads = frame_light_reads_;
    const std::uint32_t saved_casts = frame_light_casts_;
    const bool saved_warned_reads = warned_light_reads_;
    const bool saved_warned_casts = warned_light_casts_;

    std::string err;
    if (!light_load_shader("Luminosa/Project/shaders", err)) {
        fail_internal("验收自检：加载 v2 光 shader 失败（" + err + "）");
    }
    if (!light_load_composite(
            "Luminosa/Project/shaders/composite_identity.glsl",
            blend_state::add_no_alpha, err)) {
        fail_internal("验收自检：加载恒等合成 shader 失败（" + err + "）");
    }

    const char* base = "Luminosa/Project/";
    const std::uint64_t white = load_image_from_file(
        "accept_white", (std::string(base) + "white.png").c_str());
    const std::uint64_t gobo = load_image_from_file(
        "accept_gobo", (std::string(base) + "gobo_checker.png").c_str());
    const std::uint64_t n_x = load_image_from_file(
        "accept_nx", (std::string(base) + "normal_x.png").c_str());
    const std::uint64_t n_z = load_image_from_file(
        "accept_nz", (std::string(base) + "normal_z.png").c_str());
    if (white == 0 || gobo == 0 || n_x == 0 || n_z == 0) {
        log::record("light", "验收自检：资源加载失败，跳过");
        return;
    }

    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, static_cast<int>(scene_target_.w),
               static_cast<int>(scene_target_.h));
    auto clear_scene = [&](float r, float g, float b) {
        glClearColor(r, g, b, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    };
    auto read_scene = [&](int x, int y, unsigned char out[4]) {
        glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, out);
    };
    auto read_scene_f = [&](int x, int y, float out[4]) {
        glReadPixels(x, y, 1, 1, GL_RGBA, GL_FLOAT, out);
    };
    auto read_light_f = [&](int x, int y, float out[4]) {
        bind_render_target_(light_map_);
        glReadPixels(x, y, 1, 1, GL_RGBA, GL_FLOAT, out);
        unbind_render_target_();
    };
    auto read_mask = [&](int x, int y, unsigned char out[4]) {
        bind_render_target_(occluder_mask_);
        glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, out);
        unbind_render_target_();
    };
    const int cx = static_cast<int>(frame_box_[0] + frame_box_[2] * 0.5f);
    const int cy = static_cast<int>(frame_box_[1] + frame_box_[3] * 0.5f);

    // 世界坐标 → 场景目标像素（与 u_box / u_light_uv 同一套 render_space_）。
    auto scene_px = [&](float wx, float wy, int& px, int& py) {
        const double u = (static_cast<double>(wx) - render_space_.l) /
                         render_space_.w;
        const double v = (static_cast<double>(wy) - render_space_.b) /
                         render_space_.h;
        px = static_cast<int>(frame_box_[0] + u * frame_box_[2]);
        py = static_cast<int>(frame_box_[1] + v * frame_box_[3]);
    };
    // 世界坐标 → 光图 / 遮蔽图像素（与 light_space_ 同一套映射）。
    auto map_px = [&](float wx, float wy, int w, int h, int& px, int& py) {
        const double u = (static_cast<double>(wx) - light_space_.l) /
                         light_space_.w;
        const double v = (static_cast<double>(wy) - light_space_.b) /
                         light_space_.h;
        px = static_cast<int>(u * static_cast<double>(w));
        py = static_cast<int>(v * static_cast<double>(h));
    };

    // 画全屏场景 shader（自定义 shader 的顶点是整帧像素）。
    auto draw_fullscreen_shader = [&](std::uint32_t sh) {
        set_shader(sh);
        const float w = frame_pixel_[0];
        const float h = frame_pixel_[1];
        vertex v[4];
        v[0] = vertex{0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0xFFFFFFFFu};
        v[1] = vertex{w, 0.0f, 0.0f, 1.0f, 1.0f, 0xFFFFFFFFu};
        v[2] = vertex{w, h, 0.0f, 1.0f, 0.0f, 0xFFFFFFFFu};
        v[3] = vertex{0.0f, h, 0.0f, 0.0f, 0.0f, 0xFFFFFFFFu};
        draw_vertices(0, 0, 0.0, v, 4);
        sort_and_emit_draws_();
        reset_shader();
    };

    // 清空本帧提交集合与临时 band，便于每项独立。
    auto reset_frame_light_state = [&]() {
        light_frame_.clear();
        lights_.clear();
        bands_.clear();
    };

    // =========================================================================
    //  ① 旧 v1 shader 兼容（C-019）：加载 legacy_v1，渲染仍出光；
    //     v1 不声明 u_gobo ⇒ 设了 gobo 的输出与无 gobo 相同。
    // =========================================================================
    {
        const bool v1_loaded =
            light_load_shader("Luminosa/Project/shaders/legacy_v1", err);
        if (!v1_loaded) {
            log::record("light", log::format(
                "验收自检", "FAIL：旧 v1 shader 加载失败（" + err + "）"));
        } else {
            auto render_v1 = [&](std::uint64_t gobo_handle,
                                 unsigned char out[4]) {
                reset_frame_light_state();
                clear_scene(0.0f, 0.0f, 0.0f);
                light::light l;
                l.x = 0.0f;
                l.y = 0.0f;
                l.radius = 600.0f;
                l.color = 0xFFFFFFFFu;
                l.intensity = 2.0f;
                l.layer = 0;
                l.softness = 0.0f;
                l.falloff = 1.0f;
                l.gobo = gobo_handle;
                const std::uint64_t h = light_pool_.spawn(l);
                light::submit_error serr;
                light_submit(&h, 1, serr);
                lights_ = resolve_submitted_lights_();
                render_light_pass_();
                read_scene(cx, cy, out);
                light_pool_.kill(h);
                reset_frame_light_state();
            };
            unsigned char plain[4] = {0, 0, 0, 0};
            unsigned char with_gobo[4] = {0, 0, 0, 0};
            render_v1(0, plain);
            render_v1(gobo, with_gobo);
            const bool v1_ok = plain[0] > 20 &&
                               std::abs(static_cast<int>(plain[0]) -
                                        static_cast<int>(with_gobo[0])) <= 2;
            log::record("light", log::format(
                "验收自检",
                v1_ok ? "PASS：旧 v1 shader 可加载渲染，未声明的 v2 输入被忽略"
                      : "FAIL：旧 v1 shader 渲染不对或 gobo 影响了 v1 输出"));
        }
        // 恢复 v2 光 shader。
        if (!light_load_shader("Luminosa/Project/shaders", err)) {
            fail_internal("验收自检：恢复 v2 光 shader 失败（" + err + "）");
        }
    }

    // =========================================================================
    //  ② band 隔离（C-014 / C-021）：两条带各一盏灯；u_light 采样与 light.read
    //     分别读到各自光图。
    // =========================================================================
    {
        const std::uint32_t sample_sh = load_shader(
            "accept_sample", "Luminosa/Project/shaders/light_sample_uv.glsl");
        if (!light_band_declare("accept_a", 930000, 930000, err) ||
            !light_band_declare("accept_b", 930001, 930001, err)) {
            fail_internal("验收自检：声明 band 失败（" + err + "）");
        }
        light::light red;
        red.x = 0.0f;
        red.y = 0.0f;
        red.radius = 600.0f;
        red.color = 0xFFFF0000u;
        red.intensity = 2.0f;
        red.layer = 930000;
        red.softness = 0.0f;
        red.falloff = 1.0f;
        const std::uint64_t red_h = light_pool_.spawn(red);
        light::light blue = red;
        blue.color = 0xFF0000FFu;
        blue.layer = 930001;
        const std::uint64_t blue_h = light_pool_.spawn(blue);
        const std::uint64_t hs[2] = {red_h, blue_h};
        light::submit_error serr;
        light_submit(hs, 2, serr);

        // 带 A：红光；读 light.read 与场景 shader 的 u_light。
        light_commit("accept_a", err);
        float rgb[3] = {0.0f, 0.0f, 0.0f};
        light_read(0.0f, 0.0f, rgb);
        const bool read_a_ok = (rgb[0] > 0.5f && rgb[2] < 0.05f);
        clear_scene(0.0f, 0.0f, 0.0f);
        draw_fullscreen_shader(sample_sh);
        unsigned char a_px[4] = {0, 0, 0, 0};
        read_scene(cx, cy, a_px);
        const bool sample_a_ok = (a_px[0] > 200 && a_px[2] < 40);

        // 带 B：蓝光；读 light.read 与场景 shader 的 u_light。
        light_commit("accept_b", err);
        light_read(0.0f, 0.0f, rgb);
        const bool read_b_ok = (rgb[2] > 0.5f && rgb[0] < 0.05f);
        clear_scene(0.0f, 0.0f, 0.0f);
        draw_fullscreen_shader(sample_sh);
        unsigned char b_px[4] = {0, 0, 0, 0};
        read_scene(cx, cy, b_px);
        const bool sample_b_ok = (b_px[2] > 200 && b_px[0] < 40);

        const bool ok = read_a_ok && sample_a_ok && read_b_ok && sample_b_ok;
        log::record("light", log::format(
            "验收自检",
            ok ? "PASS：band 隔离下 u_light 与 light.read 各读本带光图"
               : "FAIL：band 隔离采样或 light.read 不对"));
        light_pool_.kill(red_h);
        light_pool_.kill(blue_h);
        reset_frame_light_state();
        unload_shader("accept_sample");
    }

    // =========================================================================
    //  ③ 自定义 light space（C-014 / C-015 / C-021）：合成与 u_light 都不偏。
    // =========================================================================
    {
        const space::rect saved_render = render_space_;
        const space::rect custom{
            saved_render.l + saved_render.w * 0.25,
            saved_render.b + saved_render.h * 0.25,
            saved_render.w * 0.5,
            saved_render.h * 0.5};
        light_set_space(custom);
        const float wx = static_cast<float>(custom.l + custom.w * 0.75);
        const float wy = static_cast<float>(custom.b + custom.h * 0.5);
        const float wx_dark = static_cast<float>(custom.l + custom.w * 0.25);
        int sx = 0;
        int sy = 0;
        int dx = 0;
        int dy = 0;
        scene_px(wx, wy, sx, sy);
        scene_px(wx_dark, wy, dx, dy);

        reset_frame_light_state();
        if (!light_band_declare("accept_space", 930010, 930010, err)) {
            fail_internal("验收自检：声明自定义空间 band 失败（" + err + "）");
        }
        clear_scene(0.0f, 0.0f, 0.0f);
        light::light l;
        l.x = wx;
        l.y = wy;
        l.radius = static_cast<float>(custom.w * 0.15);
        l.color = 0xFFFFFFFFu;
        l.intensity = 2.0f;
        l.layer = 930010;
        l.softness = 0.0f;
        l.falloff = 1.0f;
        const std::uint64_t h = light_pool_.spawn(l);
        light::submit_error serr;
        light_submit(&h, 1, serr);
        light_commit("accept_space", err);

        // 合成结果：光应落在 wx/wy 对应的屏幕位置，而不是偏移位置。
        unsigned char bright[4] = {0, 0, 0, 0};
        unsigned char dark[4] = {0, 0, 0, 0};
        read_scene(sx, sy, bright);
        read_scene(dx, dy, dark);
        const bool composite_ok = (bright[0] > 50 && dark[0] < 20);

        // light.read 与场景 shader 的 u_light 都不偏。
        float rgb[3] = {0.0f, 0.0f, 0.0f};
        light_read(wx, wy, rgb);
        const bool read_ok = (rgb[0] > 0.2f);
        const std::uint32_t sample_sh = load_shader(
            "accept_sample", "Luminosa/Project/shaders/light_sample_uv.glsl");
        clear_scene(0.0f, 0.0f, 0.0f);
        draw_fullscreen_shader(sample_sh);
        unsigned char sample[4] = {0, 0, 0, 0};
        read_scene(sx, sy, sample);
        const bool sample_ok = (sample[0] > 50);

        const bool ok = composite_ok && read_ok && sample_ok;
        log::record("light", log::format(
            "验收自检",
            ok ? "PASS：自定义 light space 下合成 / u_light / light.read 不偏"
               : "FAIL：自定义 light space 出现偏移"));
        light_pool_.kill(h);
        reset_frame_light_state();
        unload_shader("accept_sample");
        light_space_ = saved_light_space;
        light_space_explicit_ = saved_light_explicit;
        light_space_initialized_ = saved_light_initialized;
    }

    // =========================================================================
    //  ④ 合成档位（C-015）：软膝、MulAlpha、RevSub、曝光只乘一次。
    // =========================================================================
    {
        // 统一用一盏中心白光；光图中心值由渲染结果回读，避免依赖公式推导。
        auto run_composite = [&](const char* path, blend_state blend,
                                 float exposure, float intensity, float bg,
                                 float light_out[4], float scene_out[4]) {
            reset_frame_light_state();
            if (!light_load_composite(path, blend, err)) {
                fail_internal(std::string("验收自检：加载合成 shader 失败（") +
                              path + "：" + err + "）");
            }
            exposure_ = exposure;
            glClearColor(bg, bg, bg, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            if (!light_band_declare("accept_cmp", 930020, 930020, err)) {
                fail_internal("验收自检：声明合成测试 band 失败（" + err + "）");
            }
            light::light l;
            l.x = 0.0f;
            l.y = 0.0f;
            l.radius = 600.0f;
            l.color = 0xFFFFFFFFu;
            l.intensity = intensity;
            l.layer = 930020;
            l.softness = 0.0f;
            l.falloff = 1.0f;
            const std::uint64_t h = light_pool_.spawn(l);
            light::submit_error serr;
            light_submit(&h, 1, serr);
            light_commit("accept_cmp", err);
            read_light_f(light_map_.w / 2, light_map_.h / 2, light_out);
            read_scene_f(cx, cy, scene_out);
            light_pool_.kill(h);
            reset_frame_light_state();
        };

        // 软膝：与恒等对比，高光被压缩。
        float l_id[4] = {0, 0, 0, 0};
        float s_id[4] = {0, 0, 0, 0};
        run_composite("Luminosa/Project/shaders/composite_identity.glsl",
                      blend_state::add_no_alpha, 1.0f, 1.0f, 0.0f, l_id, s_id);
        float l_sk[4] = {0, 0, 0, 0};
        float s_sk[4] = {0, 0, 0, 0};
        run_composite("Luminosa/Project/shaders/composite_soft_knee.glsl",
                      blend_state::add_no_alpha, 1.0f, 1.0f, 0.0f, l_sk, s_sk);
        const float sk_expected = 1.0f - std::exp(-l_sk[0]);
        const bool soft_knee_ok =
            std::fabs(s_sk[0] - sk_expected) < 0.05f && s_sk[0] < s_id[0] - 0.1f;

        // 曝光只乘一次：identity + AddNoAlpha，exposure=0.5 时结果应为 L*0.5。
        float l_ex[4] = {0, 0, 0, 0};
        float s_ex[4] = {0, 0, 0, 0};
        run_composite("Luminosa/Project/shaders/composite_identity.glsl",
                      blend_state::add_no_alpha, 0.5f, 1.0f, 0.0f, l_ex, s_ex);
        const bool exposure_ok =
            std::fabs(s_ex[0] - l_ex[0] * 0.5f) < 0.05f;

        // MulAlpha：dst * srcColor；背景 0.5、光 0.5 ⇒ 0.25。
        float l_mul[4] = {0, 0, 0, 0};
        float s_mul[4] = {0, 0, 0, 0};
        run_composite("Luminosa/Project/shaders/composite_identity.glsl",
                      blend_state::mul_alpha, 1.0f, 0.5f, 0.5f, l_mul, s_mul);
        const float mul_expected = 0.5f * l_mul[0];
        const bool mul_ok = std::fabs(s_mul[0] - mul_expected) < 0.05f;

        // RevSub：示例 alpha=0.5，公式 = 0.5·src − 0.5·dst。
        float l_rev[4] = {0, 0, 0, 0};
        float s_rev[4] = {0, 0, 0, 0};
        run_composite("Luminosa/Project/shaders/composite_revsub.glsl",
                      blend_state::rev_sub, 1.0f, 0.5f, 0.25f, l_rev, s_rev);
        const float rev_expected = 0.5f * l_rev[0] - 0.5f * 0.25f;
        const bool rev_ok = std::fabs(s_rev[0] - rev_expected) < 0.05f;

        const bool ok = soft_knee_ok && exposure_ok && mul_ok && rev_ok;
        log::record("light", log::format(
            "验收自检",
            ok ? "PASS：软膝 / 曝光一次 / MulAlpha / RevSub 像素符合公式"
               : "FAIL：合成档位像素与公式不符"));
        if (!ok) {
            log::record("light", log::format(
                "验收自检",
                "细节：sk=" + std::to_string(s_sk[0]) + " exp=" +
                    std::to_string(sk_expected) + " id=" +
                    std::to_string(s_id[0]) + " ex=" +
                    std::to_string(s_ex[0]) + " mul=" +
                    std::to_string(s_mul[0]) + "/" +
                    std::to_string(mul_expected) + " rev=" +
                    std::to_string(s_rev[0]) + "/" +
                    std::to_string(rev_expected)));
        }
    }

    // =========================================================================
    //  ⑤ light.cast 与画面遮挡一致（C-022）：命中点遮蔽图有覆盖，
    //     未命中点无覆盖；光图对应点被挡暗。
    // =========================================================================
    {
        reset_frame_light_state();
        if (!light_occluders_new("accept_cast")) {
            log::record("light", "验收自检：遮挡者池已存在，跳过 cast 项");
        } else {
            light::occluder o;
            o.x = 150.0f;
            o.y = 0.0f;
            o.w = 40.0f;
            o.h = 300.0f;
            o.depth = 100;
            o.transmission = 0;
            o.color = 0xFFFFFFFFu;
            const std::uint64_t oh = light_occluders_spawn("accept_cast", o);
            light::cast_query q;
            q.from_x = 0.0f;
            q.from_y = 0.0f;
            q.to_x = 300.0f;
            q.to_y = 0.0f;
            q.depth = 255;
            const light::cast_hit hit = light_cast(q);
            light::cast_query miss = q;
            miss.to_x = 0.0f;
            miss.to_y = 300.0f;
            const light::cast_hit miss_hit = light_cast(miss);

            if (!light_band_declare("accept_cast_band", 930030, 930030, err)) {
                fail_internal("验收自检：声明 cast 测试 band 失败（" + err + "）");
            }
            clear_scene(0.0f, 0.0f, 0.0f);
            light::light l;
            l.x = 0.0f;
            l.y = 0.0f;
            l.radius = 600.0f;
            l.color = 0xFFFFFFFFu;
            l.intensity = 2.0f;
            l.layer = 930030;
            l.softness = 0.0f;
            l.falloff = 1.0f;
            const std::uint64_t h = light_pool_.spawn(l);
            light::submit_error serr;
            light_submit(&h, 1, serr);
            light_commit("accept_cast_band", err);

            int mx = 0;
            int my = 0;
            map_px(150.0f, 0.0f, occluder_mask_.w, occluder_mask_.h, mx, my);
            unsigned char mask_hit[4] = {0, 0, 0, 0};
            read_mask(mx, my, mask_hit);
            map_px(0.0f, 300.0f, occluder_mask_.w, occluder_mask_.h, mx, my);
            unsigned char mask_miss[4] = {0, 0, 0, 0};
            read_mask(mx, my, mask_miss);
            float behind[3] = {0.0f, 0.0f, 0.0f};
            float free_lit[3] = {0.0f, 0.0f, 0.0f};
            light_read(300.0f, 0.0f, behind);
            light_read(0.0f, 300.0f, free_lit);
            const bool ok = hit.blocked && !miss_hit.blocked &&
                            mask_hit[0] > 200 && mask_miss[0] < 20 &&
                            behind[0] < 0.05f && free_lit[0] > 0.1f;
            log::record("light", log::format(
                "验收自检",
                ok ? "PASS：light.cast 命中与遮蔽图 / 光图遮挡一致"
                   : "FAIL：light.cast 与画面遮挡不一致"));
            light_pool_.kill(h);
            reset_frame_light_state();
            light_occluders_kill(oh);
            occluder_pools_.erase("accept_cast");
            occluder_pool_ids_.erase("accept_cast");
        }
    }

    // =========================================================================
    //  ⑥ 法线方向（C-012 / C-030）：+X 法线朝光更亮、背光变暗；
    //     +Z 默认法线两侧亮度一致且接近中性。
    // =========================================================================
    {
        auto normal_case = [&](std::uint64_t kath, float light_x) -> float {
            reset_frame_light_state();
            set_image_kathetos(white, kath);
            draw_items_.clear();
            frame_vertices_.clear();
            draw_image(white, 0, 0.0, light_space_.l, light_space_.top(),
                       light_space_.w, light_space_.h, nullptr);
            render_katakoruphos_(nullptr);
            draw_items_.clear();
            frame_vertices_.clear();

            light::light l;
            l.x = light_x;
            l.y = 0.0f;
            l.radius = 600.0f;
            l.color = 0xFFFFFFFFu;
            l.intensity = 2.0f;
            l.layer = 0;
            l.softness = 0.0f;
            l.falloff = 1.0f;
            const std::uint64_t h = light_pool_.spawn(l);
            light::submit_error serr;
            light_submit(&h, 1, serr);
            lights_ = resolve_submitted_lights_();
            render_light_pass_();
            float px[4] = {0, 0, 0, 0};
            read_light_f(light_map_.w / 2, light_map_.h / 2, px);
            light_pool_.kill(h);
            reset_frame_light_state();
            clear_katakoruphos_();
            return px[0];
        };
        const float nx_right = normal_case(n_x, 300.0f);
        const float nx_left = normal_case(n_x, -300.0f);
        const float nz_right = normal_case(n_z, 300.0f);
        const float nz_left = normal_case(n_z, -300.0f);
        set_image_kathetos(white, 0);
        const bool ok = (nx_right > 0.04f && nx_left < 0.01f &&
                         nz_right > 0.25f && nz_left > 0.25f &&
                         std::fabs(nz_right - nz_left) < 0.05f);
        log::record("light", log::format(
            "验收自检",
            ok ? "PASS：法线方向正确（+X 朝光更亮，+Z 默认中性）"
               : "FAIL：法线方向亮度关系不对"));
        if (!ok) {
            log::record("light", log::format(
                "验收自检",
                "细节：nxR=" + std::to_string(nx_right) + " nxL=" +
                    std::to_string(nx_left) + " nzR=" +
                    std::to_string(nz_right) + " nzL=" +
                    std::to_string(nz_left)));
        }
    }

    // ---- 恢复现场 ----
    if (!light_load_composite(
            "Luminosa/Project/shaders/composite_identity.glsl",
            blend_state::add_no_alpha, err)) {
        fail_internal("验收自检：恢复恒等合成 shader 失败（" + err + "）");
    }
    light_space_ = saved_light_space;
    light_space_explicit_ = saved_light_explicit;
    light_space_initialized_ = saved_light_initialized;
    exposure_ = saved_exposure;
    draw_items_ = saved_items;
    frame_vertices_ = saved_verts;
    creation_counter_ = saved_counter;
    frame_commits_ = saved_commits;
    frame_fill_px_ = saved_fill;
    frame_light_cpu_ms_ = saved_cpu_ms;
    frame_light_mask_ms_ = saved_mask_ms;
    frame_light_composite_ms_ = saved_comp_ms;
    warned_light_count_ = saved_warned_lights;
    warned_fill_ = saved_warned_fill;
    warned_commits_ = saved_warned_commits;
    warned_textures_ = saved_warned_textures;
    new_over_lights_ = saved_over_lights;
    new_over_fill_ = saved_over_fill;
    new_over_commits_ = saved_over_commits;
    new_over_textures_ = saved_over_textures;
    frame_light_textures_ = saved_textures;
    frame_light_texture_ids_ = saved_tex_ids;
    frame_light_reads_ = saved_reads;
    frame_light_casts_ = saved_casts;
    warned_light_reads_ = saved_warned_reads;
    warned_light_casts_ = saved_warned_casts;
    reset_frame_light_state();

    unload_image("accept_white");
    unload_image("accept_gobo");
    unload_image("accept_nx");
    unload_image("accept_nz");
    clear_katakoruphos_();
    glViewport(static_cast<int>(frame_box_[0]),
               static_cast<int>(frame_box_[1]),
               static_cast<int>(frame_box_[2]),
               static_cast<int>(frame_box_[3]));
    glScissor(static_cast<int>(frame_box_[0]),
              static_cast<int>(frame_box_[1]),
              static_cast<int>(frame_box_[2]),
              static_cast<int>(frame_box_[3]));
    glEnable(GL_SCISSOR_TEST);
    apply_blend_state(blend_state::normal);
    glEnable(GL_BLEND);
    clear_scene(0.0f, 0.0f, 0.0f);
}

} // namespace wag::draw
