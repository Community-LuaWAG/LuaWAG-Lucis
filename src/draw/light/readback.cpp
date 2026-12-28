// =============================================================================
//  draw/light/readback.cpp —— light.read 的 GPU 回读（C-021）
//
//  【它负责什么】
//    · 把世界坐标 (x, y) 投到光图 UV；
//    · 在光图上做半分辨率双线性采样（读 4 个纹素，CPU 混合）；
//    · 每帧 64 次上限，超过记一次 L2；
//    · 越界 / 没有光图 ⇒ 输出 0，不报错。
//
//  【它不负责什么】
//    · 不重算光池、不重画光通道、不读合成后的场景；
//    · 不乘曝光（读的是 pre-exposure 值）；
//    · 不改 viewport / scissor / draw framebuffer（只临时换读 FBO）。
//
//  【为什么单独一个文件】（C-027）
//    光图与光通道在 pass.cpp；这里只做“读回”这一件事，单独成文件后
//    读回逻辑不依赖 pass.cpp 的静态 shader 状态，也便于单独审查。
//
//  【为什么 CPU 侧做双线性】
//    光图是 RGBA16F，纹理过滤在采样时由 GL 完成；而 glReadPixels 只给
//    纹素值，不经过过滤。要得到“与采样器一致的半分辨率双线性”，要么
//    用 4 个相邻纹素在 CPU 混合，要么临时画一次全屏。前者只读 4 个
//    像素、不改任何 GL 绘制状态，是这里唯一的路径。
//
//  【为什么用 GL_READ_FRAMEBUFFER 而不是 GL_FRAMEBUFFER】
//    调用点可能在场景目标仍绑定时读（例如 commit 之后、帧末之前）。
//    只换读 FBO 不会动 draw FBO，也不会影响随后继续绘制的场景目标。
//
//  【读回的是什么值】
//    光图是 RGBA16F 的累加辐照度：RGB 是光，A 不参与光强。这里只输出 RGB，
//    且不做任何 clamp —— 负值是合法的“黑光”，过曝值也保留，交给调用者决定。
//
//  【为什么不用 glReadPixels 一次读 2×2】
//    2×2 需要自己算行对齐与像素打包，而且四个角与权重的对应关系不再直观；
//    4 次 1×1 读取在 64 次/帧的上限下开销可以忽略，代码却更容易逐项核对。
//
//  【为什么每帧 64 次而不是 256】
//    读回会强制 GPU 同步（glReadPixels 等结果）；64 次已够玩法轮询，
//    再多就是“每帧逐像素扫描”，那是诊断工具而不是游戏逻辑。
// =============================================================================
//
//  【C-021 逐条对应】这一节把契约条文与实现位置一一对上，改代码时先看它。
//
//  1. 语义：读光图（pre-exposure），不是读合成后的场景，也不是重算光池。
//     → 本文件只访问 light_map_，不访问 scene_target_，也不碰 light_pool_。
//  2. API：wag.light.read(x, y) → { r, g, b }。
//     → Lua 绑定在 script/primitives.cpp 的 l_light_read_value；本文件只出
//       三个 float，表的组装在原语层。
//  3. 世界坐标 → 光图 UV，与 u_light_uv 同一套变换。
//     → 见下面 u/v 两行：使用 light_space_ 的 l/b/w/h，与 light.vs 的
//       (p - u_light_space.xy) / u_light_space.zw 完全同式。
//     → 不引入 viewport / render_space_：光图覆盖的是 light space。
//  4. 半分辨率双线性。
//     → 光图固定 960×540；按纹素中心 (i+0.5) 取四个角混合，见下文。
//  5. 时机：在 commit 之后调用才有本帧意义；无显式 band 时读上一帧。
//     → 本文件不判断时机，也不缓存“本帧是否 commit 过”。光图本身就是
//       “最近一次有光的光通道”留下的内容；无 band 的默认单带在 end_frame
//       的光通道里才画，所以逻辑钩子里读到的是上一帧 —— 与 u_light 同规。
//     → 不为了“读到本帧”而提前画光通道：那会让光在错误的位置出现。
//  6. 越界：返回 { 0, 0, 0 }，不报错。
//     → UV 在 [0,1] 之外直接返回；这是查询，不是命令，不产生 L3。
//     → 恰好落在边上仍算图内（边界点也是光图上的点）。
//  7. 曝光：读 pre-exposure 值，不乘曝光。
//     → 本文件从不读 exposure_；曝光只在合成里乘一次。
//  8. 路径：GPU 回读（glReadPixels 或等效 PBO）；只在显式调用时发生。
//     → 没有后台读回、没有预读、没有缓存；每次调用最多 4 次 1×1 读取。
//     → 不使用 PBO：PBO 需要双缓冲与帧间同步，单次查询用直接回读更简单。
//  9. 频率上限：每帧 64 次；超过 ⇒ L2 一次；超过后的返回值由实现定。
//     → 本实现取“返回 0”，并在第一次超限时记一条 L2；同帧不再重复。
//     → 计数在 begin_frame 清零（renderer.cpp），不是在这里清。
//     → 64 次是“调用次数”，不是“成功读回次数”：越界调用也计数。
//       这样脚本不能靠“越界调用不计数”绕过频率护栏。
//  10. 失败：没有光图（从未 commit）⇒ 返回 { 0, 0, 0 }，不报错。
//     → light_map_.fbo == 0 即“从未有光通道画过”；空 commit 不建光图。
//  11. 验收：读回值与光图一致；band 隔离下读各自光图；自定义 light space
//      不偏；越界为 0；超过 64 有 L2。
//     → 光图只有一张：每次有光 commit 的光通道清空并重画它，因此“读各自
//       光图”实际是“读最近一次 commit 留下的那张”；这正是契约第 5 条的
//       时机语义。验收时在 commit 之后立即读。
//
//  【坐标换算的完整推导】写在这里，避免读者去猜 0.5 从哪来。
//
//  设光图宽 W、高 H，世界点 p，light space 矩形 (l, b, w, h)：
//    u = (p.x - l) / w
//    v = (p.y - b) / h
//  u/v 是归一化 UV（0 在左/下，1 在右/上），与纹理的 s/t 同向。
//  纹素 i 的中心在归一化坐标 (i + 0.5) / W，因此：
//    fx = u * W - 0.5   （浮点纹素坐标，整数部分 = 左/下纹素下标）
//    fy = v * H - 0.5
//  x0 = floor(fx)，tx = fx - x0；y0 = floor(fy)，ty = fy - y0。
//  四角权重：
//    w00 = (1 - tx)(1 - ty)  左/下
//    w10 = tx(1 - ty)        右/下
//    w01 = (1 - tx)ty        左/上
//    w11 = tx·ty             右/上
//  下标夹到 [0, W-1] / [0, H-1]：UV 为 0 或 1 时 fx/fy 为 -0.5 或 W-0.5，
//  x0 会取 -1 或 W-1，x0+1 会取 W；夹取后等价于 GL_CLAMP_TO_EDGE。
//
//  【为什么不用 GPU 的线性过滤】
//  light_map_ 的纹理参数确实是 GL_LINEAR（targets.cpp），但 glReadPixels
//  不经过纹理采样器，它读的是纹素本身。所以要么在 CPU 混合，要么为了
//  一次查询再画一个全屏 quad —— 后者会改 GL 状态、产生额外 draw call，
//  且需要临时 shader/VAO；本文件选前者。
//
//  【为什么只动 READ 绑定】
//  场景绘制期间，DRAW 绑定是 scene_target_，READ 绑定可能是同一个或 0。
//  若这里用 GL_FRAMEBUFFER 绑定光图，会把 DRAW 也切走，随后脚本继续
//  绘制就会画进光图 —— 这是一个只有截图才能发现的静默错误。
//  ⇒ 用 GL_READ_FRAMEBUFFER 只切读侧，读完恢复原 READ 绑定；DRAW 从未改。
//
//  【GL 状态清单】本文件读/写哪些状态：
//    · 读：GL_READ_FRAMEBUFFER_BINDING（保存/恢复）；
//    · 写：GL_READ_FRAMEBUFFER（临时绑光图，随后恢复）；
//    · 不碰：GL_DRAW_FRAMEBUFFER、viewport、scissor、blend、program、
//      texture、VAO；所以调用方不需要保存/恢复任何绘制状态。
//    · glReadPixels 的 pack 对齐：每次 1 个 RGBA float = 16 字节，默认
//      GL_PACK_ALIGNMENT=4 已满足，不需要改；调用结束后也不需要还原。
//
//  【错误级别】
//    · 参数非法（非数字 / 非有限）⇒ 在 Lua 原语层报 L3，不进本函数；
//    · 没有光图 / 越界 ⇒ 不是错误，返回 0；
//    · 超过 64 次 ⇒ L2，仅一次；之后同帧调用继续返回 0，不再警告。
//  这样“查询类不因数据状态报错、只对调用者给的参数报错”的既有纪律
//  在 light.read 上保持不变。
//
//  【与 C-014 的边界】
//  C-014 的 u_light 采样是“场景 shader 自己读光图”，本文件是“CPU 读回”。
//  两者共用同一张 light_map_ 与同一个世界→UV 公式，但路径完全分开：
//  u_light 尚未实现（下一批），不要因为实现 light.read 就顺手把 uniform
//  加进场景 shader —— 那属于 C-014，不在本批范围内。
//
//  【与 C-022 的边界】
//  light.cast 是纯 CPU 几何查询（不碰 GL）；本文件是 GPU 回读。两者只
//  共享“每帧上限 + 超限 L2 一次”的形状，但计数变量、上限数字、返回值
//  都各自独立，不合并成“查询预算”。
//
//  【为什么不用 PBO】
//  PBO 回读要 glMapBufferRange / fence 同步，至少两次调用才能拿到数据；
//  单点查询直接 glReadPixels 更短、更可预测，也不会在驱动里留下映射。
//  若将来需要整张光图回读（诊断工具），再评估 PBO。
//
//  【为什么不做缓存】
//  光图在每次有光 commit 时都会变；缓存一个点的值会让“commit 之后读到
//  旧值”，违反 C-021 的时机语义。读回本来就受 64 次/帧约束，不需要
//  用缓存换性能。
//
//  【测试提示】
//  临时把 4 个角的权重/下标打印出来可以核对双线性；但正式代码不打印，
//  因为每次读回都打印会刷爆日志（L1 不带帧号，更难定位）。
//  自检请用 Project 实机测试或探针：读中心 / 读越界 / 连读 65 次看 L2。
//
//  【为什么本文件没有 WAG_LIGHT_READ_SELFTEST】
//  读回依赖真实光通道画出的光图；引擎内已有 WAG_LIGHT_SELFTEST 等自检。
//  把读回自检放在 Project 里，可以用真实 Lua 路径同时验证绑定与返回值。
//
//  【注释量说明】
//  本文件按项目约定保持高注释量：上面这些说明是为了让后来者不必靠猜。
// =============================================================================

#include "draw/renderer.hpp"

#include "log/log.hpp"

#if defined(WAG_HAVE_SDL3)
#include <SDL3/SDL_opengl.h>
#endif

#include <cmath>
#include <string>

namespace wag::draw {

namespace {
// 每帧读回上限（C-021）。超过 ⇒ L2 一次；返回值固定 0。
// 【为什么是 64 而不是 256】读回会强制 GPU 同步；64 次已足够玩法轮询，
//   再多就是“每帧逐像素扫描”，那是诊断工具，不是游戏逻辑。
constexpr std::uint32_t kLightReadCap = 64;

// 【读回的 GL 状态快照】只保存读 FBO 绑定，读完原样恢复。
// 为什么不保存 viewport/scissor：glReadPixels 不读它们，也不改它们；
//   读回的坐标是 FBO 的像素坐标，与当前 viewport 无关。
struct read_guard {
    gl_api::uint_t prev_read = 0;
};

// 【进入读回】记下当前读 FBO，绑到光图。
// 【为什么参数是 uint_t 而不是 render_target】render_target 是 renderer 的
//   私有嵌套类型，文件级辅助函数不能命名它；这里只需要 FBO 名字。
read_guard begin_read(gl_api::uint_t fbo) {
    read_guard g;
    GLint prev = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prev);
    g.prev_read = static_cast<gl_api::uint_t>(prev);
    gl_api::bind_framebuffer(gl_api::read_framebuffer, fbo);
    return g;
}

// 【退出读回】把读 FBO 还给调用方。
// 注意：只恢复 READ 绑定；DRAW 绑定从未被改过。
void end_read(const read_guard& g) {
    gl_api::bind_framebuffer(gl_api::read_framebuffer, g.prev_read);
}

// 【一个纹素的 RGBA 值】glReadPixels 需要 4 个 float 的缓冲；
//   这里收成结构体，避免下面写 4 个平行的 4 元数组。
struct texel {
    float c[4] = {0.0f, 0.0f, 0.0f, 0.0f};
};

// 【读一个纹素】坐标先夹到 [0, size-1]，保证不会因边界浮点误差越界。
// 光图只有一个颜色附件，默认读缓冲就是它，不需要 glReadBuffer。
texel read_texel(int x, int y) {
    texel t;
    glReadPixels(x, y, 1, 1, GL_RGBA, GL_FLOAT, t.c);
    return t;
}

// 【把下标夹进图内】双线性需要 x0+1 / y0+1；UV 恰在 1 时它们会越界。
int clamp_index(int v, int n) {
    return (v < 0) ? 0 : ((v >= n) ? (n - 1) : v);
}
} // namespace

void renderer::light_read(float x, float y, float out_rgb[3]) {
    // 输出先清零：任何提前返回都代表“没有光图 / 越界 / 超上限”。
    out_rgb[0] = 0.0f;
    out_rgb[1] = 0.0f;
    out_rgb[2] = 0.0f;

#if defined(WAG_HAVE_SDL3)
    // 【上限在 GL 之前】超限时连读都不读，避免“报错还继续付 GPU 停顿”。
    // 【为什么警告每帧一次】上限本身就是每帧 64；每帧最多提示一次即可，
    //   否则脚本循环里会每调用一次刷一条 L2。warned_light_reads_ 在
    //   begin_frame 清零。
    if (frame_light_reads_ >= kLightReadCap) {
        if (!warned_light_reads_) {
            warned_light_reads_ = true;
            log::warn("light", log::format(
                "light.read 超过每帧上限",
                "本帧已读回 " + std::to_string(frame_light_reads_) +
                    " 次（上限 " + std::to_string(kLightReadCap) + "）"));
        }
        return;
    }
    ++frame_light_reads_;

    // 【没有光图】从未渲染过光（light_map_ 还没建）⇒ 返回 0，不报错。
    //   注意：light_map_ 只在“有光”的光通道里创建；空 commit 不会建它。
    if (light_map_.fbo == 0 || light_map_.w <= 0 || light_map_.h <= 0) {
        return;
    }
    // 【越界】世界点在 light_space_ 之外 ⇒ 返回 0。
    //   light_space_ 的四个字段是“左下角 + 尺寸”；这里与光图/light.vs
    //   使用同一套世界→UV 变换，不另设口径。
    if (!light_space_.is_valid() || light_space_.w <= 0.0 ||
        light_space_.h <= 0.0) {
        return;
    }
    const double u = (static_cast<double>(x) - light_space_.l) /
                     light_space_.w;
    const double v = (static_cast<double>(y) - light_space_.b) /
                     light_space_.h;
    // 【边界口径】“之外”才返回 0；恰好落在矩形边上仍算在图内。
    //   UV 之后会夹到纹素下标，不会越界读取。
    if (u < 0.0 || u > 1.0 || v < 0.0 || v > 1.0) {
        return;
    }

    // 【半分辨率双线性】把 UV 换到纹素坐标：纹素 i 的中心在 (i+0.5)。
    //   px = u * W - 0.5，floor 得到左/下纹素，frac 得到混合权重。
    //   这样采样结果与 GL_LINEAR 在同样 UV 下的值一致（边缘由下标夹取）。
    const double fx = u * static_cast<double>(light_map_.w) - 0.5;
    const double fy = v * static_cast<double>(light_map_.h) - 0.5;
    const int x0 = static_cast<int>(std::floor(fx));
    const int y0 = static_cast<int>(std::floor(fy));
    const float tx = static_cast<float>(fx - static_cast<double>(x0));
    const float ty = static_cast<float>(fy - static_cast<double>(y0));
    const int x1 = clamp_index(x0 + 1, light_map_.w);
    const int y1 = clamp_index(y0 + 1, light_map_.h);
    const int cx0 = clamp_index(x0, light_map_.w);
    const int cy0 = clamp_index(y0, light_map_.h);

    // 【读 4 个角】只换读 FBO，读完立即恢复；draw FBO 完全不碰。
    //   4 次 1×1 读取比一次 2×2 更直观：每个角的值单独可见，权重直接对得上。
    const read_guard g = begin_read(light_map_.fbo);
    const texel p00 = read_texel(cx0, cy0);
    const texel p10 = read_texel(x1, cy0);
    const texel p01 = read_texel(cx0, y1);
    const texel p11 = read_texel(x1, y1);
    end_read(g);

    // 【双线性混合】x 方向按 tx、y 方向按 ty；只输出 RGB。
    //   光图是 pre-exposure 的累加辐照度，可能是负值（黑光），
    //   这里不做 clamp —— 读回值应与光图一致。
    const float w00 = (1.0f - tx) * (1.0f - ty);
    const float w10 = tx * (1.0f - ty);
    const float w01 = (1.0f - tx) * ty;
    const float w11 = tx * ty;
    for (int c = 0; c < 3; ++c) {
        out_rgb[c] = p00.c[c] * w00 + p10.c[c] * w10 +
                     p01.c[c] * w01 + p11.c[c] * w11;
    }
#else
    // 没有 SDL3 / GL 时没有光图可读：返回 0，不报错（与“从未 commit”一致）。
    (void)x;
    (void)y;
#endif
}

} // namespace wag::draw
