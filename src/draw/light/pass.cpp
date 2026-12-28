// =============================================================================
// draw/light/pass.cpp —— 光通道主文件（shader / 光图 / 合成）
//
// 【它负责什么】
// · 加载外置 light.vs / light.fs
// · 把本帧的光画进 RGBA16F 光图
// · 加色合成回场景（曝光在合成里）
// 【它不负责什么】
// · 渲染目标 → targets.cpp
// · 遮挡者池与遮蔽图 → occluders.cpp
// · band / commit / 带掩码 / 统计 → bands.cpp
// =============================================================================

#include "draw/renderer.hpp"

#include <chrono>

#include "draw/gl_api.hpp"
#include "draw/light/shader_util.hpp"
#include "error/error.hpp"
#include "log/log.hpp"

#if defined(WAG_HAVE_SDL3)
#include <SDL3/SDL_opengl.h>
#endif

#include <string>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <sstream>

namespace wag::draw {

void renderer::light_set_space(const space::rect& r) noexcept {
    if (!r.is_valid()) {
        return;
    }
    light_space_ = r;
    light_space_explicit_ = true;
    light_space_initialized_ = true;
}

void renderer::set_render_space(const space::rect& r) noexcept {
    if (!r.is_valid()) {
        return;
    }
    // band mask 永远生成在 render 空间；光照 shader 必须用同一个空间采样它。
    render_space_ = r;

 // 默认只取一次：启动后的第一帧把当前 render 定格为光照空间。
 // 之后即使 render 改变，也不自动跟随；作者需要显式 light_set_space。
    if (!light_space_explicit_ && !light_space_initialized_) {
        light_space_ = r;
        light_space_initialized_ = true;
    }
}

// C-013：light space 与逻辑 render 不一致时的 L1。
//
// 【为什么是 L1 而不是 L2/L3】
//   两者不同是合法用法（局部光照、大范围光照、低分辨率光照）；契约只要求
//   提示，不降级、不中断。L1 是“记一条、继续跑”。
//
// 【为什么不自动跟随】
//   set_space 的语义是“显式设置后不自动跟随 render”。若这里悄悄把
//   light_space_ 改成 render_space_，作者显式设置的值会被每帧覆盖，
//   局部光照会直接失效。⇒ 只提示，不改行为。
//
// 【为什么每帧检查而不是在 set_space 里检查】
//   render 可能在 set_space 之后才改（set_viewport / 窗口变化）；只有渲染
//   开始时才知道“本帧两者是否一致”。⇒ 检测放在 begin_frame（每帧一次）。
//
// 【去重】
//   light_space_mismatch_ 记住“当前这组不一致已经提示过”。两者一致时清掉，
//   于是再次不一致可以再记；同一组不一致不会每帧刷屏。
void renderer::check_light_space_mismatch_() {
    // 显式按字段比较：space::rect 没有 operator==，且四个字段各有语义
    // （l/b 是左下角，w/h 是尺寸），不能只比其中两个。
    const bool same = light_space_.l == render_space_.l &&
                      light_space_.b == render_space_.b &&
                      light_space_.w == render_space_.w &&
                      light_space_.h == render_space_.h;
    if (same) {
        // 两者重新一致：解除去重，下一组不一致还能再记一条。
        light_space_mismatch_ = false;
        return;
    }
    if (light_space_mismatch_) {
        // 同一组不一致：已经记过，不重复。
        return;
    }
    light_space_mismatch_ = true;

    // 内容至少包含两个矩形，并说明 self_only 可能不正确、如何恢复一致。
    // 【为什么把 self_only 写进提示】band mask 永远生成在 render 空间
    //   （见 set_render_space 的注释）；两者不一致时 self_only 的带掩码
    //   会采样错位置。契约要求这条 L1 不替代原有文档限制，只做提示。
    auto rect_text = [](const space::rect& r) {
        return "l=" + std::to_string(r.l) + " b=" + std::to_string(r.b) +
               " w=" + std::to_string(r.w) + " h=" + std::to_string(r.h);
    };
    log::record("light",
                log::format("光照空间与逻辑 render 不一致",
                            "light_space={" + rect_text(light_space_) +
                                "} render={" + rect_text(render_space_) +
                                "}；self_only 可能不正确；需要一致时显式 "
                                "light.set_space 或 set_viewport"));
}

// =============================================================================
// 光通道（灾后恢复版；目标/遮挡者/带已拆到同目录）
// =============================================================================

namespace {


struct light_gl_state {
    gl_api::uint_t prog = 0;
    gl_api::int_t u_mask = -1;
    gl_api::int_t u_band_mask = -1;
    gl_api::int_t u_mask_size = -1;
    gl_api::int_t u_pixel_to_ndc = -1;
    gl_api::int_t u_light_space = -1;
    gl_api::int_t u_band_space = -1;
 // C-008b/C-012：法线缓冲的采样器与采样矩形（与 u_light 同形）。
 // 旧 v1 shader 不声明它们 ⇒ location = -1 ⇒ 下面的绑定是 no-op。
    gl_api::int_t u_katakoruphos = -1;
    gl_api::int_t u_katakoruphos_size = -1;
    gl_api::int_t u_katakoruphos_uv = -1;
 // C-016：每灯 gobo 贴图（unit 2）；旧 v1 shader 不声明就忽略。
    gl_api::int_t u_gobo = -1;
    // C-018：遮挡者颜色 mask（unit 4）；旧 shader 不声明就忽略。
    gl_api::int_t u_mask_color = -1;
    gl_api::uint_t vao = 0;
    gl_api::uint_t quad = 0;
    gl_api::uint_t inst = 0;
    gl_api::uint_t comp_prog = 0;
    gl_api::uint_t comp_vao = 0;
    gl_api::uint_t comp_vbo = 0;
    gl_api::int_t comp_u_light = -1;
    gl_api::int_t comp_u_box = -1;
    gl_api::int_t comp_u_exposure = -1;
    bool inst_ready = false;
    bool comp_ready = false;
};

light_gl_state g_light;

bool read_text_file(const std::string& path, std::string& out, std::string& err) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        err = "读不到文件：" + path;
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    if (out.empty()) {
        err = "文件为空：" + path;
        return false;
    }
    return true;
}

} // namespace

bool renderer::light_load_shader(const std::string& dir, std::string& err) {
 // 【外部 shader 契约（D-LIGHT-001）】
 // light.vs / light.fs 需要接收：
 //   u_light_space = (l, b, w, h)：光图 / 遮蔽图覆盖的世界矩形
 //   u_band_space  = (l, b, w, h)：band mask 生成时使用的 render 世界矩形
 //   世界点 → light map 像素：((p - l) / w * map_w, (p - b) / h * map_h)
 //   世界点 → mask UV：       (p - l) / w, (p - b) / h
 //   self_only 的 band mask 必须用 u_band_space 采样，不能用 u_light_space。
 // 旧 shader 仍可加载，但它会继续使用自己的固定常量；
 // 要支持自定义 light space，必须一起更新。

    std::string vs_src;
    std::string fs_src;
    if (!read_text_file(dir + "/light.vs", vs_src, err) ||
        !read_text_file(dir + "/light.fs", fs_src, err)) {
        return false;
    }
    const gl_api::uint_t vs = light_compile_stage(gl_api::vertex_shader,
                                                  vs_src.c_str(), "光顶点");
    const gl_api::uint_t fs = light_compile_stage(gl_api::fragment_shader,
                                                  fs_src.c_str(), "光片元");
    const gl_api::uint_t prog = light_link_stage(vs, fs);
    gl_api::delete_shader(vs);
    gl_api::delete_shader(fs);

    if (g_light.prog != 0) {
        gl_api::delete_program(g_light.prog);
    }
    g_light.prog = prog;
    g_light.u_mask = gl_api::get_uniform_location(prog, "u_mask");
    g_light.u_band_mask = gl_api::get_uniform_location(prog, "u_band_mask");
    g_light.u_mask_size = gl_api::get_uniform_location(prog, "u_mask_size");
    g_light.u_pixel_to_ndc = gl_api::get_uniform_location(prog, "u_pixel_to_ndc");
    g_light.u_light_space = gl_api::get_uniform_location(prog, "u_light_space");
    g_light.u_band_space = gl_api::get_uniform_location(prog, "u_band_space");
 // C-008b/C-012：法线缓冲的三个 uniform 名是契约（light_shader_v2 用）。
 // v1 shader 没声明 ⇒ 位置 -1，render_light_pass_ 里会跳过绑定。
    g_light.u_katakoruphos = gl_api::get_uniform_location(prog, "u_katakoruphos");
    g_light.u_katakoruphos_size =
        gl_api::get_uniform_location(prog, "u_katakoruphos_size");
    g_light.u_katakoruphos_uv =
        gl_api::get_uniform_location(prog, "u_katakoruphos_uv");
    // C-016/C-018：v2 的 gobo 与颜色 mask；旧 v1 shader 未声明 ⇒ -1。
    g_light.u_gobo = gl_api::get_uniform_location(prog, "u_gobo");
    g_light.u_mask_color = gl_api::get_uniform_location(prog, "u_mask_color");
    light_shader_dir_ = dir;
    light_prog_dirty_ = false;
    log::record("light", log::format("光 shader 已加载", dir));
    return true;
}

void renderer::render_light_pass_() {
    if (lights_.empty()) {
        return;
    }
    // C-015：缺合成 shader ⇒ L3。必须在改任何 GL 状态之前抛出（fail_boundary 是
    // longjmp，C++ 析构不执行；若在绑定光图后才抛，FBO/混合会留在离屏状态）。
    if (!light_composite_loaded_ || light_composite_prog_ == 0) {
        light_fail_missing_composite_();
    }
    // C-016：按 gobo 纹理分批。同纹理同批；无 gobo 用白纹理（采样得到 1）。
    // 【为什么分批】实例属性里没有纹理槽；同一 draw call 只能绑一张 u_gobo。
    // 契约要求“按 gobo 纹理分批；同纹理同批”。
    // 【为什么在绑目标之前】gobo 句柄失效是 L3；先解析完再改 GL 状态，
    //   抛错时 FBO / 混合仍是调用前状态。
    struct gobo_batch {
        gl_api::uint_t tex = 0;
        std::vector<std::size_t> indices;
    };
    std::vector<gobo_batch> batches;
    std::vector<gl_api::uint_t> gobo_textures;
    for (std::size_t i = 0; i < lights_.size(); ++i) {
        const light::light& l = lights_[i];
        gl_api::uint_t tex = white_texture_;
        if (l.gobo != 0) {
            gl_api::uint_t t = 0;
            double pw = 0.0;
            double ph = 0.0;
            if (!image_texture_(l.gobo, t, pw, ph)) {
                // C-016：图片在 spawn/write 后失效（卸载/同名覆盖）⇒ commit 时 L3。
                error_value e;
                e.cls = error_class::boundary_validation;
                e.where = "light.commit 的 gobo 图片句柄";
                e.got = "句柄已失效";
                e.want = "一个仍有效的图片句柄，或 0（无 gobo）";
                e.sentence = "光的 gobo 图片句柄已失效";
                fail_boundary(e);
            }
            tex = t;
            gobo_textures.push_back(t);
        }
        bool found = false;
        for (gobo_batch& b : batches) {
            if (b.tex == tex) {
                b.indices.push_back(i);
                found = true;
                break;
            }
        }
        if (!found) {
            gobo_batch b;
            b.tex = tex;
            b.indices.push_back(i);
            batches.push_back(std::move(b));
        }
    }

    const auto mask_start = std::chrono::steady_clock::now();
    render_occluder_mask_();
    frame_light_mask_ms_ += std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - mask_start).count();

    const int lw = light::map_width;
    const int lh = light::map_height;
    ensure_render_target_(light_map_, lw, lh, true);

    if (g_light.prog == 0) {
        std::string err;
        const std::string dir = light_shader_dir_.empty()
                                    ? std::string("Luminosa/Project/shaders")
                                    : light_shader_dir_;
        if (!light_load_shader(dir, err)) {
            fail_internal("光通道：未加载光 shader（" + err + "）");
        }
    }

    bind_render_target_(light_map_);
    glDisable(GL_BLEND);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    if (!g_light.inst_ready) {
        gl_api::gen_vertex_arrays(1, &g_light.vao);
        gl_api::gen_buffers(1, &g_light.quad);
        gl_api::gen_buffers(1, &g_light.inst);
        gl_api::bind_vertex_array(g_light.vao);
        const float quad[8] = {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f};
        gl_api::bind_buffer(gl_api::array_buffer, g_light.quad);
        gl_api::buffer_data(gl_api::array_buffer,
                            static_cast<gl_api::sizeiptr_t>(sizeof(quad)), quad,
                            gl_api::stream_draw);
        gl_api::vertex_attrib_pointer(0, 2, GL_FLOAT, 0, 2 * sizeof(float), nullptr);
        gl_api::enable_vertex_attrib_array(0);
        gl_api::bind_buffer(gl_api::array_buffer, g_light.inst);
        const auto base = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(0));
        gl_api::vertex_attrib_pointer(1, 2, GL_FLOAT, 0, 22 * sizeof(float), base);
        gl_api::vertex_attrib_pointer(2, 2, GL_FLOAT, 0, 22 * sizeof(float),
                                      reinterpret_cast<const void*>(static_cast<std::uintptr_t>(2 * sizeof(float))));
        gl_api::vertex_attrib_pointer(3, 4, GL_FLOAT, 0, 22 * sizeof(float),
                                      reinterpret_cast<const void*>(static_cast<std::uintptr_t>(4 * sizeof(float))));
        gl_api::vertex_attrib_pointer(4, 1, GL_FLOAT, 0, 22 * sizeof(float),
                                      reinterpret_cast<const void*>(static_cast<std::uintptr_t>(8 * sizeof(float))));
        gl_api::vertex_attrib_pointer(5, 2, GL_FLOAT, 0, 22 * sizeof(float),
                                      reinterpret_cast<const void*>(static_cast<std::uintptr_t>(9 * sizeof(float))));
        gl_api::vertex_attrib_pointer(6, 2, GL_FLOAT, 0, 22 * sizeof(float),
                                      reinterpret_cast<const void*>(static_cast<std::uintptr_t>(11 * sizeof(float))));
        gl_api::vertex_attrib_pointer(7, 1, GL_FLOAT, 0, 22 * sizeof(float),
                                      reinterpret_cast<const void*>(static_cast<std::uintptr_t>(13 * sizeof(float))));
        for (gl_api::uint_t a = 1; a <= 7; ++a) {
            gl_api::enable_vertex_attrib_array(a);
            gl_api::vertex_attrib_divisor(a, 1);
        }
        // C-017：a_params0 / a_params1（location 8、9），各 vec4。
        // 旧 v1 shader 不声明 location 8/9 时，启用这两个属性不会影响它
        // （未声明的属性位置被忽略）；v2 shader 用它们读每灯参数。
        gl_api::vertex_attrib_pointer(8, 4, GL_FLOAT, 0, 22 * sizeof(float),
                                      reinterpret_cast<const void*>(static_cast<std::uintptr_t>(14 * sizeof(float))));
        gl_api::vertex_attrib_pointer(9, 4, GL_FLOAT, 0, 22 * sizeof(float),
                                      reinterpret_cast<const void*>(static_cast<std::uintptr_t>(18 * sizeof(float))));
        for (gl_api::uint_t a = 8; a <= 9; ++a) {
            gl_api::enable_vertex_attrib_array(a);
            gl_api::vertex_attrib_divisor(a, 1);
        }
        gl_api::bind_vertex_array(0);
        g_light.inst_ready = true;
    }
    std::uint64_t fill = 0;
    for (const light::light& l : lights_) {
        const double r = (l.radius > 0.0f) ? (static_cast<double>(l.radius) * 0.5)
                                            : (static_cast<double>(l.width) * 0.5);
        // C-005：极端有限半径做饱和，避免溢出成无意义的大数。
        const double area = 3.141592653589793 * r * r;
        if (!std::isfinite(area) || area < 0.0) {
            continue;
        }
        if (area >= static_cast<double>(std::numeric_limits<std::uint64_t>::max() - fill)) {
            fill = std::numeric_limits<std::uint64_t>::max();
        } else {
            fill += static_cast<std::uint64_t>(area);
        }
    }
    frame_fill_px_ += fill;
    {
        const double ratio = light_fill_ratio_();
        if (ratio > 32.0 && !warned_fill_) {
            warned_fill_ = true;
            new_over_fill_ = true;
            log::warn("light", log::format("光图填充超过 32×",
                                   "fill=" + std::to_string(ratio)));
        }
    }

    gl_api::bind_vertex_array(g_light.vao);
    gl_api::bind_buffer(gl_api::array_buffer, g_light.inst);
    gl_api::use_program(g_light.prog);

    gl_api::active_texture(0x84C0);
    gl_api::bind_texture(GL_TEXTURE_2D, occluder_mask_.tex);
    gl_api::active_texture(0x84C1);
    gl_api::bind_texture(GL_TEXTURE_2D,
                         (band_mask_active_ && band_mask_.tex != 0)
                             ? band_mask_.tex
                             : occluder_mask_.tex);
 // C-008b/C-012：3 号单元是 katakoruphos 法线缓冲（与光图同矩形、同尺寸）。
 // 没有目标时兜底到默认法线纹理（正常路径在 begin_frame 已建好并清 A=0）。
    gl_api::active_texture(0x84C3);
    gl_api::bind_texture(GL_TEXTURE_2D, (katakoruphos_.tex != 0)
                                              ? katakoruphos_.tex
                                              : default_kathetos_texture_);
    // C-018：4 号单元是遮挡者颜色 mask（RGB=颜色、A=覆盖度）。
    gl_api::active_texture(0x84C4);
    gl_api::bind_texture(GL_TEXTURE_2D, (occluder_color_mask_.tex != 0)
                                              ? occluder_color_mask_.tex
                                              : white_texture_);
    gl_api::active_texture(0x84C0);
    if (g_light.u_mask >= 0) {
        gl_api::uniform_1i(g_light.u_mask, 0);
    }
    if (g_light.u_band_mask >= 0) {
        gl_api::uniform_1i(g_light.u_band_mask, 1);
    }
 // C-008b：u_katakoruphos 固定读 unit 3；u_katakoruphos_uv 是光图 UV →
 // 法线缓冲 UV 的仿射。两者同矩形、同半分辨率 ⇒ 恒等 (1,1,0,0)。
    if (g_light.u_katakoruphos >= 0) {
        gl_api::uniform_1i(g_light.u_katakoruphos, 3);
    }
    if (g_light.u_katakoruphos_size >= 0) {
        gl_api::uniform_2f(
            g_light.u_katakoruphos_size,
            static_cast<float>((katakoruphos_.w > 0) ? katakoruphos_.w : lw),
            static_cast<float>((katakoruphos_.h > 0) ? katakoruphos_.h : lh));
    }
    if (g_light.u_katakoruphos_uv >= 0) {
        gl_api::uniform_4f(g_light.u_katakoruphos_uv, 1.0f, 1.0f, 0.0f, 0.0f);
    }
    // C-018：u_mask_color 固定读 unit 4；旧 v1 shader 不声明 ⇒ -1。
    if (g_light.u_mask_color >= 0) {
        gl_api::uniform_1i(g_light.u_mask_color, 4);
    }
    if (g_light.u_mask_size >= 0) {
        gl_api::uniform_2f(g_light.u_mask_size,
                           static_cast<float>(occluder_mask_.w),
                           static_cast<float>(occluder_mask_.h));
    }
    if (g_light.u_light_space >= 0) {
        gl_api::uniform_4f(g_light.u_light_space,
                           static_cast<float>(light_space_.l),
                           static_cast<float>(light_space_.b),
                           static_cast<float>(light_space_.w),
                           static_cast<float>(light_space_.h));
    }
    if (g_light.u_band_space >= 0) {
        gl_api::uniform_4f(g_light.u_band_space,
                           static_cast<float>(render_space_.l),
                           static_cast<float>(render_space_.b),
                           static_cast<float>(render_space_.w),
                           static_cast<float>(render_space_.h));
    }
    if (g_light.u_pixel_to_ndc >= 0) {
        const float sx = 2.0f / static_cast<float>(lw);
        const float sy = 2.0f / static_cast<float>(lh);
        const float mat[9] = {sx, 0.0f, 0.0f,
                              0.0f, sy, 0.0f,
                              -1.0f, -1.0f, 1.0f};
        gl_api::uniform_matrix_3fv(g_light.u_pixel_to_ndc, 1, 0, mat);
    }
    // C-016：纹理预算合并（gobo + 遮挡者图片纹理）。遮挡者图片在 C-018
    // 进入遮蔽图，也计入同一份预算；按纹理去重。
    // 【只计进入光通道的】本函数就是光通道：gobo 是本带实际渲染的光，
    //   遮挡者图片是本次遮蔽图实际采样的 image。没有光通道时不会执行到这里。
    for (const gl_api::uint_t t : gobo_textures) {
        frame_light_texture_ids_.push_back(t);
    }
    for (const auto& kv : occluder_pools_) {
        kv.second.for_each_live([this](const light::occluder& o) {
            if (o.image == 0) {
                return;
            }
            gl_api::uint_t t = 0;
            double pw = 0.0;
            double ph = 0.0;
            if (image_texture_(o.image, t, pw, ph)) {
                frame_light_texture_ids_.push_back(t);
            }
        });
    }
    {
        std::vector<gl_api::uint_t> unique = frame_light_texture_ids_;
        std::sort(unique.begin(), unique.end());
        unique.erase(std::unique(unique.begin(), unique.end()), unique.end());
        const std::size_t ntex = unique.size();
        frame_light_textures_ = static_cast<std::uint32_t>(ntex);
        // C-016：>64 ⇒ L2 一次。口径与 warned_fill_ / warned_commits_ 一致：
        //   进程内第一次跨线记一条（跨帧粘性），不每帧重复刷屏。
        //   new_over_textures_ 仍按帧清零，供 stats.over_textures 报“本帧跨线”。
        if (ntex > 64 && !warned_textures_) {
            warned_textures_ = true;
            new_over_textures_ = true;
            log::warn("light", log::format(
                "每帧光贴图数超过 64",
                "本帧 " + std::to_string(ntex) + " 张（gobo + 遮挡者图片）"));
        }
    }

    // 多盏灯先加进光图，再统一合成。
    // 如果这里关着混合，后画的灯会直接覆盖前一盏，
    // 光斑交叠处就会出现一条硬边。
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE);
    // C-016：按 gobo 纹理分批；每批只绑一次 u_gobo（unit 2）。
    // 旧 v1 shader 没有 u_gobo（location=-1）时跳过 uniform，行为不变。
    for (const gobo_batch& b : batches) {
        gl_api::active_texture(0x84C2);
        gl_api::bind_texture(GL_TEXTURE_2D, b.tex);
        gl_api::active_texture(0x84C0);
        if (g_light.u_gobo >= 0) {
            gl_api::uniform_1i(g_light.u_gobo, 2);
        }
        // 把本批实例写入实例缓冲的对应区间，再画本批数量。
        // 这里用整块数据 + 偏移的方式：先在 CPU 侧按批重排。
        std::vector<float> batch_data;
        batch_data.reserve(b.indices.size() * 22);
        for (const std::size_t idx : b.indices) {
            const light::light& l = lights_[idx];
            const float r = (l.radius > 0.0f) ? l.radius
                                              : ((l.width > 0.0f) ? l.width : 1.0f);
            batch_data.push_back(l.x);
            batch_data.push_back(l.y);
            batch_data.push_back(r * 2.0f);
            batch_data.push_back(r * 2.0f);
            batch_data.push_back(static_cast<float>((l.color >> 16) & 0xFF) / 255.0f);
            batch_data.push_back(static_cast<float>((l.color >> 8) & 0xFF) / 255.0f);
            batch_data.push_back(static_cast<float>(l.color & 0xFF) / 255.0f);
            batch_data.push_back(static_cast<float>((l.color >> 24) & 0xFF) / 255.0f);
            batch_data.push_back(l.intensity);
            batch_data.push_back(l.angle);
            batch_data.push_back(l.spread);
            batch_data.push_back(l.softness);
            batch_data.push_back(l.falloff);
            batch_data.push_back((l.r == light::reach::self_only) ? 10.0f : 0.0f);
            for (int k = 0; k < 8; ++k) {
                batch_data.push_back(l.params[k]);
            }
        }
        gl_api::bind_buffer(gl_api::array_buffer, g_light.inst);
        gl_api::buffer_data(gl_api::array_buffer,
                            static_cast<gl_api::sizeiptr_t>(batch_data.size() *
                                                            sizeof(float)),
                            batch_data.data(), gl_api::stream_draw);
        gl_api::draw_arrays_instanced(
            GL_TRIANGLE_STRIP, 0, 4,
            static_cast<gl_api::int_t>(b.indices.size()));
    }
    glDisable(GL_BLEND);
    gl_api::bind_vertex_array(0);
    unbind_render_target_();

    // C-015：合成已移到 composite.cpp（脚本 shader + 脚本选混合档；缺 shader ⇒ L3）。
    render_light_composite_();
    lights_.clear();
}

void renderer::debug_light_selftest_() {
    static bool done = false;
    if (done) {
        return;
    }
    const char* env = std::getenv("WAG_LIGHT_SELFTEST");
    if (env == nullptr || env[0] == '\0' || env[0] == '0') {
        return;
    }
    done = true;

    std::string err;
    if (!light_load_shader("Luminosa/Project/shaders", err)) {
        fail_internal("光自检：加载 shader 失败（" + err + "）");
    }
    // C-015：自检也会走光通道末尾的合成；必须给合成 shader（示例恒等）。
    if (!light_load_composite(
            "Luminosa/Project/shaders/composite_identity.glsl",
            blend_state::add_no_alpha, err)) {
        fail_internal("光自检：加载合成 shader 失败（" + err + "）");
    }
    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, static_cast<int>(frame_pixel_[0]),
               static_cast<int>(frame_pixel_[1]));
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    light::light l;
    l.k = light::kind::point;
    l.x = 0.0f;
    l.y = 0.0f;
    l.radius = 320.0f;
    l.color = 0xFFFFFFFFu;
    l.intensity = 2.0f;
    l.softness = 2.0f;
    l.falloff = 1.0f;
    const std::uint64_t lh = light_pool_.spawn(l);
    light::submit_error serr;
    if (!light_submit(&lh, 1, serr)) {
        fail_internal("光自检：submit 失败");
    }
    // C-003 起 submit 只记账，不把灯推进 lights_；光通道的输入必须从提交
    // 集合解析出来，否则 lights_ 为空、render_light_pass_ 会提前返回。
    lights_ = resolve_submitted_lights_();
    render_light_pass_();

    const int cx = static_cast<int>(frame_box_[0] + frame_box_[2] * 0.5f);
    const int cy = static_cast<int>(frame_box_[1] + frame_box_[3] * 0.5f);
    unsigned char center[4] = {0, 0, 0, 0};
    unsigned char edge[4] = {0, 0, 0, 0};
    glReadPixels(cx, cy, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, center);
    glReadPixels(static_cast<int>(frame_box_[0]) + 4,
                 static_cast<int>(frame_box_[1]) + 4, 1, 1, GL_RGBA,
                 GL_UNSIGNED_BYTE, edge);
    const bool ok = (center[0] > 20 && edge[0] < 5);
    log::record("light", log::format("自检",
                            ok ? "PASS：中心亮、边缘暗"
                               : "FAIL：光没有落到光图/合成"));

    // C-014：用自定义场景 shader 采样 u_light，验证 flush 时的绑定与
    // u_light_uv / u_light_size 变换（真实自定义 shader 路径）。
    {
        glDisable(GL_SCISSOR_TEST);
        glViewport(0, 0, static_cast<int>(frame_pixel_[0]),
                   static_cast<int>(frame_pixel_[1]));
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        const std::uint32_t sh = load_shader(
            "light_sample_test",
            "Luminosa/Project/shaders/light_sample_test.glsl");
        set_shader(sh);
        const float w = frame_pixel_[0];
        const float h = frame_pixel_[1];
        // 自定义 shader 的顶点按整帧像素；u/v 对 1×1 白纹理给 0..1，
        // v 翻转使 v_uv.y=1 在顶部（与 render_uv / u_light_uv 同向）。
        vertex v[4];
        v[0].x = 0.0f; v[0].y = 0.0f; v[0].u = 0.0f; v[0].v = 1.0f;
        v[1].x = w;    v[1].y = 0.0f; v[1].u = 1.0f; v[1].v = 1.0f;
        v[2].x = w;    v[2].y = h;    v[2].u = 1.0f; v[2].v = 0.0f;
        v[3].x = 0.0f; v[3].y = h;    v[3].u = 0.0f; v[3].v = 0.0f;
        draw_vertices(0, 0, 0.0, v, 4);
        sort_and_emit_draws_();
        flush_batch_();
        unsigned char sp[4] = {0, 0, 0, 0};
        glReadPixels(cx, cy, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, sp);
        const bool sample_ok = sp[0] > 20;
        log::record("light", log::format(
            "自检", sample_ok ? "PASS：u_light 采样到光图"
                              : "FAIL：u_light 采样为 0"));
        reset_shader();
        unload_shader("light_sample_test");
        // 只清本自检提交的句柄；不要清整个光池，否则会删掉 Project 在
        // GameInit 里创建的光（WAG_LIGHT_SELFTEST 与 Project 同进程跑时）。
        light_frame_.clear();
        lights_.clear();
        light_pool_.kill(lh);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
}




// =============================================================================
// 实例化自检（2026-11-18 灾后恢复，第 3 步）
// =============================================================================


void renderer::debug_instance_selftest_() {
    static bool done = false;
    if (done) {
        return;
    }
    const char* env = std::getenv("WAG_INSTANCE_SELFTEST");
    if (env == nullptr || env[0] == '\0' || env[0] == '0') {
        return;
    }
    done = true;

    render_target rt;
    ensure_render_target_(rt, 64, 64, false);
    bind_render_target_(rt);
    glDisable(GL_BLEND);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    const float quad[8] = {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f};
    const float instances[4 * 6] = {
        4.0f,  4.0f,  1.0f, 0.0f, 0.0f, 1.0f,
        20.0f, 4.0f,  0.0f, 1.0f, 0.0f, 1.0f,
        36.0f, 4.0f,  0.0f, 0.0f, 1.0f, 1.0f,
        52.0f, 4.0f,  1.0f, 1.0f, 1.0f, 1.0f,
    };

    gl_api::uint_t vao = 0;
    gl_api::uint_t quad_vbo = 0;
    gl_api::uint_t inst_vbo = 0;
    gl_api::gen_vertex_arrays(1, &vao);
    gl_api::gen_buffers(1, &quad_vbo);
    gl_api::gen_buffers(1, &inst_vbo);
    gl_api::bind_vertex_array(vao);

    gl_api::bind_buffer(gl_api::array_buffer, quad_vbo);
    gl_api::buffer_data(gl_api::array_buffer,
                        static_cast<gl_api::sizeiptr_t>(sizeof(quad)), quad,
                        gl_api::stream_draw);
    gl_api::vertex_attrib_pointer(0, 2, GL_FLOAT, 0, 2 * sizeof(float), nullptr);
    gl_api::enable_vertex_attrib_array(0);

    gl_api::bind_buffer(gl_api::array_buffer, inst_vbo);
    gl_api::buffer_data(gl_api::array_buffer,
                        static_cast<gl_api::sizeiptr_t>(sizeof(instances)),
                        instances, gl_api::stream_draw);
    gl_api::vertex_attrib_pointer(1, 2, GL_FLOAT, 0, 6 * sizeof(float),
                                  reinterpret_cast<const void*>(static_cast<std::uintptr_t>(0)));
    gl_api::enable_vertex_attrib_array(1);
    gl_api::vertex_attrib_pointer(2, 4, GL_FLOAT, 0, 6 * sizeof(float),
                                  reinterpret_cast<const void*>(static_cast<std::uintptr_t>(2 * sizeof(float))));
    gl_api::enable_vertex_attrib_array(2);
    gl_api::vertex_attrib_divisor(1, 1);
    gl_api::vertex_attrib_divisor(2, 1);

    const char* vs_src = R"(#version 330 core
layout(location = 0) in vec2 a_corner;
layout(location = 1) in vec2 a_offset;
layout(location = 2) in vec4 a_color;
out vec4 v_color;
void main() {
    vec2 p = a_offset + a_corner * 8.0;
    gl_Position = vec4(p.x / 32.0 - 1.0, p.y / 32.0 - 1.0, 0.0, 1.0);
    v_color = a_color;
}
)";
    const char* fs_src = R"(#version 330 core
in vec4 v_color;
out vec4 frag;
void main() { frag = v_color; }
)";
    const gl_api::uint_t vs = light_compile_stage(gl_api::vertex_shader, vs_src, "实例顶点");
    const gl_api::uint_t fs = light_compile_stage(gl_api::fragment_shader, fs_src, "实例片元");
    const gl_api::uint_t prog = light_link_stage(vs, fs);
    gl_api::delete_shader(vs);
    gl_api::delete_shader(fs);

    gl_api::use_program(prog);
    gl_api::draw_arrays_instanced(GL_TRIANGLE_STRIP, 0, 4, 4);

    const int cx[4] = {8, 24, 40, 56};
    const unsigned char expect[4][3] = {{255, 0, 0}, {0, 255, 0},
                                        {0, 0, 255}, {255, 255, 255}};
    bool ok = true;
    for (int i = 0; i < 4; ++i) {
        unsigned char px[4] = {0, 0, 0, 0};
        glReadPixels(cx[i], 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        const int dr = std::abs(static_cast<int>(px[0]) - expect[i][0]);
        const int dg = std::abs(static_cast<int>(px[1]) - expect[i][1]);
        const int db = std::abs(static_cast<int>(px[2]) - expect[i][2]);
        if (dr > 2 || dg > 2 || db > 2) {
            ok = false;
        }
    }

    gl_api::bind_vertex_array(0);
    gl_api::delete_buffers(1, &quad_vbo);
    gl_api::delete_buffers(1, &inst_vbo);
    gl_api::delete_vertex_arrays(1, &vao);
    gl_api::delete_program(prog);
    unbind_render_target_();
    destroy_render_target_(rt);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);

    log::record("inst", log::format("自检",
                            ok ? "PASS：一次 draw 画 4 个实例"
                               : "FAIL：实例颜色或位置不对"));
}






// =============================================================================
//  C-016 / C-018 / C-012 画面级自检（WAG_LIGHT_VISUAL_SELFTEST=1）
//
//  【它验证什么】真实渲染 + glReadPixels 回读：
//    · gobo 棋盘：红/透明棋盘格在光图里产生明暗交替；
//    · 遮挡者颜色 mask：红色遮挡者把光染成红色；
//    · alpha-over：半透明遮挡者按 cov 混合而不是硬覆盖；
//    · 法线：默认法线 (0,0,1) 与 +X 法线在 N·L 下亮度不同。
//  【它不是正式帧】自检在 begin_frame 的临时自检链里跑，跑完恢复现场。
// =============================================================================
void renderer::debug_light_visual_selftest_() {
    static bool done = false;
    if (done) {
        return;
    }
    const char* env = std::getenv("WAG_LIGHT_VISUAL_SELFTEST");
    if (env == nullptr || env[0] == '\0' || env[0] == '0') {
        return;
    }
    done = true;

    const char* base = "Luminosa/Project/";
    // 自检需要的资源：gobo 棋盘、半透明遮挡者图、+X 法线图、+Z 法线图。
    const std::uint64_t gobo = load_image_from_file(
        "gobo_checker", (std::string(base) + "gobo_checker.png").c_str());
    const std::uint64_t occ_img = load_image_from_file(
        "occ_alpha_half", (std::string(base) + "occ_alpha_half.png").c_str());
    const std::uint64_t n_x = load_image_from_file(
        "normal_x", (std::string(base) + "normal_x.png").c_str());
    const std::uint64_t n_z = load_image_from_file(
        "normal_z", (std::string(base) + "normal_z.png").c_str());
    const std::uint64_t white = load_image_from_file(
        "white", (std::string(base) + "white.png").c_str());
    if (gobo == 0 || occ_img == 0 || n_x == 0 || n_z == 0 || white == 0) {
        log::record("light", "视觉自检：资源加载失败，跳过");
        return;
    }

    std::string err;
    if (!light_load_shader("Luminosa/Project/shaders", err)) {
        fail_internal("视觉自检：加载光 shader 失败（" + err + "）");
    }
    if (!light_load_composite(
            "Luminosa/Project/shaders/composite_identity.glsl",
            blend_state::add_no_alpha, err)) {
        fail_internal("视觉自检：加载合成 shader 失败（" + err + "）");
    }

    // 用一个独立的 band 跑自检；结束后清掉。
    const std::int64_t layer = 900000;
    if (!light_band_declare("visual_selftest", layer, layer, err)) {
        log::record("light", "视觉自检：band 已存在，跳过");
        return;
    }

    // ① gobo：棋盘格 + 白色光，中心附近应出现红/暗交替。
    {
        light::light l;
        l.k = light::kind::point;
        l.x = 0.0f;
        l.y = 0.0f;
        l.radius = 600.0f;
        l.color = 0xFFFFFFFFu;
        l.intensity = 4.0f;
        l.layer = layer;
        l.softness = 0.0f;
        l.falloff = 1.0f;
        l.gobo = gobo;
        const std::uint64_t h = light_pool_.spawn(l);
        light::submit_error serr;
        if (!light_submit(&h, 1, serr)) {
            fail_internal("视觉自检：submit 失败");
        }
        lights_ = resolve_submitted_lights_();
        render_light_pass_();
        // 光图中心附近取两个点：棋盘格红/透明交替 ⇒ 一个亮、一个暗。
        // 光图中心 = (0,0) 世界；±16 世界单位对应半分辨率若干像素。
        // 光图中心附近取两个点：棋盘格 4px 格、32px 图 ⇒ 一格 = 1/8 的 v_corner；
        // 光半径 600（quad 1200 世界单位）⇒ 一格 = 150 世界单位 = 75 光图像素。
        // 取 cx+20 与 cx+95（相差 75px）保证落在相邻两格。
        const int cx = light_map_.w / 2;
        const int cy = light_map_.h / 2;
        float px[4] = {0, 0, 0, 0};
        float qx[4] = {0, 0, 0, 0};
        bind_render_target_(light_map_);
        glReadPixels(cx + 20, cy, 1, 1, GL_RGBA, GL_FLOAT, px);
        glReadPixels(cx + 95, cy, 1, 1, GL_RGBA, GL_FLOAT, qx);
        unbind_render_target_();
        const bool gobo_ok = (px[0] > 0.05f && qx[0] < 0.05f) ||
                             (px[0] < 0.05f && qx[0] > 0.05f);
        log::record("light", log::format(
            "视觉自检", gobo_ok ? "PASS：gobo 棋盘有明暗交替"
                                : "FAIL：gobo 棋盘没有产生交替"));
        light_pool_.kill(h);
        light_frame_.clear();
        lights_.clear();
    }

    // ② 遮挡者颜色：红色遮挡者 + 白光 ⇒ 光图中心偏红（绿/蓝低）。
    {
        if (!light_occluders_new("visual_occ")) {
            log::record("light", "视觉自检：遮挡者池已存在，跳过颜色项");
        } else {
            light::occluder o;
            o.x = 0.0f;
            o.y = 0.0f;
            o.w = 400.0f;
            o.h = 400.0f;
            o.depth = 100;
            // 颜色项要看颜色：transmission=255 让光通过，颜色 mask 仍把光染红。
            o.transmission = 255;
            o.color = 0xFFFF0000u;
            const std::uint64_t oh = light_occluders_spawn("visual_occ", o);
            light::light l;
            l.k = light::kind::point;
            l.x = 0.0f;
            l.y = 0.0f;
            l.radius = 600.0f;
            l.color = 0xFFFFFFFFu;
            l.intensity = 4.0f;
            l.layer = layer;
            l.softness = 0.0f;
            l.falloff = 1.0f;
            const std::uint64_t h = light_pool_.spawn(l);
            light::submit_error serr;
            if (!light_submit(&h, 1, serr)) {
                fail_internal("视觉自检：submit 失败");
            }
            lights_ = resolve_submitted_lights_();
            render_light_pass_();
            float px[4] = {0, 0, 0, 0};
            bind_render_target_(light_map_);
            glReadPixels(light_map_.w / 2, light_map_.h / 2, 1, 1, GL_RGBA,
                         GL_FLOAT, px);
            unbind_render_target_();
            // 颜色 mask 把光乘成红色；红通道应明显高于绿/蓝。
            const bool color_ok = (px[0] > px[1] * 1.5f && px[0] > px[2] * 1.5f);
            log::record("light", log::format(
                "视觉自检", color_ok ? "PASS：遮挡者颜色把光染红"
                                     : "FAIL：遮挡者颜色没有生效"));
            light_pool_.kill(h);
            light_frame_.clear();
            lights_.clear();
            light_occluders_kill(oh);
        }
    }

    // ③ alpha-over：半透明遮挡者（alpha=128）应产生介于 0 与全遮挡之间的
    //    覆盖度，而不是硬 0/1。
    {
        if (light_occluders_new("visual_alpha")) {
            light::occluder o;
            o.x = 0.0f;
            o.y = 0.0f;
            o.w = 400.0f;
            o.h = 400.0f;
            o.depth = 100;
            o.transmission = 0;
            o.image = occ_img;
            const std::uint64_t oh = light_occluders_spawn("visual_alpha", o);
            light::light l;
            l.k = light::kind::point;
            l.x = 0.0f;
            l.y = 0.0f;
            l.radius = 600.0f;
            l.color = 0xFFFFFFFFu;
            l.intensity = 4.0f;
            l.layer = layer;
            l.softness = 0.0f;
            l.falloff = 1.0f;
            const std::uint64_t h = light_pool_.spawn(l);
            light::submit_error serr;
            if (!light_submit(&h, 1, serr)) {
                fail_internal("视觉自检：submit 失败");
            }
            lights_ = resolve_submitted_lights_();
            render_light_pass_();
            unsigned char mp[4] = {0, 0, 0, 0};
            bind_render_target_(occluder_mask_);
            glReadPixels(occluder_mask_.w / 2, occluder_mask_.h / 2, 1, 1,
                         GL_RGBA, GL_UNSIGNED_BYTE, mp);
            unbind_render_target_();
            // alpha=128 应给出约 128 的覆盖度（非 0/255 硬边）。
            const bool alpha_ok = (mp[0] > 20 && mp[0] < 235);
            log::record("light", log::format(
                "视觉自检", alpha_ok ? "PASS：image alpha 产生半覆盖"
                                     : "FAIL：image alpha 没有半覆盖"));
            light_pool_.kill(h);
            light_frame_.clear();
            lights_.clear();
            light_occluders_kill(oh);
        }
    }

    // ④ 法线：+X 法线（1,0,0）与默认法线 (0,0,1) 在同一光下亮度应不同。
    {
        // 画一个覆盖中心区域的对象，分别关联 +X 与 +Z 法线图，写缓冲后比较。
        auto sample_normal = [&](std::uint64_t kath, unsigned char out[4]) {
            // 用 1×1 白图作为颜色图，关联 kath。
            set_image_kathetos(white, kath);
            draw_items_.clear();
            frame_vertices_.clear();
            draw_image(white, layer, 0.0, -100.0, 100.0, 200.0, 200.0, nullptr);
            render_katakoruphos_(nullptr);
            bind_render_target_(katakoruphos_);
            glReadPixels(katakoruphos_.w / 2, katakoruphos_.h / 2, 1, 1,
                         GL_RGBA, GL_UNSIGNED_BYTE, out);
            unbind_render_target_();
        };
        unsigned char px_nx[4] = {0, 0, 0, 0};
        unsigned char px_nz[4] = {0, 0, 0, 0};
        sample_normal(n_x, px_nx);
        sample_normal(n_z, px_nz);
        // +X 法线编码 (255,128,128)；+Z 法线 (128,128,255)。
        const bool nx_ok = (px_nx[3] == 255 && px_nx[0] == 255 &&
                            px_nx[1] == 128 && px_nx[2] == 128);
        const bool nz_ok = (px_nz[3] == 255 && px_nz[0] == 128 &&
                            px_nz[1] == 128 && px_nz[2] == 255);
        log::record("light", log::format(
            "视觉自检",
            (nx_ok && nz_ok) ? "PASS：法线缓冲写入 +X / +Z 法线"
                             : "FAIL：法线缓冲写入不对"));
        set_image_kathetos(white, 0);
    }

    // 清掉自检用的 band / 池 / 图像（保留现场）。
    bands_.erase("visual_selftest");
    occluder_pools_.erase("visual_occ");
    occluder_pool_ids_.erase("visual_occ");
    occluder_pools_.erase("visual_alpha");
    occluder_pool_ids_.erase("visual_alpha");
    unload_image("gobo_checker");
    unload_image("occ_alpha_half");
    unload_image("normal_x");
    unload_image("normal_z");
    unload_image("white");
    clear_katakoruphos_();
    // 自检的纹理不属于正式帧：清掉本帧纹理并集，避免污染 stats.textures。
    frame_light_texture_ids_.clear();
    frame_light_textures_ = 0;
}
} // namespace wag::draw

