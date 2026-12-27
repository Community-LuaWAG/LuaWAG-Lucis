// =============================================================================
// draw/renderer_restore.cpp —— 灾后重建：图片族后半 + 锚点/帧表/字形
//
// 【为什么单独一个文件】
// 2026-11-18 一次工具误操作把 renderer.cpp 的换行全部抹掉；
// 这份文件把"后来加在 renderer.cpp 里的、与光照无关的成员函数"重新实现，
// 从而不必把整个 renderer.cpp 重写一遍。
// 【它定义什么】
// create_image_from_rgba / update_image_region / destroy_image_internal /
// define_frames / image_frame_count / image_frame_rect /
// set_image_anchor / image_anchor / draw_quad / draw_glyphs /
// is_reserved_image_name
// 【它不定义什么】renderer.cpp 里已有的核心（加载/卸载/槽位/绘制批）。
// =============================================================================

#include "draw/renderer.hpp"

#include "draw/gl_api.hpp"
#include "error/error.hpp"
#include "log/log.hpp"

#if defined(WAG_HAVE_SDL3)
#include <SDL3/SDL_opengl.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace wag::draw {

bool renderer::is_reserved_image_name(const char* name) noexcept {
    return name != nullptr && name[0] == '_' && name[1] == '_';
}

bool renderer::is_reserved_image_handle(std::uint64_t handle) const noexcept {
    const std::uint32_t slot = static_cast<std::uint32_t>(handle & 0x1FFFFFu);
    const std::uint32_t gen = static_cast<std::uint32_t>(handle >> 21);
    if (slot >= images_.size()) {
        return false;
    }
    const image_slot& s = images_[slot];
    if (s.gen == 0 || s.gen != gen) {
        return false;
    }
    return is_reserved_image_name(s.name.c_str());
}

std::uint64_t renderer::create_image_from_rgba(const char* name, int w, int h,
                                               const unsigned char* rgba) {
    if (name == nullptr || *name == '\0' || w <= 0 || h <= 0 || rgba == nullptr) {
        error_value e;
        e.cls = error_class::boundary_validation;
        e.where = "create_image_from_rgba 的参数";
        e.got = "name / w / h / rgba 有空值或非正尺寸";
        e.want = "非空名 + 正尺寸 + 非空像素";
        fail_boundary(e);
    }

 // ---- ① 槽位（同族同名 ⇒ 覆盖 = 同槽位 + 代数 +1）----
    std::uint32_t slot = 0;
    {
        const auto it = image_by_name_.find(name);
        if (it != image_by_name_.end()) {
            slot = it->second;
            unload_image_slot_(slot);
            image_free_.pop_back();
        } else if (!image_free_.empty()) {
            slot = image_free_.back();
            image_free_.pop_back();
        } else {
            if (images_.size() >= image_family_capacity) {
                error_value e;
                e.cls = error_class::resource_failure;
                e.where = "create_image_from_rgba 的图片槽位";
                e.got = "图片族的槽位已满";
                e.want = "先卸载一些图片（容量见 image_family_capacity）";
                fail_boundary(e);
            }
            slot = static_cast<std::uint32_t>(images_.size());
            images_.push_back(image_slot{});
        }
    }

 // ---- ② 纹理（RGBA8、linear、clamp）----
    while (gl_api::get_error() != gl_api::no_error) {
    }
    gl_api::uint_t tex = 0;
    gl_api::gen_textures(1, &tex);
    if (tex == 0) {
        error_value e;
        e.cls = error_class::resource_failure;
        e.where = "create_image_from_rgba 的纹理创建";
        e.got = "glGenTextures 返回 0";
        e.want = "一个可用的纹理名（显存/驱动正常）";
        fail_boundary(e);
    }
    gl_api::bind_texture(GL_TEXTURE_2D, tex);
    gl_api::tex_parameter_i(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    gl_api::tex_parameter_i(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    gl_api::tex_parameter_i(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S,
                            static_cast<gl_api::int_t>(gl_api::clamp_to_edge));
    gl_api::tex_parameter_i(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T,
                            static_cast<gl_api::int_t>(gl_api::clamp_to_edge));
    gl_api::tex_image_2d(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, rgba);
    gl_api::bind_texture(GL_TEXTURE_2D, 0);

    const gl_api::enum_t upload_err = gl_api::get_error();
    if (upload_err != gl_api::no_error) {
        gl_api::delete_textures(1, &tex);
        char got_buf[64];
        std::snprintf(got_buf, sizeof(got_buf), "GL error 0x%X",
                      static_cast<unsigned>(upload_err));
        error_value e;
        e.cls = error_class::resource_failure;
        e.where = "create_image_from_rgba 的纹理上传";
        e.got = got_buf;
        e.want = "glTexImage2D 成功（显存/驱动正常）";
        e.sentence = "图集页纹理上传失败（常见原因是显存不足）";
        fail_boundary(e);
    }

 // ---- ③ 落槽 ----
    image_slot& s = images_[slot];
 // 【 / 】复用槽位：先清掉上一张图的帧表与锚点。
    s.frames.clear();
    s.ax = 0.0f;
    s.ay = 0.0f;
 // C-010/C-011：图集页落槽时清 kathetos（图集页是保留名，关联不会用到，
 // 但“槽位复用清属性”这条规则要一致，不能漏一条路径）。
    s.kathetos = 0;
    s.tex = tex;
    s.width = static_cast<std::uint32_t>(w);
    s.height = static_cast<std::uint32_t>(h);
    s.name = name;
    if (s.gen == 0) {
        s.gen = 1;
    }
    image_by_name_[name] = slot;
    warn_if_image_gen_too_high_(name, slot);
    update_image_watermark_();
    return (static_cast<std::uint64_t>(s.gen) << 21) |
           static_cast<std::uint64_t>(slot);
}

bool renderer::update_image_region(std::uint64_t handle, int x, int y, int w,
                                   int h, const unsigned char* rgba) {
    gl_api::uint_t tex = 0;
    double tw = 0.0;
    double th = 0.0;
    if (rgba == nullptr || w <= 0 || h <= 0) {
        return false;
    }
    if (!image_texture_(handle, tex, tw, th)) {
        return false;
    }
    if (x < 0 || y < 0 || static_cast<double>(x + w) > tw ||
        static_cast<double>(y + h) > th) {
        return false;
    }
    while (gl_api::get_error() != gl_api::no_error) {
    }
    gl_api::bind_texture(GL_TEXTURE_2D, tex);
    gl_api::tex_sub_image_2d(GL_TEXTURE_2D, 0, x, y, w, h, GL_RGBA,
                             GL_UNSIGNED_BYTE, rgba);
    gl_api::bind_texture(GL_TEXTURE_2D, 0);
    return gl_api::get_error() == gl_api::no_error;
}

void renderer::destroy_image_internal(const char* name) noexcept {
    if (name == nullptr) {
        return;
    }
    const auto it = image_by_name_.find(name);
    if (it == image_by_name_.end()) {
        return;
    }
    unload_image_slot_(it->second);
    update_image_watermark_();
}

void renderer::define_frames(std::uint64_t handle,
                             const std::vector<frame_rect>& rects) {
    gl_api::uint_t tex = 0;
    double tex_w = 0.0;
    double tex_h = 0.0;
    if (!image_texture_(handle, tex, tex_w, tex_h)) {
        error_value e;
        e.cls = error_class::boundary_validation;
        e.where = "define_frames 的图片句柄";
        e.got = std::to_string(handle);
        e.want = "一个仍有效的图片句柄（同名覆盖 / 卸载后旧句柄失效）";
        e.sentence = "给已失效的图片句柄挂帧表";
        fail_boundary(e);
    }
    if (rects.empty()) {
        error_value e;
        e.cls = error_class::boundary_validation;
        e.where = "define_frames 的帧表";
        e.got = "空表";
        e.want = "至少一个 {x, y, w, h} 矩形；不想要帧表就不要调用本函数";
        fail_boundary(e);
    }
    if (rects.size() > 65535u) {
        error_value e;
        e.cls = error_class::boundary_validation;
        e.where = "define_frames 的帧数";
        e.got = std::to_string(rects.size());
        e.want = "<= 65535（container.frame 是 u16）";
        fail_boundary(e);
    }
    for (std::size_t k = 0; k < rects.size(); ++k) {
        const frame_rect& f = rects[k];
        const bool bad = (f.w == 0 || f.h == 0 ||
                          static_cast<double>(f.x) + static_cast<double>(f.w) > tex_w ||
                          static_cast<double>(f.y) + static_cast<double>(f.h) > tex_h);
        if (!bad) {
            continue;
        }
        error_value e;
        e.cls = error_class::boundary_validation;
        e.where = "define_frames 的第 " + std::to_string(k) + " 帧";
        char got_buf[128];
        std::snprintf(got_buf, sizeof(got_buf),
                      "x=%u y=%u w=%u h=%u（纹理 %ux%u）",
                      static_cast<unsigned>(f.x), static_cast<unsigned>(f.y),
                      static_cast<unsigned>(f.w), static_cast<unsigned>(f.h),
                      static_cast<unsigned>(tex_w),
                      static_cast<unsigned>(tex_h));
        e.got = got_buf;
        e.want = "w/h > 0 且整个矩形落在纹理像素范围内";
        e.sentence = "帧矩形越出纹理";
        fail_boundary(e);
    }
    const std::uint32_t slot = static_cast<std::uint32_t>(handle & 0x1FFFFFu);
    images_[slot].frames = rects;
}

std::uint32_t renderer::image_frame_count(std::uint64_t handle) const {
    const std::uint32_t slot = static_cast<std::uint32_t>(handle & 0x1FFFFFu);
    const std::uint32_t gen = static_cast<std::uint32_t>(handle >> 21);
    if (slot >= images_.size()) {
        return 0;
    }
    const image_slot& s = images_[slot];
    if (s.gen == 0 || s.gen != gen) {
        return 0;
    }
    return s.frames.empty() ? 1u : static_cast<std::uint32_t>(s.frames.size());
}

bool renderer::image_frame_rect(std::uint64_t handle, std::uint32_t frame,
                                frame_rect& out) const {
    const std::uint32_t slot = static_cast<std::uint32_t>(handle & 0x1FFFFFu);
    const std::uint32_t gen = static_cast<std::uint32_t>(handle >> 21);
    if (slot >= images_.size()) {
        return false;
    }
    const image_slot& s = images_[slot];
    if (s.gen == 0 || s.gen != gen) {
        return false;
    }
    if (s.frames.empty()) {
        if (frame != 0u) {
            return false;
        }
        out = frame_rect{0u, 0u, s.width, s.height};
        return true;
    }
    if (frame >= s.frames.size()) {
        return false;
    }
    out = s.frames[frame];
    return true;
}

void renderer::set_image_anchor(std::uint64_t handle, double ax, double ay) {
    gl_api::uint_t tex = 0;
    double tex_w = 0.0;
    double tex_h = 0.0;
    if (!image_texture_(handle, tex, tex_w, tex_h)) {
        error_value e;
        e.cls = error_class::boundary_validation;
        e.where = "anchor 的图片句柄";
        e.got = image_desc_(handle);
        e.want = "一个仍有效的图片句柄（同名覆盖 / 卸载后旧句柄失效）";
        fail_boundary(e);
    }
    if (!std::isfinite(ax) || !std::isfinite(ay)) {
        error_value e;
        e.cls = error_class::boundary_validation;
        e.where = "anchor 的 ax / ay";
        char got_buf[96];
        std::snprintf(got_buf, sizeof(got_buf), "ax=%g ay=%g", ax, ay);
        e.got = got_buf;
        e.want = "有限实数（归一化；默认 0,0 = 左上；允许 0..1 之外）";
        fail_boundary(e);
    }
    const std::uint32_t slot = static_cast<std::uint32_t>(handle & 0x1FFFFFu);
    images_[slot].ax = static_cast<float>(ax);
    images_[slot].ay = static_cast<float>(ay);
}

bool renderer::image_anchor(std::uint64_t handle, double& out_ax,
                            double& out_ay) const {
    const std::uint32_t slot = static_cast<std::uint32_t>(handle & 0x1FFFFFu);
    const std::uint32_t gen = static_cast<std::uint32_t>(handle >> 21);
    if (slot >= images_.size()) {
        return false;
    }
    const image_slot& s = images_[slot];
    if (s.gen == 0 || s.gen != gen) {
        return false;
    }
    out_ax = static_cast<double>(s.ax);
    out_ay = static_cast<double>(s.ay);
    return true;
}

void renderer::set_image_kathetos(std::uint64_t color_handle,
                                  std::uint64_t kathetos_handle) {
 // ---- ① 颜色图：必须是仍有效、且不是引擎保留图 ----
 // 【为什么这里报 L3 而不是像 anchor 那样在 Lua 层 luaL_error】
 //   C-010 明确“设置 / 清除是命令”：color 无效 / 保留、kathetos 无效 / 保留
 //   都按 L3。fail_boundary 才会被 pcall 接住并保留 where / got / want；
 //   luaL_error 在边界层会按 L2 处理，且丢诊断字段。
    gl_api::uint_t color_tex = 0;
    double color_w = 0.0;
    double color_h = 0.0;
    if (!image_texture_(color_handle, color_tex, color_w, color_h)) {
        error_value e;
        e.cls = error_class::boundary_validation;
        e.where = "image.kathetos 的 color_handle";
        e.got = image_desc_(color_handle);
        e.want = "一个仍有效的图片句柄（同名覆盖 / 卸载后旧句柄失效）";
        e.sentence = "给失效的颜色图设置 kathetos 关联";
        fail_boundary(e);
    }
    const std::uint32_t color_slot =
        static_cast<std::uint32_t>(color_handle & 0x1FFFFFu);
    if (is_reserved_image_name(images_[color_slot].name.c_str())) {
        error_value e;
        e.cls = error_class::boundary_validation;
        e.where = "image.kathetos 的 color_handle";
        e.got = images_[color_slot].name;
        e.want = "作者图片（引擎保留的字体图集页不能作为颜色图）";
        e.sentence = "对引擎保留图片设置 kathetos 关联";
        fail_boundary(e);
    }

 // ---- ② kathetos 句柄：0 = 清除；否则必须是仍有效、非保留的图片 ----
    if (kathetos_handle != 0) {
        gl_api::uint_t kath_tex = 0;
        double kath_w = 0.0;
        double kath_h = 0.0;
        if (!image_texture_(kathetos_handle, kath_tex, kath_w, kath_h)) {
            error_value e;
            e.cls = error_class::boundary_validation;
            e.where = "image.kathetos 的 kathetos_handle";
            e.got = image_desc_(kathetos_handle);
            e.want = "一个仍有效的图片句柄（或 0 清除；nil 在 Lua 层转成 0）";
            e.sentence = "kathetos 句柄已失效";
            fail_boundary(e);
        }
        const std::uint32_t kath_slot =
            static_cast<std::uint32_t>(kathetos_handle & 0x1FFFFFu);
        if (is_reserved_image_name(images_[kath_slot].name.c_str())) {
            error_value e;
            e.cls = error_class::boundary_validation;
            e.where = "image.kathetos 的 kathetos_handle";
            e.got = images_[kath_slot].name;
            e.want = "作者图片（引擎保留的字体图集页不能作为 kathetos 图）";
            e.sentence = "对引擎保留图片设置 kathetos 关联";
            fail_boundary(e);
        }
    }

 // ---- ③ 落字段：只写句柄 ----
 // 【不查帧表 / 不查尺寸】C-010 / C-011 已定：帧表可能在关联之后才
 //   define_frames；尺寸与帧数不匹配在绘制时才 L3。这里只存句柄。
 // 【不 flush / 不进排序键】它是批状态（C-011）：发射时换纹理才 flush。
    images_[color_slot].kathetos = kathetos_handle;
}

bool renderer::image_kathetos(std::uint64_t color_handle,
                              std::uint64_t& out_kathetos) const {
    const std::uint32_t slot =
        static_cast<std::uint32_t>(color_handle & 0x1FFFFFu);
    const std::uint32_t gen =
        static_cast<std::uint32_t>(color_handle >> 21);
    if (slot >= images_.size()) {
        return false;
    }
    const image_slot& s = images_[slot];
    if (s.gen == 0 || s.gen != gen) {
        return false;
    }
 // C-010：查询对保留图返回 nil（不报错），不采用 anchor 的 L3 例外。
    if (is_reserved_image_name(s.name.c_str())) {
        return false;
    }
 // 悬空引用可见：即使存储的 kathetos 句柄已失效，也原样返回。
    out_kathetos = s.kathetos;
    return true;
}

bool renderer::image_has_frames_(std::uint64_t handle) const {
    const std::uint32_t slot = static_cast<std::uint32_t>(handle & 0x1FFFFFu);
    const std::uint32_t gen = static_cast<std::uint32_t>(handle >> 21);
    if (slot >= images_.size()) {
        return false;
    }
    const image_slot& s = images_[slot];
    if (s.gen == 0 || s.gen != gen || s.tex == 0) {
        return false;
    }
    return !s.frames.empty();
}

renderer::kathetos_binding renderer::resolve_kathetos_(
    std::uint64_t color_image, bool use_frame, std::uint32_t frame,
    const frame_rect* color_rect, double color_w, double color_h) const {
 // 【无关联是常态】不是错误：颜色图没有挂 kathetos 时，法线缓冲写默认法线，
 //   场景 shader 绑默认法线纹理（C-012：有数据未喂 kathetos 写 (0,0,1)）。
    kathetos_binding out;
    if (color_image == 0) {
        return out;
    }
    std::uint64_t kath = 0;
    if (!image_kathetos(color_image, kath) || kath == 0) {
        return out;
    }
 // 【绘制时 L3：悬空引用】C-011：卸载/同名覆盖后关联保持悬空，查询可见，
 //   绘制时必须报错，不能静默退回默认法线。
    gl_api::uint_t kath_tex = 0;
    double kath_w = 0.0;
    double kath_h = 0.0;
    if (!image_texture_(kath, kath_tex, kath_w, kath_h)) {
        error_value e;
        e.cls = error_class::boundary_validation;
        e.where = "绘制时的 kathetos 关联";
        e.got = "颜色图 " + image_desc_(color_image) +
                " 关联的 kathetos 句柄 " + std::to_string(kath) +
                "（" + image_desc_(kath) + "）";
        e.want = "仍有效的图片句柄；kathetos 图卸载或同名覆盖后旧关联不会自动清除";
        e.sentence = "绘制项引用了已失效的 kathetos 图";
        fail_boundary(e);
    }
    out.tex = kath_tex;

 // 【非容器绘制不查帧表】C-010/C-011：draw_image / draw_quad / draw_vertices /
 //   draw_mesh 直接用 UV；整图对整图，归一化 UV 原样映射。
    if (!use_frame || color_rect == nullptr) {
        return out;
    }

 // ---- 容器发射：C-011 的帧表规则 ----
 // 颜色图无帧表 ⇒ 整图；kathetos 有帧表时必须恰好 1 帧（否则无法与颜色图
 // 同帧对应），这一点按 C-007「若有帧表，帧数必须与颜色图一致」执行。
    const bool color_has_frames = image_has_frames_(color_image);
    const bool kath_has_frames = image_has_frames_(kath);
    const std::uint32_t color_frames = image_frame_count(color_image);
    const std::uint32_t kath_frames = image_frame_count(kath);
    if (kath_has_frames && color_has_frames && color_frames != kath_frames) {
        error_value e;
        e.cls = error_class::boundary_validation;
        e.where = "容器绘制时的 kathetos 帧表";
        e.got = "颜色图 " + image_desc_(color_image) + " 有 " +
                std::to_string(color_frames) + " 帧；kathetos 图 " +
                image_desc_(kath) + " 有 " + std::to_string(kath_frames) + " 帧";
        e.want = "帧数相等；或让 kathetos 图不挂帧表（整图一张法线）";
        e.sentence = "颜色图与 kathetos 图的帧数不一致";
        fail_boundary(e);
    }
    if (kath_has_frames && !color_has_frames && kath_frames != 1u) {
        error_value e;
        e.cls = error_class::boundary_validation;
        e.where = "容器绘制时的 kathetos 帧表";
        e.got = "颜色图 " + image_desc_(color_image) + " 无帧表；kathetos 图 " +
                image_desc_(kath) + " 有 " + std::to_string(kath_frames) + " 帧";
        e.want = "颜色图无帧表时 kathetos 不挂帧表（整图一张法线），或只挂 1 帧";
        e.sentence = "颜色图无帧表而 kathetos 图有多帧";
        fail_boundary(e);
    }

 // ---- 取两边各自的采样矩形（像素）----
 // 颜色图无帧表时 color_rect 由 draw_container_quad 传整图矩形；这里再以
 // image_has_frames_ 为准，避免把「无表 frame=0」误当成帧表。
    frame_rect cr{0u, 0u, static_cast<std::uint32_t>(color_w),
                  static_cast<std::uint32_t>(color_h)};
    if (color_has_frames) {
        cr = *color_rect;
    }
    frame_rect kr{0u, 0u, static_cast<std::uint32_t>(kath_w),
                  static_cast<std::uint32_t>(kath_h)};
    if (kath_has_frames) {
 // 帧数相等已在上面校验；若还取不到，属于内部不一致，按 L3 报出。
        if (!image_frame_rect(kath, frame, kr)) {
            error_value e;
            e.cls = error_class::boundary_validation;
            e.where = "容器绘制时的 kathetos 帧号";
            e.got = "frame=" + std::to_string(frame) + "（kathetos 帧数 " +
                    std::to_string(kath_frames) + "）";
            e.want = "0 <= frame < kathetos 帧数";
            e.sentence = "kathetos 图的帧号越界";
            fail_boundary(e);
        }
    }

 // ---- 归一化 UV 仿射 ----
 // v_uv 是颜色图**整张纹理**的归一化 UV（顶点着色器除以颜色图尺寸）。
 // 把颜色帧矩形内的局部 UV 映射到 kathetos 帧矩形；矩形不同也可以。
    const double cw = std::max(1.0, color_w);
    const double ch = std::max(1.0, color_h);
    const double kw = std::max(1.0, kath_w);
    const double kh = std::max(1.0, kath_h);
    const double crw = std::max(1.0, static_cast<double>(cr.w));
    const double crh = std::max(1.0, static_cast<double>(cr.h));
    out.uv[0] = static_cast<gl_api::float_t>((cw * kr.w) / (crw * kw));
    out.uv[1] = static_cast<gl_api::float_t>((ch * kr.h) / (crh * kh));
    out.uv[2] = static_cast<gl_api::float_t>(
        (static_cast<double>(kr.x) -
         static_cast<double>(cr.x) * static_cast<double>(kr.w) / crw) / kw);
    out.uv[3] = static_cast<gl_api::float_t>(
        (static_cast<double>(kr.y) -
         static_cast<double>(cr.y) * static_cast<double>(kr.h) / crh) / kh);
    return out;
}

void renderer::collect_quad(std::uint64_t image, std::int64_t layer, double z,
                            const double xy[8], double u0, double v0,
                            double u1, double v1) {
    const vertex quad[4] = {
        {static_cast<float>(xy[0]), static_cast<float>(xy[1]), 0.0f,
         static_cast<float>(u0), static_cast<float>(v0), 0xFFFFFFFFu},
        {static_cast<float>(xy[2]), static_cast<float>(xy[3]), 0.0f,
         static_cast<float>(u1), static_cast<float>(v0), 0xFFFFFFFFu},
        {static_cast<float>(xy[4]), static_cast<float>(xy[5]), 0.0f,
         static_cast<float>(u1), static_cast<float>(v1), 0xFFFFFFFFu},
        {static_cast<float>(xy[6]), static_cast<float>(xy[7]), 0.0f,
         static_cast<float>(u0), static_cast<float>(v1), 0xFFFFFFFFu},
    };
    draw_vertices(image, layer, z, quad, 4);
}

void renderer::draw_quad(std::uint64_t image, std::int64_t layer, double z,
                         const double* points) {
    if (points == nullptr) {
        error_value e;
        e.cls = error_class::boundary_validation;
        e.where = "draw_quad 的点数组";
        e.got = "nullptr";
        e.want = "12 个数（4 个角 × x,y,z）";
        fail_boundary(e);
    }
    if (!std::isfinite(z)) {
        error_value e;
        e.cls = error_class::boundary_validation;
        e.where = "draw_quad 的 z";
        e.got = std::isnan(z) ? "nan" : "inf";
        e.want = "有限实数";
        fail_boundary(e);
    }
    double tex_w = 1.0;
    double tex_h = 1.0;
    if (image != 0) {
        gl_api::uint_t tex = 0;
        if (!image_texture_(image, tex, tex_w, tex_h)) {
            error_value e;
            e.cls = error_class::boundary_validation;
            e.where = "draw_quad 的 image";
            e.got = image_desc_(image);
            e.want = "一个仍有效的图片句柄（0 = 白纹理）";
            fail_boundary(e);
        }
    }
    const double xy[8] = {points[0], points[1], points[3], points[4],
                          points[6], points[7], points[9], points[10]};
    collect_quad(image, layer, z, xy, 0.0, 0.0, tex_w, tex_h);
}

void renderer::draw_glyphs(std::uint64_t image, std::int64_t layer, double z,
                           const double* flat, std::size_t count) {
    constexpr std::size_t kPerGlyph = 9;
    if (count == 0) {
        return;
    }
    if (flat == nullptr || count % kPerGlyph != 0) {
        error_value e;
        e.cls = error_class::boundary_validation;
        e.where = "draw_glyphs 的数组";
        e.got = "空指针或长度不是 9 的倍数";
        e.want = "每图元 9 个数（x,y,w,h,u,v,uw,uh,color）";
        fail_boundary(e);
    }
    const std::size_t glyphs = count / kPerGlyph;
    for (std::size_t k = 0; k < glyphs; ++k) {
        const double* g = flat + k * kPerGlyph;
        const double x = g[0];
        const double y = g[1];
        const double w = g[2];
        const double h = g[3];
        const double u = g[4];
        const double v = g[5];
        const double uw = g[6];
        const double vh = g[7];
        const auto color = static_cast<std::uint32_t>(g[8]);
        vertex q[4];
        q[0] = vertex{static_cast<float>(x), static_cast<float>(y), 0.0f,
                      static_cast<float>(u), static_cast<float>(v), color};
        q[1] = vertex{static_cast<float>(x + w), static_cast<float>(y), 0.0f,
                      static_cast<float>(u + uw), static_cast<float>(v), color};
        q[2] = vertex{static_cast<float>(x + w),
                      static_cast<float>(y - h), 0.0f,
                      static_cast<float>(u + uw),
                      static_cast<float>(v + vh), color};
        q[3] = vertex{static_cast<float>(x),
                      static_cast<float>(y - h), 0.0f,
                      static_cast<float>(u),
                      static_cast<float>(v + vh), color};
        draw_vertices(image, layer, z, q, 4);
    }
}

} // namespace wag::draw
