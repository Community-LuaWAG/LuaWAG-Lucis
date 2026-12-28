// =============================================================================
//  draw/light/composite.cpp —— 脚本合成 shader（C-015）
//
//  【它负责什么】
//    · 加载 / 替换 / 卸载脚本提供的合成片元 shader；
//    · 每次“有光”的光通道末尾跑一次全屏合成；
//    · 用脚本选择的 8 档混合模式把光图叠回场景；
//    · 曝光只在这里由合成 shader 乘一次。
//
//  【它不负责什么】
//    · 不读场景颜色（V1 走 A，不提供 u_scene）；
//    · 不生成光图、不画光、不算遮挡 —— 那些在 pass.cpp / occluders.cpp；
//    · 不提供硬编码加法兜底：没有合成 shader 而有光 ⇒ L3。
//
//  【为什么单独成文件】（C-027）
//    C-027 的文件规划把 composite.cpp 列在 draw/light/ 下。合成是“光图 →
//    场景”的最后一步，与光通道（pass.cpp）分开后，硬编码合成被彻底移除，
//    只剩“脚本 shader + 脚本选档”一条路。
// =============================================================================
//
//  【C-015 逐条对应】改代码前先看这一节。
//
//  1. V1 走 A：不读场景颜色。
//     → 本文件不采样 scene_target_；uniform 清单里没有 u_scene；合成 shader
//       只能拿到光图、曝光、分辨率、u_light_uv、u_box 与 v_uv。
//  2. API 用表：wag.light.load_composite { path, blend } / unload_composite()。
//     → Lua 层在 script/primitives.cpp 的 l_light_load_composite /
//       l_light_unload_composite；本文件只接收已解析的 path 与 blend_state。
//  3. blend 必填，8 档之一，不设默认。
//     → Lua 层对缺 blend / 不认识的 blend 报 L3；本文件不做默认回退。
//     → 8 档来自 renderer.hpp 的 blend_state（Normal / Add / AddNoAlpha /
//       Sub / SubNoAlpha / RevSub / MulAlpha / MulColor）。
//  4. uniform：u_light（unit 0）、u_light_size、u_light_uv、u_exposure、
//     u_resolution、u_box；v_uv 覆盖渲染盒；不提供 u_scene。
//     → 内嵌顶点 shader 用 u_box / u_resolution 把 quad 铺在渲染盒上，并输出
//       v_uv = a_corner（0 在底、1 在顶）。片元 shader 可直接用 v_uv 乘
//       u_light_uv 得到光图 UV。
//  5. 执行时机：每次有光 commit 的光通道末尾跑一次全屏合成。
//     → render_light_pass_() 画完光图后调用 render_light_composite_()；
//       空 commit 不调用光通道，也就不会合成。
//  6. 曝光只乘一次：由合成 shader 乘；引擎不再乘，光 shader 也不乘。
//     → 本文件只把 exposure_ 作为 u_exposure 传给 shader，不在 CPU 侧乘。
//     → 示例 shader 都写 `light * u_exposure`；引擎不重复乘。
//  7. 没有合成 shader 而有光 ⇒ L3；不保留硬编码加法兜底。
//     → render_light_composite_ 第一件事就是检查 loaded / prog，缺失时
//       fail_boundary（L3，可被 pcall 捕获），不画任何东西。
//  8. 示例：恒等 / 软膝 / Reinhard 随引擎发布，是示例不是默认值。
//     → runtime/Luminosa/Project/shaders/composite_identity.glsl、
//       composite_soft_knee.glsl、composite_reinhard.glsl。
//     → 引擎不在 init 时自动加载它们；脚本必须显式 load_composite。
//  9. 替换与卸载：再次 load_composite 替换当前；卸载后下一次有光 ⇒ L3。
//     → 先编译新程序、成功后才删旧程序；失败保留旧程序。
//     → unload_composite 立即删程序/VAO/VBO 并清 loaded。
//  10. 热重载：脚本热重载清掉合成 shader；重载后需重新载入。
//     → renderer::reset_for_reload() 调 light_destroy_composite_gl_()。
//  11. 验收：软膝、MulAlpha、RevSub 可用；曝光只作用一次；自定义 light
//      space 不偏；缺 shader 是 L3。
//     → 软膝/Reinhard/恒等示例与 MulAlpha/RevSub 档在 Project 实机测试中
//       加载验证；缺 shader 的 commit L3 也在 Project 中验证。
//     → u_light_uv 与场景 shader 共用同一公式，自定义 light space 不偏。
//
//  【为什么顶点 shader 由引擎提供】
//    C-015 说“v_uv 覆盖渲染盒”，但没有要求作者写顶点 shader。引擎提供
//    内嵌 VS：输入 a_corner（0..1 的 quad 角），用 u_box/u_resolution 把
//    quad 放到渲染盒，输出 v_uv = a_corner。作者只写片元，和场景自定义
//    shader 的“只写片元”纪律一致。
//
//  【为什么 v_uv 的 y 是 0 在底、1 在顶】
//    场景侧 render_uv = (gl_FragCoord.xy - u_box.xy) / u_box.zw：gl_FragCoord
//    原点在左下 ⇒ render_uv.y=0 在底。光图 v=0 也在世界底部。合成用同一
//    套 u_light_uv，所以 v_uv 必须同向，否则画面上下翻转。
//
//  【为什么用 u_box/u_resolution 而不是固定 -1..1】
//    渲染盒可能因 letterbox 小于整帧；若合成 quad 固定铺满整帧，会把光画到
//    信箱黑边上。用 u_box/u_resolution 后，quad 只覆盖渲染盒，和场景可见
//    区域一致。
//
//  【为什么不在 CPU 侧乘曝光】
//    曝光只乘一次是 C-015 的硬要求。若 CPU 先乘、shader 再乘，就会平方；
//    若 shader 不乘、CPU 乘，又会让脚本无法自定义色调映射。所以只把
//    exposure_ 当 uniform 交给 shader，由脚本决定怎么用。
//
//  【为什么删旧程序前先编译新程序】
//    load_composite 是“替换”语义。若新 shader 读不到/编译失败，旧 shader
//    应当继续可用；先编译成功再删除旧程序，避免“替换失败反而把旧的弄没”。
//    （编译失败本身走 shader_util 的 fail_internal；读不到文件返回 false，
//     Lua 层报 L3。）
//
//  【为什么 VAO/VBO 只建一次】
//    合成永远是一个 4 顶点 triangle strip；几何不变，只有程序/uniform 变。
//    所以 VAO/VBO 在首次 load 时创建、之后复用；卸载时一起删。
//
//  【GL 状态清单】本文件碰哪些状态：
//    · 写：viewport（临时整帧，结束恢复渲染盒）、scissor（临时关，结束开）、
//      GL_BLEND（开 + 脚本选的档，结束恢复 Normal 且保持开）、program、
//      VAO、活动纹理单元 0、纹理单元 0 的绑定；
//    · 不碰：draw/read framebuffer（调用方保证当前是场景目标）、
//      depth test、color mask、纹理参数、别的纹理单元。
//    · 结束时恢复批路径预期的“GL_BLEND 开 + Normal”，因为后续带可能
//      继续画场景；旧硬编码合成也是保持 blend 开的。
//
//  【为什么没有 u_time / u_params】
//    C-015 的 uniform 清单只有六个（u_light / u_light_size / u_light_uv /
//    u_exposure / u_resolution / u_box）。多给会让“合成 shader 能拿到什么”
//    变成另一套契约；需要时间变化时由脚本自己在加载/绘制时决定，V1 不加。
//
//  【为什么没有 u_scene】
//    V1 走 A：合成 shader 不读场景颜色。需要 scene*light、局部调色、bloom、
//    折射的公式留 V2；现在给了 u_scene 会让“V1 只走 A”出现第二条路。
//
//  【为什么混合档由 load_composite 选，而不是每帧传】
//    合成 shader 与混合档是一组“合成策略”：脚本在加载时选定，之后每次
//    有光 commit 都用同一档。要换策略就再次 load_composite（替换）。
//    这样合成 pass 没有额外的每帧参数解析，也没有“半途换档”的中间态。
//
//  【为什么缺失 shader 是 L3 而不是 L4】
//    契约明确“没有合成 shader 而有光 ⇒ L3”。L3 是边界错误、可被 pcall
//    捕获：脚本可以在缺 shader 时降级/提示，而不是整个进程被终止。
//    注意：本文件不捕获 fail_boundary；有 Lua 落点时它 longjmp 回脚本。
//
//  【为什么编译失败走 shader_util（L4）】
//    现有光 shader 的编译/链接失败也走 shader_util 的 fail_internal；
//    这是引擎既有纪律（资源不可用 ⇒ 内部终止）。C-015 只规定“缺 shader
//    而有光 ⇒ L3”，没有另立编译失败的级别；保持与光 shader 同一条路。
//
//  【与 C-014 的关系】
//    C-014 是“场景 shader 采样 u_light”，C-015 是“合成 shader 把光图叠回
//    场景”。两者共用同一张 light_map_ 与同一个 u_light_uv 公式，但绑定
//    单元不同：场景 shader 用 unit 2（renderer.cpp 的自定义 shader flush），
//    合成 shader 用 unit 0（本文件）。互不覆盖。
//
//  【与 C-019 light shader v2 的关系】
//    本文件不读 light shader 的实例属性，也不改光通道。C-019 落地后，
//    光图内容仍是 RGBA16F；合成接口不变。
//
//  【为什么示例放在 Project/shaders】
//    引擎运行时把 runtime/Luminosa 整体复制到安装根；Project/shaders 是
//    现有 light.vs/light.fs 与 bg.glsl 的发布位置。把三个示例放这里，
//    脚本可以直接用 `Luminosa/Project/shaders/composite_*.glsl` 加载，
//    不需要额外安装步骤。示例不是默认值：不调 load_composite 就不会用。
//
//  【验收场景与本文件的对应】
//    · 软膝：composite_soft_knee.glsl + blend=AddNoAlpha；1-exp(-|x|)
//      压缩高光，负值保持（黑光）。
//    · MulAlpha：任意合成 shader + blend=MulAlpha；GL 因子 ZERO/SRC_COLOR，
//      输出乘以目标颜色（变暗/染色）。
//    · RevSub：任意合成 shader + blend=RevSub；GL 方程 SUBTRACT（src-dst）。
//    · 曝光只作用一次：示例只乘一次 u_exposure；引擎 CPU 不再乘。
//    · 自定义 light space：u_light_uv 按 render_space_/light_space_ 计算；
//      v_uv 覆盖渲染盒；采样不偏。
//    · 缺 shader：render_light_composite_ 第一行 fail_boundary(L3)。
//
//  【测试提示】
//    Project/main.lua 的 GameInit 会验证：缺 blend/未知 blend/读不到文件
//    ⇒ L3；软膝/Reinhard/恒等示例可加载；MulAlpha/RevSub 档可加载；
//    以及“有光但卸载合成 shader ⇒ commit L3”。
//    实机日志里还能看到 `合成 shader 已加载（path（blend=...））`。
//
//  【维护提示】
//    若以后要加合成 shader 的 uniform，先改 C-015 契约，再同时改：
//    renderer.hpp 的成员、本文件的查询/设置、示例 shader、doc 页面。
//    若以后要把合成改成“每帧传 blend”，同样先改契约；不要在脚本里
//    偷偷传一个未声明的字段。
//
//  【数据流与时序】
//
//    MainRenderFunc（或任意渲染钩子）
//      ├─ 画场景（自定义 shader 可采样 u_light ← C-014）
//      ├─ wag.light.band{id, from, to}
//      ├─ wag.light.submit{handles}
//      └─ wag.light.commit(id)
//            ├─ 选本带光
//            ├─ sort_and_emit_draws_()  ← 场景几何发射
//            ├─ render_light_pass_()
//            │    ├─ render_occluder_mask_()
//            │    ├─ 清空并绘制 light_map_（RGBA16F）
//            │    └─ render_light_composite_()  ← 本文件
//            │         ├─ 检查 loaded/prog（缺 ⇒ L3）
//            │         ├─ apply_blend_state(脚本选的档)
//            │         ├─ 设 u_light / u_light_size / u_light_uv /
//            │         │   u_exposure / u_resolution / u_box
//            │         └─ draw_arrays(TRIANGLE_STRIP, 0, 4)
//            └─ 后续带继续画场景（光图保留到下一次有光 commit）
//
//  无显式 band 时，光通道在 end_frame() 里跑；合成也在那里跑。场景绘制
//  发生在此之前，所以场景 shader 的 u_light 读到的是上一帧的光图。
//
//  【uniform 表】
//
//    名字           类型       来源                     说明
//    u_light        sampler2D  light_map_.tex（unit 0） 合成 pass 唯一输入纹理
//    u_light_size   vec2       light_map_.w/h           光图像素尺寸（960×540）
//    u_light_uv     vec4       render/light space 推导  render_uv → light_uv
//    u_exposure     float      exposure_                曝光（只在这里乘一次）
//    u_resolution   vec2       frame_pixel_             整帧像素尺寸
//    u_box          vec4       frame_box_               渲染盒像素矩形
//    v_uv（in）     vec2       内嵌 VS 输出             覆盖渲染盒，0 底 1 顶
//
//  u_light_size / u_light_uv / u_box / u_resolution 在作者 shader 里可以
//  不声明；位置为 -1 时跳过设置。u_light 是最常用的，但也不是强制。
//
//  【8 档混合模式（脚本在 load_composite 的 blend 字段选择）】
//
//    名字           RGB src/dst 因子              方程        典型用途
//    Normal         SRC_ALPHA / ONE_MINUS_SRC_ALPHA ADD       半透明叠加
//    Add            SRC_ALPHA / ONE                 ADD       按 alpha 加光
//    AddNoAlpha     ONE / ONE                       ADD       纯加光（最常用）
//    Sub            SRC_ALPHA / ONE_MINUS_SRC_ALPHA REVERSE_SUBTRACT  黑光减光
//    SubNoAlpha     ONE / ONE                       REVERSE_SUBTRACT  纯减光
//    RevSub         SRC_ALPHA / ONE_MINUS_SRC_ALPHA SUBTRACT 反透光
//    MulAlpha       ZERO / SRC_COLOR                ADD       光色乘目标（染色/变暗）
//    MulColor       DST_COLOR / ZERO                ADD       目标乘源色
//
//  这些因子表只在 renderer.cpp 的 kBlendStates 维护一份；本文件通过
//  apply_blend_state 调用，不复制表。
//
//  【GL 状态清单】
//
//    写：
//      · GL_VIEWPORT：临时整帧；结束恢复 frame_box_
//      · GL_SCISSOR_TEST：临时关；结束开
//      · GL_BLEND：开 + 脚本档；结束恢复 Normal 且保持开
//      · GL_CURRENT_PROGRAM：合成 program；结束不恢复（批路径每次 flush 重设）
//      · GL_VERTEX_ARRAY_BINDING：合成 VAO；结束解绑 0
//      · GL_ACTIVE_TEXTURE：0；结束回 0
//      · 纹理单元 0 的 GL_TEXTURE_2D 绑定：light_map_.tex；结束不恢复
//      · 六个 uniform：合成 program 上设置
//    不碰：
//      · draw/read framebuffer（依赖调用方已恢复到 scene_target_）
//      · depth / stencil / cull / color mask / clear color
//      · 纹理单元 1/2/3（场景 u_kathetos / u_light / 光通道用）
//      · 纹理参数（过滤/wrap 在 targets.cpp 设好）
//
//  【生命周期表】
//
//    操作                     结果
//    -----------------------  ----------------------------------------------
//    GameInit 调 load        编译/链接、建 VAO/VBO、loaded=true
//    再次 load               先编译新程序；成功则替换并删旧；失败保留旧
//    unload_composite        删 program/VAO/VBO；loaded=false
//    有光 commit 且 loaded   正常合成
//    有光 commit 且未加载     fail_boundary（L3，可被 pcall 捕获）
//    空 commit（无光）        不进光通道，不合成，不 L3
//    脚本热重载              reset_for_reload 调 light_destroy_composite_gl_
//    重载后首次有光 commit    若未重新 load ⇒ L3
//
//  【代码结构导航】
//
//    kCompositeVertexSource  内嵌全屏顶点 shader（a_corner → u_box，v_uv）
//    read_composite_file     读片元文件（失败返回 false + err）
//    light_load_composite    编译/链接/替换/查询 uniform/建 VAO
//    light_destroy_composite_gl_  删 program/VAO/VBO，清位置与 loaded
//    light_unload_composite  对外卸载入口（幂等）
//    render_light_composite_ 每帧合成 pass（缺 shader L3，设状态，draw）
//
//  【已知边界与未做项】
//
//    · 合成 shader 的编译/链接失败走 shader_util 的 fail_internal（L4）；
//      C-015 只规定“缺 shader 而有光 ⇒ L3”，未另立编译失败级别。
//    · 只支持一个全屏 pass；不做多 pass、多纹理、bloom、折射。
//    · 不提供 u_scene（V1 走 A）；需要场景颜色的公式留 V2。
//    · 不提供 u_time / u_params；合成是加载时选策略 + 每帧光图/曝光。
//    · 合成 shader 没有句柄、没有名字、没有多份切换；全局一份，替换用
//      再次 load_composite。
//    · 多通道（C-023）V1 不做；合成只读单张光图。
//    · 光图尺寸固定 960×540；u_light_size 按实际目标尺寸传，将来可变时
//      自动适配。
//    · 合成只做 CPU 侧提交计时（frame_light_composite_ms_），不测 GPU。
//
//  【验证命令（仓库根目录）】
//
//    构建：cmake --build build\debug-with-deps -j 8
//    部署：cmake --build build\debug-with-deps --target wag_deploy_runtime
//    实机：LuaWAG.exe --diagnostics --non-interactive --no-focus-pause
//    自检：设 WAG_LIGHT_SELFTEST=1 再启动（验证光通道 + 合成 + u_light）
//
//  【注释量说明】
//    本文件按项目约定保持高注释量：上面这些说明是为了让后来者不必靠猜。
// =============================================================================
//
//  【实现细节：加载与替换】
//
//  load_composite 的完整步骤（顺序不能换）：
//    1. 读片元文件；读不到 / 空文件 ⇒ 返回 false + err（Lua 层报 L3）。
//    2. 用 shader_util 编译内嵌顶点 shader 与作者片元 shader。
//       编译/链接失败走 fail_internal（L4），与现有光 shader 同一条路。
//    3. 链接成功后，才删除旧的合成 program。
//       这样“新 shader 编译失败”不会把旧 shader 弄没（虽然当前编译失败
//       会直接终止进程，但保留这条顺序是为了将来改成 L3 时不丢旧状态）。
//    4. 首次加载时创建合成 VAO/VBO（4 顶点 triangle strip）；之后复用。
//    5. 记录新的 program、blend、六个 uniform 位置、loaded=true。
//
//  为什么 uniform 位置允许 -1：
//    作者可以不声明 u_light_size / u_light_uv / u_box / u_resolution；
//    只要他的片元 shader 能编译，缺少的 uniform 位置就是 -1。渲染时对
//    -1 跳过设置，不会产生 GL_INVALID_OPERATION。u_light 是最常用的，
//    但也允许不声明（例如只输出常量的测试 shader）。
//
//  为什么 VAO/VBO 只建一次：
//    合成永远画同一个 4 顶点 quad；变化的是 program、uniform 与混合档。
//    卸载时一起删；再次加载会重建。这样每帧合成没有 buffer 上传开销。
//
//  【实现细节：渲染 pass 的顺序】
//
//  render_light_composite_ 的步骤：
//    1. 检查 loaded / prog；缺失 ⇒ fail_boundary（L3）。
//    2. 保存开始时间（只计 CPU 侧毫秒，不伪造 GPU 时间）。
//    3. viewport 临时设为整帧（frame_pixel_），关 scissor。
//       为什么用整帧 viewport：内嵌 VS 已经把 quad 映射到渲染盒
//       （u_box/u_resolution），viewport 只需覆盖整帧，避免把盒内坐标
//       再缩一次。
//    4. 开混合，应用脚本选的 8 档之一。

//  =============================================================================
//  （以上为 C-015 实现说明；以下是代码。修改前请先读上面的契约对应与边界。）
//  =============================================================================

#include "draw/renderer.hpp"

#include "draw/gl_api.hpp"
#include "draw/light/shader_util.hpp"
#include "error/error.hpp"
#include "log/log.hpp"

#if defined(WAG_HAVE_SDL3)
#include <SDL3/SDL_opengl.h>
#endif

#include <chrono>
#include <fstream>
#include <sstream>
#include <string>

namespace wag::draw {

#if defined(WAG_HAVE_SDL3)
namespace {
// 合成 pass 的内嵌顶点 shader：把 quad 铺在渲染盒（u_box）上，v_uv 0..1
// 覆盖渲染盒。v_uv 的 y 与 render_uv 同向（0 在底、1 在顶），这样
// `v_uv * u_light_uv.xy + u_light_uv.zw` 直接得到光图 UV。
constexpr char kCompositeVertexSource[] = R"GLSL(#version 330 core
layout(location = 0) in vec2 a_corner;
uniform vec4 u_box;
uniform vec2 u_resolution;
out vec2 v_uv;
void main() {
    v_uv = a_corner;
    vec2 px = u_box.xy + a_corner * u_box.zw;
    vec2 ndc = (px / max(u_resolution, vec2(1.0))) * 2.0 - 1.0;
    gl_Position = vec4(ndc, 0.0, 1.0);
}
)GLSL";

// 读片元文件；失败把原因写进 err，由 Lua 层翻成 L3。
bool read_composite_file(const std::string& path, std::string& out,
                         std::string& err) {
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

// 合成 shader 的编译/链接失败目前与光 shader 一样走 shader_util 的
// fail_internal（L4）；“没有合成 shader 而有光”才走 L3（见 render_light_composite_）。
} // namespace
#endif // WAG_HAVE_SDL3

bool renderer::light_load_composite(const std::string& path, blend_state blend,
                                    std::string& err) {
#if defined(WAG_HAVE_SDL3)
    std::string fs_src;
    if (!read_composite_file(path, fs_src, err)) {
        return false;
    }
    // 先编译新 shader；失败不破坏当前已加载的合成 shader。
    const gl_api::uint_t vs = light_compile_stage(
        gl_api::vertex_shader, kCompositeVertexSource, "合成顶点");
    const gl_api::uint_t fs =
        light_compile_stage(gl_api::fragment_shader, fs_src.c_str(), "合成片元");
    const gl_api::uint_t prog = light_link_stage(vs, fs);
    gl_api::delete_shader(vs);
    gl_api::delete_shader(fs);

    // 替换：旧程序此刻删除（合成只在光通道末尾使用，不在批发射中）。
    if (light_composite_prog_ != 0) {
        gl_api::delete_program(light_composite_prog_);
        light_composite_prog_ = 0;
    }
    if (light_composite_vao_ == 0) {
        gl_api::gen_vertex_arrays(1, &light_composite_vao_);
        gl_api::gen_buffers(1, &light_composite_vbo_);
        gl_api::bind_vertex_array(light_composite_vao_);
        gl_api::bind_buffer(gl_api::array_buffer, light_composite_vbo_);
        const float quad[8] = {0.0f, 0.0f, 1.0f, 0.0f,
                               0.0f, 1.0f, 1.0f, 1.0f};
        gl_api::buffer_data(gl_api::array_buffer,
                            static_cast<gl_api::sizeiptr_t>(sizeof(quad)), quad,
                            gl_api::stream_draw);
        gl_api::vertex_attrib_pointer(0, 2, GL_FLOAT, 0, 2 * sizeof(float),
                                      nullptr);
        gl_api::enable_vertex_attrib_array(0);
        gl_api::bind_vertex_array(0);
    }
    light_composite_prog_ = prog;
    light_composite_blend_ = blend;
    light_composite_u_light_ = gl_api::get_uniform_location(prog, "u_light");
    light_composite_u_light_size_ =
        gl_api::get_uniform_location(prog, "u_light_size");
    light_composite_u_light_uv_ =
        gl_api::get_uniform_location(prog, "u_light_uv");
    light_composite_u_exposure_ =
        gl_api::get_uniform_location(prog, "u_exposure");
    light_composite_u_resolution_ =
        gl_api::get_uniform_location(prog, "u_resolution");
    light_composite_u_box_ = gl_api::get_uniform_location(prog, "u_box");
    light_composite_loaded_ = true;
    log::record("light", log::format("合成 shader 已加载",
                                     path + "（blend=" +
                                         blend_state_name(blend) + "）"));
    return true;
#else
    (void)path;
    (void)blend;
    err = "当前构建没有 GL / SDL3";
    return false;
#endif
}

void renderer::light_destroy_composite_gl_() noexcept {
#if defined(WAG_HAVE_SDL3)
    if (light_composite_prog_ != 0) {
        gl_api::delete_program(light_composite_prog_);
        light_composite_prog_ = 0;
    }
    if (light_composite_vbo_ != 0) {
        gl_api::delete_buffers(1, &light_composite_vbo_);
        light_composite_vbo_ = 0;
    }
    if (light_composite_vao_ != 0) {
        gl_api::delete_vertex_arrays(1, &light_composite_vao_);
        light_composite_vao_ = 0;
    }
#endif
    light_composite_u_light_ = -1;
    light_composite_u_light_size_ = -1;
    light_composite_u_light_uv_ = -1;
    light_composite_u_exposure_ = -1;
    light_composite_u_resolution_ = -1;
    light_composite_u_box_ = -1;
    light_composite_loaded_ = false;
}

void renderer::light_unload_composite() noexcept {
    light_destroy_composite_gl_();
}

void renderer::light_fail_missing_composite_() const {
    // 【缺合成 shader 而有光 ⇒ L3】不保留硬编码加法兜底。
    error_value e;
    e.cls = error_class::boundary_validation;
    e.where = "light.commit 的合成 shader";
    e.got = "未加载";
    e.want = "先 wag.light.load_composite { path, blend }";
    e.sentence = "有光但没有合成 shader";
    fail_boundary(e);
}

void renderer::render_light_composite_() {
#if defined(WAG_HAVE_SDL3)
    if (!light_composite_loaded_ || light_composite_prog_ == 0) {
        light_fail_missing_composite_();
    }

    const auto t0 = std::chrono::steady_clock::now();
    glViewport(0, 0, static_cast<int>(frame_pixel_[0]),
               static_cast<int>(frame_pixel_[1]));
    glDisable(GL_SCISSOR_TEST);
    glEnable(GL_BLEND);
    // 混合档位由脚本在 load_composite 时选择；跑完恢复 Normal（批状态默认）。
    apply_blend_state(light_composite_blend_);

    gl_api::use_program(light_composite_prog_);
    gl_api::bind_vertex_array(light_composite_vao_);
    gl_api::active_texture(0x84C0);
    gl_api::bind_texture(GL_TEXTURE_2D, light_map_.tex);
    if (light_composite_u_light_ >= 0) {
        gl_api::uniform_1i(light_composite_u_light_, 0);
    }
    if (light_composite_u_light_size_ >= 0) {
        gl_api::uniform_2f(
            light_composite_u_light_size_,
            static_cast<float>((light_map_.w > 0) ? light_map_.w
                                                  : light::map_width),
            static_cast<float>((light_map_.h > 0) ? light_map_.h
                                                  : light::map_height));
    }
    if (light_composite_u_light_uv_ >= 0) {
        float uv[4] = {1.0f, 1.0f, 0.0f, 0.0f};
        if (light_space_.is_valid() && light_space_.w > 0.0 &&
            light_space_.h > 0.0 && render_space_.is_valid()) {
            uv[0] = static_cast<float>(render_space_.w / light_space_.w);
            uv[1] = static_cast<float>(render_space_.h / light_space_.h);
            uv[2] = static_cast<float>(
                (render_space_.l - light_space_.l) / light_space_.w);
            uv[3] = static_cast<float>(
                (render_space_.b - light_space_.b) / light_space_.h);
        }
        gl_api::uniform_4f(light_composite_u_light_uv_, uv[0], uv[1], uv[2],
                           uv[3]);
    }
    if (light_composite_u_exposure_ >= 0) {
        gl_api::uniform_1f(light_composite_u_exposure_, exposure_);
    }
    if (light_composite_u_resolution_ >= 0) {
        gl_api::uniform_2f(light_composite_u_resolution_, frame_pixel_[0],
                           frame_pixel_[1]);
    }
    if (light_composite_u_box_ >= 0) {
        gl_api::uniform_4f(light_composite_u_box_, frame_box_[0],
                           frame_box_[1], frame_box_[2], frame_box_[3]);
    }
    gl_api::draw_arrays(GL_TRIANGLE_STRIP, 0, 4);
    gl_api::bind_vertex_array(0);
    gl_api::active_texture(0x84C0);
    // 光通道之前关过混合；合成结束后必须恢复到批路径预期的“开 + Normal”。
    apply_blend_state(blend_state::normal);
    glEnable(GL_BLEND);
    glViewport(static_cast<int>(frame_box_[0]), static_cast<int>(frame_box_[1]),
               static_cast<int>(frame_box_[2]), static_cast<int>(frame_box_[3]));
    glEnable(GL_SCISSOR_TEST);
    frame_light_composite_ms_ += std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();
#endif
}

} // namespace wag::draw
