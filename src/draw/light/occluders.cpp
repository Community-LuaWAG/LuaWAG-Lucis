// =============================================================================
//  draw/light/occluders.cpp —— 遮挡者池 + 遮蔽图
//
//  【职责】
//    · 池的增删改查（句柄规则见 D1）
//    · 每帧把存活的遮挡者画进半分辨率 RGBA8 遮蔽图（R=覆盖，B=透射）
//    · C-018：同一批遮挡者再画进独立颜色 mask（RGB=颜色，A=覆盖）
//    · 一个自检：近遮挡者必须覆盖远遮挡者
//  【坐标】世界坐标 → 光图 NDC：由当前 light space 的 l/b/w/h 决定
//  （默认取启动后的 render；见 wag.light.set_space）。
// =============================================================================

#include "draw/light/shader_util.hpp"
#include "draw/renderer.hpp"

#include "draw/gl_api.hpp"
#include "error/error.hpp"
#include "log/log.hpp"

#if defined(WAG_HAVE_SDL3)
#include <SDL3/SDL_opengl.h>
#endif

#include <algorithm>
#include <string>
#include <vector>

namespace wag::draw {
bool renderer::light_occluders_new(const std::string& name) {
    if (occluder_pools_.find(name) != occluder_pools_.end()) {
        return false;
    }
    occluder_pools_.emplace(name, light::occluder_pool{});
    occluder_pool_ids_[name] = next_occluder_pool_id_++;
    return true;
}

std::uint64_t renderer::light_occluders_spawn(const std::string& name,
                                              const light::occluder& o) {
    auto it = occluder_pools_.find(name);
    if (it == occluder_pools_.end()) {
        return 0;
    }
    if (it->second.alive_count() >= light::occluder_pool::capacity) {
        return 0;
    }
    const std::uint64_t local = it->second.spawn(o);
    if (local == 0) {
        return 0;
    }
    const std::uint64_t gen = local >> 15;
    const std::uint64_t index = local & 0x7FFFu;
    const std::uint64_t pool = static_cast<std::uint64_t>(occluder_pool_ids_[name]);
    return (gen << 27) | (pool << 15) | index;
}

bool renderer::light_occluders_write(std::uint64_t h, const light::occluder& o) {
    const std::uint64_t index = h & 0x7FFFu;
    const std::uint64_t pool = (h >> 15) & 0xFFFu;
    const std::uint64_t gen = h >> 27;
    for (auto& kv : occluder_pools_) {
        const auto id_it = occluder_pool_ids_.find(kv.first);
        if (id_it == occluder_pool_ids_.end() ||
            static_cast<std::uint64_t>(id_it->second) != pool) {
            continue;
        }
        return kv.second.write((gen << 15) | index, o);
    }
    return false;
}

bool renderer::light_occluders_kill(std::uint64_t h) {
    const std::uint64_t index = h & 0x7FFFu;
    const std::uint64_t pool = (h >> 15) & 0xFFFu;
    const std::uint64_t gen = h >> 27;
    for (auto& kv : occluder_pools_) {
        const auto id_it = occluder_pool_ids_.find(kv.first);
        if (id_it == occluder_pool_ids_.end() ||
            static_cast<std::uint64_t>(id_it->second) != pool) {
            continue;
        }
        return kv.second.kill((gen << 15) | index);
    }
    return false;
}

bool renderer::light_occluders_alive(std::uint64_t h) const {
    const std::uint64_t index = h & 0x7FFFu;
    const std::uint64_t pool = (h >> 15) & 0xFFFu;
    const std::uint64_t gen = h >> 27;
    if (index >= light::occluder_pool::capacity) {
        return false;
    }
    for (const auto& kv : occluder_pools_) {
        const auto id_it = occluder_pool_ids_.find(kv.first);
        if (id_it == occluder_pool_ids_.end() ||
            static_cast<std::uint64_t>(id_it->second) != pool) {
            continue;
        }
        const light::occluder& o = kv.second.at(static_cast<std::uint32_t>(index));
        return o.alive && o.gen == gen;
    }
    return false;
}

bool renderer::light_occluders_get(std::uint64_t h,
                                   light::occluder& out) const {
    const std::uint64_t index = h & 0x7FFFu;
    const std::uint64_t pool = (h >> 15) & 0xFFFu;
    const std::uint64_t gen = h >> 27;
    // 关键判界：合法下标 0..capacity-1；低 15 位可取到 capacity（32767），
    // 直接 at() 会越界读 vector（未定义行为）。
    if (index >= light::occluder_pool::capacity) {
        return false;
    }
    for (const auto& kv : occluder_pools_) {
        const auto id_it = occluder_pool_ids_.find(kv.first);
        if (id_it == occluder_pool_ids_.end() ||
            static_cast<std::uint64_t>(id_it->second) != pool) {
            continue;
        }
        const light::occluder& o = kv.second.at(static_cast<std::uint32_t>(index));
        if (!o.alive || o.gen != gen) {
            return false;
        }
        out = o;
        return true;
    }
    return false;
}

std::size_t renderer::occluder_count() const noexcept {
    std::size_t n = 0;
    for (const auto& kv : occluder_pools_) {
        n += kv.second.alive_count();
    }
    return n;
}

// =============================================================================
//  light.cast 的 renderer 侧桥接（C-022）
//
//  【这里只做三件事】
//    · 按帧计数（256 上限）与一次 L2；
//    · 遍历所有命名池，把每个池的最近命中合并成全局最近；
//    · 返回 cast_hit（blocked / 命中点 / transmission / depth）。
//  几何本身在 wag_light 的 light_query.cpp；这里不写任何旋转/求交公式。
//
//  【为什么遍历所有池】
//    C-022 的 API 没有池名参数；遮挡者池是“关卡几何”的容器。cast 的语义
//    是“这条线段有没有被任何遮挡者挡住”，所以把所有池并起来找最近命中。
//    “池不存在”在 Lua 层判：一个池都没建过 ⇒ L3；有池但池空 ⇒ 无命中。
//
//  【为什么超限后返回未命中】
//    256 是“每帧调用次数上限”。超过后不再遍历几何（避免脚本用查询拖慢
//    帧），返回 blocked=false；同时每帧最多记一次 L2。Lua 层不把它当错误。
// =============================================================================
light::cast_hit renderer::light_cast(const light::cast_query& q) {
    light::cast_hit hit;  // 默认 blocked=false、其余字段 0

    // 计数在几何之前：超限调用不付遍历成本。
    ++frame_light_casts_;
    if (frame_light_casts_ > 256) {
        if (!warned_light_casts_) {
            warned_light_casts_ = true;
            log::warn("light", log::format(
                "light.cast 超过每帧上限",
                "本帧已查询 " + std::to_string(frame_light_casts_) +
                    " 次（上限 256）"));
        }
        return hit;
    }

    // 遍历所有池；cast_pool 只更新比当前更近的命中，所以最终是全局最近。
    // 【遍历顺序】occluder_pools_ 是 std::map（按池名排序），结果确定。
    for (const auto& kv : occluder_pools_) {
        light::cast_pool(q, kv.second, hit);
    }
    return hit;
}

// =============================================================================
//  遮挡者 → 遮蔽图 / 颜色 mask（2026-11-18 灾后恢复，第 4 步；C-018 扩展）
//
//  遮蔽图约定（与 light.fs 对齐）：
//    R = 覆盖度（alpha-over 累积）
//    G = 深度/保留（现状 0）
//    B = 透射率（按同一覆盖度做 over）
//    A = 保留
//  颜色 mask 约定（C-018）：
//    RGB = 遮挡者颜色（按同一覆盖度做 over）
//    A = 覆盖度
//  绘制顺序：depth 大的先画、小的后画（近的覆盖远的）。
//  【为什么分两遍】gl_api 没有 glDrawBuffers；两个目标各画一遍，
//    使用同一套几何与排序，保证遮蔽图与颜色 mask 的覆盖度一致。
// =============================================================================

namespace {
// C-018：遮蔽图 / 颜色 mask 的实例（CPU 侧排序用）。
struct occluder_inst {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
    float rot = 0.0f;
    float trans = 0.0f;
    float r = 1.0f;
    float g = 1.0f;
    float b = 1.0f;
    std::uint8_t depth = 0;
    std::uint64_t image = 0;
    /// C-018：解析后的纹理；在绑定任何 GL 状态前完成校验与解析。
    gl_api::uint_t tex = 0;
};

struct occluder_resources {
    gl_api::uint_t vao = 0;
    gl_api::uint_t quad = 0;
    gl_api::uint_t prog = 0;
    gl_api::int_t u_light_space = -1;
    gl_api::int_t u_rect = -1;
    gl_api::int_t u_rot = -1;
    gl_api::int_t u_trans = -1;
    gl_api::int_t u_color = -1;
    gl_api::int_t u_image = -1;
    gl_api::int_t u_color_pass = -1;
    bool ready = false;
};

occluder_resources g_occ;
} // namespace

void renderer::render_occluder_mask_() {
    const int mw = light::map_width;
    const int mh = light::map_height;

    // 收集存活遮挡者（C-018：无效图片在遮蔽图渲染时 L3）。
    std::vector<occluder_inst> list;
    for (const auto& kv : occluder_pools_) {
        kv.second.for_each_live([&list](const light::occluder& o) {
            occluder_inst i;
            i.x = o.x;
            i.y = o.y;
            i.w = o.w;
            i.h = o.h;
            i.rot = o.rot;
            i.trans = static_cast<float>(o.transmission) / 255.0f;
            i.r = static_cast<float>((o.color >> 16) & 0xFF) / 255.0f;
            i.g = static_cast<float>((o.color >> 8) & 0xFF) / 255.0f;
            i.b = static_cast<float>(o.color & 0xFF) / 255.0f;
            i.depth = o.depth;
            i.image = o.image;
            list.push_back(i);
        });
    }
    // 【为什么先校验再绑目标】fail_boundary 会 longjmp 回脚本，C++ 析构不执行。
    //   若在这里之后才校验，FBO / 混合状态会留在离屏目标上，脚本后续绘制会
    //   落错地方。因此所有 image 句柄在 ensure/bind 之前解析完。
    for (occluder_inst& i : list) {
        i.tex = white_texture_;
        if (i.image != 0) {
            double pw = 0.0;
            double ph = 0.0;
            if (!image_texture_(i.image, i.tex, pw, ph)) {
                error_value e;
                e.cls = error_class::boundary_validation;
                e.where = "light.occluders 的 image 图片句柄";
                e.got = "句柄已失效";
                e.want = "0 或一个仍有效的图片句柄";
                e.sentence = "遮挡者 image 图片句柄已失效";
                fail_boundary(e);
            }
        }
    }
    std::sort(list.begin(), list.end(),
              [](const occluder_inst& a, const occluder_inst& b) {
                  return a.depth > b.depth;
              });

    ensure_render_target_(occluder_mask_, mw, mh, false);
    ensure_render_target_(occluder_color_mask_, mw, mh, false);

    // 编译/链接（只做一次）。两遍（mask / color）共用同一程序。
    if (!g_occ.ready) {
        const char* vs_src = R"(#version 330 core
layout(location = 0) in vec2 a_corner;
uniform vec4 u_rect;
uniform float u_rot;
uniform vec4 u_light_space;
uniform float u_trans;
uniform vec4 u_color;
out vec2 v_uv;
out float v_trans;
flat out vec4 v_color;
void main() {
    vec2 c = u_rect.xy;
    vec2 hs = u_rect.zw * 0.5;
    vec2 local = (a_corner * 2.0 - 1.0) * hs;
    float rad = radians(u_rot);
    float cs = cos(rad);
    float sn = sin(rad);
    vec2 p = c + vec2(local.x * cs - local.y * sn,
                      local.x * sn + local.y * cs);
    vec2 ndc = vec2((p.x - u_light_space.x) / max(u_light_space.z, 0.0001),
                    (p.y - u_light_space.y) / max(u_light_space.w, 0.0001));
    gl_Position = vec4(ndc * 2.0 - 1.0, 0.0, 1.0);
    v_uv = a_corner;
    v_trans = u_trans;
    v_color = u_color;
}
)";
        const char* fs_src = R"(#version 330 core
in vec2 v_uv;
in float v_trans;
flat in vec4 v_color;
uniform sampler2D u_image;
uniform int u_color_pass;
out vec4 frag;
void main() {
    // C-018：覆盖度 = 图片 alpha；image=0 时绑 1×1 白纹理（alpha=1）。
    float cov = texture(u_image, v_uv).a;
    if (u_color_pass != 0) {
        frag = vec4(v_color.rgb, cov);
    } else {
        // R=1 与 src alpha=cov 配合 blend 得到 cov = 1-(1-old)(1-new)。
        frag = vec4(1.0, 0.0, clamp(v_trans, 0.0, 1.0), cov);
    }
}
)";
        const gl_api::uint_t vs =
            light_compile_stage(gl_api::vertex_shader, vs_src, "遮蔽顶点");
        const gl_api::uint_t fs =
            light_compile_stage(gl_api::fragment_shader, fs_src, "遮蔽片元");
        g_occ.prog = light_link_stage(vs, fs);
        gl_api::delete_shader(vs);
        gl_api::delete_shader(fs);
        g_occ.u_light_space =
            gl_api::get_uniform_location(g_occ.prog, "u_light_space");
        g_occ.u_rect = gl_api::get_uniform_location(g_occ.prog, "u_rect");
        g_occ.u_rot = gl_api::get_uniform_location(g_occ.prog, "u_rot");
        g_occ.u_trans = gl_api::get_uniform_location(g_occ.prog, "u_trans");
        g_occ.u_color = gl_api::get_uniform_location(g_occ.prog, "u_color");
        g_occ.u_image = gl_api::get_uniform_location(g_occ.prog, "u_image");
        g_occ.u_color_pass =
            gl_api::get_uniform_location(g_occ.prog, "u_color_pass");
        gl_api::gen_vertex_arrays(1, &g_occ.vao);
        gl_api::gen_buffers(1, &g_occ.quad);
        gl_api::bind_vertex_array(g_occ.vao);
        const float quad[8] = {0.0f, 0.0f, 1.0f, 0.0f,
                               0.0f, 1.0f, 1.0f, 1.0f};
        gl_api::bind_buffer(gl_api::array_buffer, g_occ.quad);
        gl_api::buffer_data(gl_api::array_buffer,
                            static_cast<gl_api::sizeiptr_t>(sizeof(quad)), quad,
                            gl_api::stream_draw);
        gl_api::vertex_attrib_pointer(0, 2, GL_FLOAT, 0, 2 * sizeof(float),
                                      nullptr);
        gl_api::enable_vertex_attrib_array(0);
        gl_api::bind_vertex_array(0);
        g_occ.ready = true;
    }

    // 两遍：pass 0 = 遮蔽图，pass 1 = 颜色 mask。
    for (int pass = 0; pass < 2; ++pass) {
        render_target& target = (pass == 0) ? occluder_mask_
                                            : occluder_color_mask_;
        bind_render_target_(target);
        glDisable(GL_BLEND);
        if (pass == 0) {
            glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        } else {
            glClearColor(1.0f, 1.0f, 1.0f, 0.0f);
        }
        glClear(GL_COLOR_BUFFER_BIT);

        if (!list.empty()) {
            glEnable(GL_BLEND);
            // C-018：pass 0（遮蔽图）的 A 通道按契约“保留”（清 0 后不再写）：
            //   RGB 仍用源 alpha=cov 做 alpha-over；A 用 GL_ZERO/GL_ONE 保持 0。
            // pass 1（颜色 mask）的 A 累积覆盖度（GL_ONE/GL_ONE_MINUS_SRC_ALPHA）。
            if (pass == 0) {
                gl_api::blend_func_separate(GL_SRC_ALPHA,
                                            GL_ONE_MINUS_SRC_ALPHA, GL_ZERO,
                                            GL_ONE);
            } else {
                gl_api::blend_func_separate(GL_SRC_ALPHA,
                                            GL_ONE_MINUS_SRC_ALPHA, GL_ONE,
                                            GL_ONE_MINUS_SRC_ALPHA);
            }
            gl_api::blend_equation_separate(gl_api::func_add,
                                            gl_api::func_add);
            gl_api::use_program(g_occ.prog);
            gl_api::bind_vertex_array(g_occ.vao);
            gl_api::active_texture(0x84C0);
            if (g_occ.u_light_space >= 0) {
                gl_api::uniform_4f(g_occ.u_light_space,
                                   static_cast<float>(light_space_.l),
                                   static_cast<float>(light_space_.b),
                                   static_cast<float>(light_space_.w),
                                   static_cast<float>(light_space_.h));
            }
            if (g_occ.u_image >= 0) {
                gl_api::uniform_1i(g_occ.u_image, 0);
            }
            if (g_occ.u_color_pass >= 0) {
                gl_api::uniform_1i(g_occ.u_color_pass, pass);
            }
            for (const occluder_inst& i : list) {
                gl_api::active_texture(0x84C0);
                gl_api::bind_texture(GL_TEXTURE_2D, i.tex);
                if (g_occ.u_rect >= 0) {
                    gl_api::uniform_4f(g_occ.u_rect, i.x, i.y, i.w, i.h);
                }
                if (g_occ.u_rot >= 0) {
                    gl_api::uniform_1f(g_occ.u_rot, i.rot);
                }
                if (g_occ.u_trans >= 0) {
                    gl_api::uniform_1f(g_occ.u_trans, i.trans);
                }
                if (g_occ.u_color >= 0) {
                    gl_api::uniform_4f(g_occ.u_color, i.r, i.g, i.b, 1.0f);
                }
                gl_api::draw_arrays(GL_TRIANGLE_STRIP, 0, 4);
            }
            gl_api::bind_vertex_array(0);
            glDisable(GL_BLEND);
        }
        unbind_render_target_();
    }
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glEnable(GL_BLEND);
}

void renderer::debug_mask_selftest_() {
    static bool done = false;
    if (done) {
        return;
    }
    const char* env = std::getenv("WAG_MASK_SELFTEST");
    if (env == nullptr || env[0] == '\0' || env[0] == '0') {
        return;
    }
    done = true;

    const std::string pool = "__mask_selftest";
    if (!light_occluders_new(pool)) {
        log::record("mask", "自检：池已存在，跳过");
        return;
    }
    light::occluder far_o;
    far_o.x = 0.0f;
    far_o.y = 0.0f;
    far_o.w = 300.0f;
    far_o.h = 300.0f;
    far_o.depth = 200;
    far_o.transmission = 128;
    const auto far_h = light_occluders_spawn(pool, far_o);
    light::occluder near_o = far_o;
    near_o.w = 120.0f;
    near_o.h = 120.0f;
    near_o.depth = 10;
    near_o.transmission = 0;
    const auto near_h = light_occluders_spawn(pool, near_o);
    if (far_h == 0 || near_h == 0) {
        log::record("mask", "自检：遮挡者生成失败，跳过");
        occluder_pools_.erase(pool);
        occluder_pool_ids_.erase(pool);
        return;
    }

    render_occluder_mask_();
    bind_render_target_(occluder_mask_);
    unsigned char px[4] = {0, 0, 0, 0};
    glReadPixels(occluder_mask_.w / 2, occluder_mask_.h / 2, 1, 1, GL_RGBA,
                 GL_UNSIGNED_BYTE, px);
    unbind_render_target_();

    log::record("mask", log::format("px",
        std::string("r=") + std::to_string(static_cast<int>(px[0])) +
        " g=" + std::to_string(static_cast<int>(px[1])) +
        " b=" + std::to_string(static_cast<int>(px[2])) +
        " a=" + std::to_string(static_cast<int>(px[3])) +
        " size=" + std::to_string(occluder_mask_.w) + "x" + std::to_string(occluder_mask_.h)));
    const bool ok = (px[0] > 250 && px[2] < 5 && px[3] == 0);
    log::record("mask", log::format("自检",
                            ok ? "PASS：近遮挡者覆盖远遮挡者；mask A 保持保留值 0"
                               : "FAIL：近遮挡者没有赢或 mask A 被写"));
    occluder_pools_.erase(pool);
    occluder_pool_ids_.erase(pool);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
}

} // namespace wag::draw
