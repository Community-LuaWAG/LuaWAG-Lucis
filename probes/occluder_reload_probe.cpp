// =============================================================================
//  probes/occluder_reload_probe.cpp —— 遮挡者池热重载（C-029）的独立探针
//
//  【它验证什么】
//    · 重载边界上 `renderer::reset_for_reload()` 会销毁全部遮挡者池；
//    · 旧句柄在重载后立刻失效（alive / write / kill 全部按失效处理）；
//    · 重载后同名池可以重新 `new`，不会被“池已存在”挡住；
//    · 重载后新池的池 id 按 R21.4 重置（从 1 重新开始）。
//
//  【它不验证什么】
//    · 不验证遮蔽图画面（那需要 GL 上下文；由 `WAG_MASK_SELFTEST` 与
//      Project 实机测试覆盖）。
//    · 不验证 Lua 绑定（那在 Project 实机测试里验证）。
//
//  【为什么探针可以直接构造 renderer】
//    `reset_for_reload()` 与遮挡者池的增删改查都不碰 GL：
//      · reset_for_reload 明确“不做 GPU 操作”（见它的实现注释）；
//      · light_occluders_* 只操作 map 与纯数据池。
//    ⇒ 探针不需要窗口、不需要 GL 上下文，毫秒级可跑。
//
//  【为什么不做“旧句柄在新 spawn 之后仍失效”的断言】
//    按 R21.4，热重载是代际例外：池 id 重置后，新池的第一个句柄在数值上
//    可能与旧句柄相同（同 pool id / 同 index / 同 gen）。契约允许这一点，
//    因为旧 Lua 状态已关闭、旧句柄不可能再被引用。探针只断言“重载后、
//    重新 spawn 之前”旧句柄失效。
//
//  【怎么编译】（在仓库根目录；PATH 里要有 g++）
//    g++ -std=c++20 -DWAG_HAVE_SDL3=1 -DWAG_ENGINE_VERSION=\"0.3.0\" \
//        -I src probes/occluder_reload_probe.cpp \
//        -Wl,--start-group build/debug-with-deps/lib/libwag_draw.a \
//          build/debug-with-deps/lib/libwag_light.a \
//          build/debug-with-deps/lib/libwag_space.a \
//          build/debug-with-deps/lib/libwag_platform.a \
//          build/debug-with-deps/lib/libwag_error.a \
//          build/debug-with-deps/lib/libwag_log.a \
//          build/debug-with-deps/lib/libwag_diagnostics.a \
//          -Wl,--end-group \
//        -LC:/msys64/ucrt64/lib -lSDL3 -lopengl32 \
//        -o build/probes/occluder_reload_probe.exe
//
//  【怎么运行】
//    build/probes/occluder_reload_probe.exe
//    运行时 PATH 里要有框架目录（SDL3.dll 所在）：
//      build/debug-with-deps/bin/LuaWAG-Luminosa-ver0.3.0
//    退出码 0 = 全部通过；非 0 = 有失败项。
//
//  【注释量说明】
//    本文件按项目约定保持高注释量：每个断言都说明它对应 C-029 的哪一条。
// =============================================================================

#include "draw/renderer.hpp"

#include <cstdio>
#include <cstdint>

// 【断言与 C-029 的对应表】
//   “重载前：建池成功 / 重名被拒绝”        → 前置条件（证明重名原本会被拒）
//   “重载后：全部遮挡者池被销毁”            → C-029「重载清池」
//   “重载后：旧句柄 alive/write/kill 失败”  → C-029「旧句柄失效」
//   “重载后：同名池可以重新建池”            → C-029「重载后同名 new 不报池已存在」
//   “重载后：池 id 重置为 1”                → C-029「池 id 按 R21.4 重置」
//   其余断言是这些条目的前提或推论（见各断言上方的注释）。
namespace {

int g_checks = 0;
int g_failures = 0;

/// 记录一条断言；失败时把断言文字与行号一起打出来。
void check(bool ok, const char* what, int line) {
    ++g_checks;
    if (ok) {
        std::printf("PASS %s\n", what);
    } else {
        ++g_failures;
        std::printf("FAIL %s（第 %d 行）\n", what, line);
    }
}

/// 断言宏：把行号一起带进去，失败时能直接定位。
#define CHECK(cond, what) check((cond), (what), __LINE__)

/// 从 53 位句柄里取池 id（bit 15..26）。
///
/// 【为什么要解码】R21.4 的“池 id 重置”只能从句柄的数值上看出来；
/// 探针不新增任何查询接口，直接按契约的位布局取。
std::uint64_t handle_pool(std::uint64_t h) {
    return (h >> 15) & 0xFFFu;
}

/// 从 53 位句柄里取槽下标（bit 0..14）。
std::uint64_t handle_index(std::uint64_t h) {
    return h & 0x7FFFu;
}

} // namespace

int main() {
    // 【为什么可以默认构造 renderer】
    //   renderer 的构造函数是 default；上下文由 adopt_context 在窗口就绪后
    //   才接收。这里的全部操作（遮挡者池 + reset_for_reload）都不读 GL 入口表，
    //   所以没有上下文也能跑 —— 这正是这个探针不需要窗口的原因。
    wag::draw::renderer r;

    // ---- 1. 重载前：建池、spawn、write、alive ----
    // C-029 的“重载清池”要先有一个池可清，所以先建一个。
    // 【为什么先验证“重名建池被拒绝”】如果重名建池本来就不拒绝，后面的
    //   “重载后同名可以重建”就没有信息量（它本来就会成功）。
    //   ⇒ 先钉住重载前的行为，才能让重载后的断言有意义。
    CHECK(r.light_occluders_new("walls") == true, "重载前：建池成功");
    CHECK(r.light_occluders_new("walls") == false,
          "重载前：同名池重复建池被拒绝");

    // 【为什么这些字段全填】occluder 的字段在 spawn 时原样进池；这里填
    //   一组非零值，方便从“重载后还能 spawn”反推“池确实是新建的”。
    //   全零也可以，但非零值更像一个真实遮挡者。
    wag::light::occluder o;
    o.x = 10.0f;
    o.y = 20.0f;
    o.w = 100.0f;
    o.h = 50.0f;
    o.depth = 10;
    o.transmission = 0;
    const std::uint64_t old_h = r.light_occluders_spawn("walls", o);
    CHECK(old_h != 0, "重载前：spawn 返回有效句柄");
    CHECK(r.light_occluders_alive(old_h) == true, "重载前：新句柄 alive");
    CHECK(r.occluder_count() == 1, "重载前：存活数 = 1");
    // 【为什么断言池 id = 1】重载前 next_occluder_pool_id_ 初值是 1；
    //   如果这里是 0 或别的值，重载后的“重置为 1”断言就失去参照。
    CHECK(handle_pool(old_h) == 1, "重载前：第一个池的池 id = 1");
    // 【为什么断言下标 = 0】遮挡者池按 0 起分配；这条同时说明句柄的
    //   低位确实是 index，而不是别的东西。
    CHECK(handle_index(old_h) == 0, "重载前：第一个遮挡者的下标 = 0");

    // 【为什么 write 放在重载前】write 需要有效句柄；重载后同一句柄必须
    //   失败。两条断言成对，才能区分“write 本身坏了”与“句柄失效了”。
    wag::light::occluder changed = o;
    changed.x = 99.0f;
    CHECK(r.light_occluders_write(old_h, changed) == true,
          "重载前：write 有效句柄成功");

    // ---- 2. 重载边界：池被销毁、旧句柄失效 ----
    // 这一步只调用 reset_for_reload；它不做 GPU 操作，不需要 GL 上下文。
    // 【为什么先查 occluder_count】数量归零是“清池”最直接的结果；
    //   旧句柄失效是它的推论（池没了，句柄自然解析不到）。
    r.reset_for_reload();
    CHECK(r.occluder_count() == 0, "重载后：全部遮挡者池被销毁");
    // 【为什么 alive / write / kill 三条都查】三者走的是不同路径：
    //   alive 是 const 查询（不报错）；write / kill 是命令（应失败）。
    //   如果只查 alive，就可能漏掉“池清了但句柄表还在”的半清状态。
    CHECK(r.light_occluders_alive(old_h) == false, "重载后：旧句柄 alive = false");
    CHECK(r.light_occluders_write(old_h, changed) == false,
          "重载后：旧句柄 write 失败");
    CHECK(r.light_occluders_kill(old_h) == false,
          "重载后：旧句柄 kill 失败");

    // ---- 3. 重载后：同名池可以重建 ----
    // C-029：重载后同名 `occluders.new` 必须能重新建池，不报“池已存在”。
    // 【为什么这条最关键】它是热重载后脚本继续工作的前提：脚本重新执行时
    //   会再写一遍 `occluders.new("walls")`；若池没清，这里就会 L3。
    CHECK(r.light_occluders_new("walls") == true,
          "重载后：同名池可以重新建池");
    // 【为什么用同一个定义表 o】重载后的新池应当能接受同样的数据；
    //   这同时证明 reset 没有破坏遮挡者结构体本身（它是纯数据）。
    const std::uint64_t new_h = r.light_occluders_spawn("walls", o);
    CHECK(new_h != 0, "重载后：新池 spawn 成功");
    CHECK(r.light_occluders_alive(new_h) == true, "重载后：新句柄 alive");
    CHECK(r.occluder_count() == 1, "重载后：存活数 = 1");

    // ---- 4. 池 id 空间按 R21.4 重置 ----
    // 重置后的第一个池 id 仍应是 1（不是 2）。
    // 【为什么只断言第一个池】R21.4 只改“跨代际的池 id 空间”；
    //   它不改同代内的单调递增。若这里建第二个池，它的 id 应是 2。
    CHECK(handle_pool(new_h) == 1, "重载后：池 id 按 R21.4 重置为 1");
    // 【为什么下标也是 0】新池的 free 表重新从 0 起；下标不因代际变化。
    CHECK(handle_index(new_h) == 0, "重载后：第一个遮挡者的下标仍从 0 开始");

    // ---- 5. 重载后再次 reset 也成立（幂等） ----
    // reset_for_reload 必须可重复调用；第二次之后仍然没有池。
    // 【为什么测幂等】连续两次 reload（或第一次 reload 失败后重试）都会
    //   走到这个函数；它不该在第二次时因为空 map 而崩或留下状态。
    r.reset_for_reload();
    CHECK(r.occluder_count() == 0, "第二次重载后：仍然没有遮挡者池");
    CHECK(r.light_occluders_alive(new_h) == false,
          "第二次重载后：上一代句柄 alive = false");
    // 【为什么还要再建一次池】证明 reset 没有把“建池能力”一起清掉；
    //   两次重载之后，同名池仍然能正常建立。
    CHECK(r.light_occluders_new("walls") == true,
          "第二次重载后：同名池仍可重建");

    // 【为什么用退出码而不是解析 stdout】
    //   CI / 脚本只关心“过没过”；退出码是唯一稳定信号。stdout 的逐条
    //   PASS 是给人看的，不参与判定。
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
