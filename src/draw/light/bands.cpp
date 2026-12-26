// =============================================================================
//  draw/light/bands.cpp —— 带 / commit / 本带掩码 / 统计
//
//  【职责】
//    · light_add / light_clear（一次性光的入口）
//    · band 声明、commit（按 layer 过滤、发射本带几何）
//    · self_only 的本带掩码（commit 时、sort 之前画）
//    · take_light_stats（本帧计数 + 预算超限标记）
//    · 带 / self_only / 预算三个自检
//  【依赖】pass.cpp 的 render_light_pass_；shader_util.hpp 的编译 helper。
// =============================================================================

#include "draw/light/shader_util.hpp"
#include "draw/renderer.hpp"

#include "draw/gl_api.hpp"
#include "error/error.hpp"
#include "log/log.hpp"

#if defined(WAG_HAVE_SDL3)
#include <SDL3/SDL_opengl.h>
#endif

#include <chrono>
#include <string>
#include <utility>
#include <vector>

namespace wag::draw {
void renderer::light_add(const light::light& l) {
    // 已退役（C-002）：一次性入口不再产生可提交的光。
    // 保留符号只为旧自检/旧代码不链接失败；新路径必须走 spawn + submit。
    (void)l;
}

// =============================================================================
//  C-002 / C-003：光池与提交集合的渲染器侧适配
//
//  【本段的边界】
//    · 光池（light_pool_）与提交集合（light_frame_）的语义在 wag_light 里；
//      这里只负责把“提交成功的句柄”解析成待渲染的 light 数据。
//    · pending 列表 lights_ 仍是 band/commit/帧末渲染的输入；它保留旧的
//      一次性语义（按 layer 过滤、commit 后移除）。
//    · 池中的光跨帧存在；pending 每帧从提交集合重新解析。
//
//  【为什么 submit 时要解析一份副本到 lights_】
//    band/commit 的现有实现按 layer 过滤并消费 lights_。让 pending 持有
//    提交那一刻的数据副本，等价于“这一帧提交的是这盏光”；后续 write
//    会同步刷新副本，保持“提交的是池里的那盏光”而不是快照。
// =============================================================================

bool renderer::light_submit(const std::uint64_t* handles, std::size_t count,
                            light::submit_error& err) {
    // 1) 先走 wag_light 的原子校验与记账（容量 / 有效 / 重复）。
    err = light_frame_.submit(light_pool_, handles, count);
    if (!err.ok()) {
        return false;
    }

    // 2) 提交集合已经记账；band/commit/渲染通过 resolve_submitted_lights_()
    //    按句柄从池里取当前数据。这里不再固化副本 —— 这样 write 的改动
    //    与 kill 的失效都会在本帧立刻反映出来（C-002/C-003）。
    //
    //    frame_lights_ 是 1Hz 诊断快照（C-005），由 refresh_frame_lights_()
    //    统一刷新，不在这里追加。
    return true;
}

bool renderer::light_kill(std::uint64_t handle) {
    // 1) 池里销毁。句柄失效 ⇒ false（调用方翻成 L3）。
    if (!light_pool_.kill(handle)) {
        return false;
    }

    // 2) 本帧 pending 与逐灯快照里同一句柄的副本：
    //    C-002：“kill 后当前帧已提交的该句柄按失效处理；4096 额度不退。”
    //    pending 目前不存句柄，无法只移除对应条目；这一步只保证池语义。
    //    渲染时按句柄取数据（后续适配）会让已 kill 的条目自然失效。
    return true;
}

bool renderer::light_write(std::uint64_t handle, const light::light& src) {
    return light_pool_.write(handle, src);
}

void renderer::light_clear() noexcept { lights_.clear(); }

// =============================================================================
//  C-003/C-004：提交集合 → 当前存活的 light 列表
//
//  【为什么不在 submit 时固化副本】
//    提交集合的身份是句柄；池里的光可以被 write 改写、被 kill 销毁。
//    band/commit/渲染都应当读“提交的那盏光现在是什么样”，而不是
//    “提交那一刻它是什么样”。所以这里每次按句柄从池里取当前数据；
//    已 kill 的句柄取不到，自然被跳过（C-002：已提交的该句柄按失效处理）。
//
//  【为什么跳过失效句柄而不是 L3】
//    失效是 kill 的正常结果；提交集合仍占 4096 额度（C-003），
//    但不再绘制。若在这里报错，kill 就会把本帧渲染变成错误。
std::vector<light::light> renderer::resolve_submitted_lights_() const {
    std::vector<light::light> out;
    const auto& handles = light_frame_.handles();
    out.reserve(handles.size());
    for (const std::uint64_t h : handles) {
        const light::light* l = light_pool_.try_get(h);
        if (l != nullptr) {
            out.push_back(*l);
        }
    }
    return out;
}

// C-005：1Hz 逐灯快照取本帧提交集合的前 64 个（按提交顺序、当前数据）。
// 【为什么是“当前数据”】write 可能在本帧提交之后改写了某盏光；
//   快照描述的是帧末看到的光，不是提交那一刻的副本。
void renderer::refresh_frame_lights_() {
    frame_lights_.clear();
    const auto& handles = light_frame_.handles();
    constexpr std::size_t kMaxEntries = 64;
    const std::size_t n = std::min(handles.size(), kMaxEntries);
    frame_lights_.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        const light::light* l = light_pool_.try_get(handles[i]);
        if (l != nullptr) {
            frame_lights_.push_back(*l);
        }
    }
}

bool renderer::light_band_declare(const std::string& id, std::int64_t from,
                                  std::int64_t to, std::string& err) {
    if (id.empty()) {
        err = "band 的 id 不能为空";
        return false;
    }
    if (from > to) {
        err = "band「" + id + "」的 from > to（from=" + std::to_string(from) +
              " to=" + std::to_string(to) + "）";
        return false;
    }
    if (bands_.find(id) != bands_.end()) {
        err = "band「" + id + "」已经声明过（每帧每条带只声明一次）";
        return false;
    }
    for (const auto& kv : bands_) {
        const band_def& b = kv.second;
        if (from <= b.to && to >= b.from) {
            err = "band「" + id + "」与「" + b.id + "」的 layer 区间重叠";
            return false;
        }
    }
    // C-004：带数量上限 64；超过 ⇒ L3（调用方把 err 翻成 L3）。
    if (bands_.size() >= 64) {
        err = "band 数量超过上限 64（本帧已声明 " +
              std::to_string(bands_.size()) + " 条）";
        return false;
    }
    band_def b;
    b.id = id;
    b.from = from;
    b.to = to;
    b.committed = false;
    bands_.emplace(id, b);
    return true;
}

bool renderer::light_commit(const std::string& id, std::string& err) {
    const auto it = bands_.find(id);
    if (it == bands_.end()) {
        err = "commit 的 band「" + id + "」没有声明";
        return false;
    }
    if (it->second.committed) {
        err = "band「" + id + "」本帧已经 commit 过";
        return false;
    }
    // C-004：提交光的 layer 不在任何 band ⇒ 在 commit 时检查并 L3。
    // 【为什么在 commit 而不是 submit】
    //   submit 时带可能还没声明；而且“不在带内”的判定依赖本帧带集合。
    //   commit 是带边界，此时带集合已定，报错不会拖到帧末。
    //
    // 【为什么先解析提交集合】
    //   submit 不再把数据推进 lights_（见 light_submit 的说明），所以
    //   检查对象必须是 resolve_submitted_lights_() 的结果，而不是
    //   可能为空的 lights_。
    const std::vector<light::light> live = resolve_submitted_lights_();
    for (const light::light& l : live) {
        if (!light_layer_in_band(l.layer)) {
            err = "提交的光 layer=" + std::to_string(l.layer) +
                  " 不在任何已声明的 band 内";
            return false;
        }
    }
    const auto cpu_start = std::chrono::steady_clock::now();
    const auto finish_cpu = [this, &cpu_start] {
        frame_light_cpu_ms_ += std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - cpu_start).count();
    };
    std::vector<light::light> selected;
    std::vector<light::light> rest;
    selected.reserve(live.size());
    // 【提交集合是本帧唯一来源】lights_ 里保留的是“提交时解析的副本”；
    // 为了让 kill / write 的效果在本帧就生效，这里按提交集合重新解析。
    // 已 kill 的句柄被跳过（C-002）；未提交的池中光不参与（C-004）。
    for (const light::light& l : live) {
        if (l.layer >= it->second.from && l.layer <= it->second.to) {
            selected.push_back(l);
        } else {
            rest.push_back(l);
        }
    }
    it->second.committed = true;
    ++frame_commits_;
    if (frame_commits_ > 8 && !warned_commits_) {
        warned_commits_ = true;
        new_over_commits_ = true;
        log::warn("light", log::format("commit 次数超过 8",
                               "本帧 " + std::to_string(frame_commits_) + " 次"));
    }
    if (selected.empty()) {
        band_mask_active_ = false;
        finish_cpu();
        return true;
    }
    bool has_self_only = false;
    for (const light::light& l : selected) {
        if (l.r == light::reach::self_only) {
            has_self_only = true;
            break;
        }
    }
    if (has_self_only) {
        render_band_mask_(it->second.from, it->second.to);
    } else {
        band_mask_active_ = false;
    }
    // 先把本带之前收集的场景几何发射出去（commit 是"带边界"）。
    sort_and_emit_draws_();
    const std::uint32_t n = static_cast<std::uint32_t>(selected.size());
    // C-005：L1@256 按本帧提交总数，不按带。
    if (light_frame_.submitted_count() > 256 && !warned_light_count_) {
        warned_light_count_ = true;
        new_over_lights_ = true;
        log::warn("light", log::format("光源数超过 256",
                               "本帧提交 " +
                                   std::to_string(light_frame_.submitted_count()) +
                                   " 盏（建议拆带）"));
    }
    if (n > frame_lights_max_) {
        frame_lights_max_ = n;
    }
    lights_.swap(selected);
    render_light_pass_(); // 内部会清空 lights_
    band_mask_active_ = false;
    lights_ = std::move(rest);
    finish_cpu();
    return true;
}

bool renderer::light_layer_in_band(std::int64_t layer) const {
    if (bands_.empty()) {
        return true;
    }
    for (const auto& kv : bands_) {
        if (layer >= kv.second.from && layer <= kv.second.to) {
            return true;
        }
    }
    return false;
}



double renderer::light_fill_ratio_() const noexcept {
    const double mw = static_cast<double>(
        (light_map_.w > 0) ? light_map_.w : ((fb_w_ / 2 > 0) ? (fb_w_ / 2) : 1));
    const double mh = static_cast<double>(
        (light_map_.h > 0) ? light_map_.h : ((fb_h_ / 2 > 0) ? (fb_h_ / 2) : 1));
    return static_cast<double>(frame_fill_px_) / (mw * mh);
}

renderer::light_stats_snapshot renderer::take_light_stats() noexcept {
    light_stats_snapshot s;
    // C-005：lights = 本帧提交总数（不是每带最大值，也不是池 alive）。
    s.lights = light_frame_.submitted_count();
    s.occluders = static_cast<std::uint32_t>(occluder_count());
    s.bands = static_cast<std::uint32_t>(bands_.size());
    s.commits = frame_commits_;
    s.pool_alive = light_pool_.alive_count();
    s.pool_peak = light_pool_.peak_count();
    s.fill_px = frame_fill_px_;
    s.fill_ratio = light_fill_ratio_();
    s.cpu_ms = frame_light_cpu_ms_;
    s.mask_ms = frame_light_mask_ms_;
    s.composite_ms = frame_light_composite_ms_;
    s.over_lights = new_over_lights_;
    s.over_fill = new_over_fill_;
    s.over_commits = new_over_commits_;
    new_over_lights_ = false;
    new_over_fill_ = false;
    new_over_commits_ = false;
    last_light_stats_ = s;
    return s;
}

// =============================================================================
//  本带对象掩码（self_only；2026-11-18 灾后恢复，第 7 步）
//
//  【为什么要它】self_only 的光只照"本带自己的对象"；
//    光 shader 采样一张 RGBA8 掩码，r=覆盖。
//  【什么时候画】commit 里、sort_and_emit_draws_ 之前（之后 items 就空了）。
//  【坐标】draw_items 的顶点是**窗口像素**；用 frame_box_ 反算到渲染盒 0..1。
//  ⚠️ 带掩码目前仍按 render 空间生成；自定义 light space 与 render 不同时，
//     self_only 的带掩码会与 light.fs 的采样空间不一致。0.1.1 先保留此限制。
//   修正：0.2.0修好了
// =============================================================================

void renderer::render_band_mask_(std::int64_t from, std::int64_t to) {
    const int bw = light::map_width;
    const int bh = light::map_height;
    ensure_render_target_(band_mask_, bw, bh, false);
    bind_render_target_(band_mask_);
    glDisable(GL_BLEND);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    std::vector<float> tris;
    for (const draw_item& it : draw_items_) {
        if (it.layer < from || it.layer > to) {
            continue;
        }
        if (it.vertex_begin + it.vertex_count > frame_vertices_.size()) {
            continue;
        }
        const vertex* v = frame_vertices_.data() + it.vertex_begin;
        const auto push = [&tris](const vertex& a) {
            tris.push_back(a.x);
            tris.push_back(a.y);
        };
        if (it.topology == 0) {
            for (std::uint32_t k = 1; k + 1 < it.vertex_count; ++k) {
                push(v[0]);
                push(v[k]);
                push(v[k + 1]);
            }
        } else {
            for (std::uint32_t k = 0; k < it.vertex_count; ++k) {
                push(v[k]);
            }
        }
    }
    if (tris.empty()) {
        unbind_render_target_();
        band_mask_active_ = false;
        return;
    }

    struct resources {
        gl_api::uint_t prog = 0;
        gl_api::uint_t vao = 0;
        gl_api::uint_t vbo = 0;
        gl_api::int_t u_box = -1;
        bool ready = false;
    };
    static resources r;
    if (!r.ready) {
        const char* vs_src = R"(#version 330 core
layout(location = 0) in vec2 a_pos;
uniform vec4 u_box;
void main() {
    vec2 ndc = vec2((a_pos.x - u_box.x) / max(u_box.z, 1.0),
                    (a_pos.y - u_box.y) / max(u_box.w, 1.0));
    gl_Position = vec4(ndc.x * 2.0 - 1.0, 1.0 - ndc.y * 2.0, 0.0, 1.0);
}
)";
        const char* fs_src = R"(#version 330 core
out vec4 frag;
void main() { frag = vec4(1.0, 0.0, 0.0, 1.0); }
)";
        const gl_api::uint_t vs = light_compile_stage(gl_api::vertex_shader, vs_src, "带掩码顶点");
        const gl_api::uint_t fs = light_compile_stage(gl_api::fragment_shader, fs_src, "带掩码片元");
        r.prog = light_link_stage(vs, fs);
        gl_api::delete_shader(vs);
        gl_api::delete_shader(fs);
        gl_api::gen_vertex_arrays(1, &r.vao);
        gl_api::gen_buffers(1, &r.vbo);
        gl_api::bind_vertex_array(r.vao);
        gl_api::bind_buffer(gl_api::array_buffer, r.vbo);
        gl_api::vertex_attrib_pointer(0, 2, GL_FLOAT, 0, 2 * sizeof(float), nullptr);
        gl_api::enable_vertex_attrib_array(0);
        gl_api::bind_vertex_array(0);
        r.u_box = gl_api::get_uniform_location(r.prog, "u_box");
        r.ready = true;
    }

    gl_api::bind_vertex_array(r.vao);
    gl_api::bind_buffer(gl_api::array_buffer, r.vbo);
    gl_api::buffer_data(gl_api::array_buffer,
                        static_cast<gl_api::sizeiptr_t>(tris.size() * sizeof(float)),
                        tris.data(), gl_api::stream_draw);
    gl_api::use_program(r.prog);
    if (r.u_box >= 0) {
        gl_api::uniform_4f(r.u_box, frame_box_[0], frame_box_[1],
                           frame_box_[2], frame_box_[3]);
    }
    gl_api::draw_arrays(GL_TRIANGLES, 0, static_cast<gl_api::int_t>(tris.size() / 2));
    gl_api::bind_vertex_array(0);
    unbind_render_target_();
    band_mask_active_ = true;
}

void renderer::debug_band_selftest_() {
    static bool done = false;
    if (done) {
        return;
    }
    const char* env = std::getenv("WAG_BAND_SELFTEST");
    if (env == nullptr || env[0] == '\0' || env[0] == '0') {
        return;
    }
    done = true;

    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, static_cast<int>(frame_pixel_[0]),
               static_cast<int>(frame_pixel_[1]));
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    std::string err;
    if (!light_band_declare("bg", 0, 0, err) ||
        !light_band_declare("top", 1, 1, err)) {
        fail_internal("带自检：声明失败（" + err + "）");
    }
    light::light red;
    red.x = -300.0f;
    red.y = 0.0f;
    red.radius = 260.0f;
    red.color = 0xFFFF0000u;
    red.intensity = 2.0f;
    red.layer = 0;
    red.softness = 2.0f;
    const std::uint64_t red_h = light_pool_.spawn(red);
    light::light green = red;
    green.x = 300.0f;
    green.color = 0xFF00FF00u;
    green.layer = 1;
    const std::uint64_t green_h = light_pool_.spawn(green);
    const std::uint64_t handles[2] = {red_h, green_h};
    light::submit_error serr;
    if (!light_submit(handles, 2, serr)) {
        fail_internal("带自检：submit 失败");
    }

    if (!light_commit("bg", err) || !light_commit("top", err)) {
        fail_internal("带自检：commit 失败（" + err + "）");
    }

    const auto to_px = [this](float world_x) {
        return static_cast<int>(frame_box_[0] +
                                (world_x + 960.0f) / 1920.0f * frame_box_[2]);
    };
    const int py = static_cast<int>(frame_box_[1] + frame_box_[3] * 0.5f);
    unsigned char left[4] = {0, 0, 0, 0};
    unsigned char right[4] = {0, 0, 0, 0};
    glReadPixels(to_px(-300.0f), py, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, left);
    glReadPixels(to_px(300.0f), py, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, right);
    const bool ok = (left[0] > 20 && left[1] < 5 &&
                     right[1] > 20 && right[0] < 5);
    log::record("band", log::format("自检",
                            ok ? "PASS：两条带各自着色、互不串色"
                               : "FAIL：带的 layer 过滤不对"));
    bands_.clear();
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
}


void renderer::debug_selfonly_selftest_() {
    static bool done = false;
    if (done) {
        return;
    }
    const char* env = std::getenv("WAG_SELFONLY_SELFTEST");
    if (env == nullptr || env[0] == '\0' || env[0] == '0') {
        return;
    }
    done = true;

    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, static_cast<int>(frame_pixel_[0]),
               static_cast<int>(frame_pixel_[1]));
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    const auto quad = [this](std::int64_t layer, float x, float y, float w,
                             float h, std::uint32_t color) {
        vertex v[4];
        v[0] = vertex{x, y, 0.0f, 0.0f, 0.0f, color};
        v[1] = vertex{x + w, y, 0.0f, 1.0f, 0.0f, color};
        v[2] = vertex{x + w, y - h, 0.0f, 1.0f, 1.0f, color};
        v[3] = vertex{x, y - h, 0.0f, 0.0f, 1.0f, color};
        draw_vertices(0, layer, 0.0, v, 4);
    };
    quad(0, -900.0f, 200.0f, 800.0f, 400.0f, 0xFF303030u);
    quad(2, 100.0f, 200.0f, 800.0f, 400.0f, 0xFF303030u);

    std::string err;
    if (!light_band_declare("ui", 2, 2, err)) {
        fail_internal("self_only 自检：声明带失败（" + err + "）");
    }
    light::light l;
    l.x = 0.0f;
    l.y = 0.0f;
    l.radius = 1200.0f;
    l.color = 0xFFFFFFFFu;
    l.intensity = 3.0f;
    l.layer = 2;
    l.r = light::reach::self_only;
    l.softness = 2.0f;
    const std::uint64_t lh = light_pool_.spawn(l);
    light::submit_error serr;
    if (!light_submit(&lh, 1, serr)) {
        fail_internal("self_only 自检：submit 失败");
    }
    if (!light_commit("ui", err)) {
        fail_internal("self_only 自检：commit 失败（" + err + "）");
    }

    const auto to_px = [this](float world_x) {
        return static_cast<int>(frame_box_[0] +
                                (world_x + 960.0f) / 1920.0f * frame_box_[2]);
    };
    const int py = static_cast<int>(frame_box_[1] + frame_box_[3] * 0.5f);
    unsigned char left[4] = {0, 0, 0, 0};
    unsigned char right[4] = {0, 0, 0, 0};
    glReadPixels(to_px(-500.0f), py, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, left);
    glReadPixels(to_px(500.0f), py, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, right);
    const bool ok = (left[0] < 80 && right[0] > left[0] + 40);
    log::record("selfonly", log::format("自检",
                            ok ? "PASS：光只落在本带对象上"
                               : "FAIL：光漏到带外对象"));
    band_mask_active_ = false;
    bands_.clear();
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
}

void renderer::debug_budget_selftest_() {
    static bool done = false;
    if (done) {
        return;
    }
    const char* env = std::getenv("WAG_BUDGET_SELFTEST");
    if (env == nullptr || env[0] == '\0' || env[0] == '0') {
        return;
    }
    done = true;

    std::string err;
    for (int i = 0; i < 9; ++i) {
        const std::string id = "b" + std::to_string(i);
        if (!light_band_declare(id, i, i, err)) {
            fail_internal("预算自检：声明带失败（" + err + "）");
        }
    }
    light::light tiny;
    tiny.radius = 1.0f;
    tiny.intensity = 1.0f;
    tiny.layer = 0;
    // C-003：先 spawn 进池，再一次性 submit；4096 额度按本帧累计。
    std::vector<std::uint64_t> handles;
    handles.reserve(309);
    for (int i = 0; i < 300; ++i) {
        tiny.x = static_cast<float>(i % 20) * 10.0f - 100.0f;
        handles.push_back(light_pool_.spawn(tiny));
    }
    light::light huge = tiny;
    huge.radius = 5000.0f;
    handles.push_back(light_pool_.spawn(huge));
    for (int i = 1; i < 9; ++i) {
        light::light one = tiny;
        one.x = 0.0f;
        one.layer = i;
        handles.push_back(light_pool_.spawn(one));
    }
    light::submit_error serr;
    if (!light_submit(handles.data(), handles.size(), serr)) {
        fail_internal("预算自检：submit 失败");
    }
    for (int i = 0; i < 9; ++i) {
        if (!light_commit("b" + std::to_string(i), err)) {
            fail_internal("预算自检：commit 失败（" + err + "）");
        }
    }
    const light_stats_snapshot s = take_light_stats();
    const bool ok = s.over_lights && s.over_fill && s.over_commits &&
                    s.lights >= 300 && s.commits == 9;
    log::record("budget", log::format("自检",
                            ok ? "PASS：256 / 32× / 8 次 三条线都触发"
                               : "FAIL：预算标记没有全部触发"));
    bands_.clear();
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
}
} // namespace wag::draw