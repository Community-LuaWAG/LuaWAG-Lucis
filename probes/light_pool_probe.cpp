// =============================================================================
//  probes/light_pool_probe.cpp —— 光池 / 提交集合的独立探针
//
//  【它验证什么】
//    · 光池：spawn / write / kill / alive、稳定下标、gen 递增、
//      池满返回 0、clear 后旧句柄失效。
//    · 提交集合：begin_frame 清零、4096 额度累计、整批原子拒绝、
//      重复（批内 / 跨批）、kill 后额度不退。
//    · 两个上限独立：池容量 32767 与每帧 4096 不互相替代。
//
//  【它不验证什么】
//    · 不验证 GL / 渲染 / band / commit —— 那些在引擎内测试。
//    · 不验证 Lua 绑定 —— 那在 Project 实机测试里验证。
//
//  【为什么探针只依赖 wag_light】
//    wag_light 是纯数据模块：没有 GL、没有 Lua、没有日志、没有引擎。
//    因此探针可以在任何有 g++ 的环境里编译、运行，不需要窗口、
//    不需要 SDL3、不需要 LuaJIT。这让“池语义”能在最早的阶段被验证，
//    而不是等整个引擎编好之后才发现句柄语义有错。
//
//  【探针与 Project 实机测试的分工】
//    · 探针：纯数据语义（池 / 提交集合）—— 毫秒级、无窗口、可反复跑。
//    · Project 实机测试：Lua 绑定 / band / commit / stats / 画面 ——
//      需要真实引擎与 GL 上下文。
//    两层各自覆盖自己擅长的部分；探针通过不代表实机通过（绑定可能
//    写错），实机通过也不代表边界全对（Lua 层很难构造 32767 满池）。
//
//  【为什么每个断言都写“它对应哪条契约”】
//    探针的读者是引擎作者。断言失败时，最想知道的是“哪条契约被破坏”，
//    而不是“第几个 CHECK 失败”。把契约编号写在断言旁边，失败输出
//    就能直接指向契约条目。
//
//  【怎么编译】
//    本探针只依赖 wag_light 模块（纯数据，无 GL / Lua / 日志）。
//    命令（在仓库根目录，PATH 里要有 g++）：
//
//      g++ -std=c++20 -I src probes/light_pool_probe.cpp \
//          src/light/light_pool.cpp src/light/light_frame.cpp \
//          -o build/light_pool_probe.exe
//
//    （Windows 下用 C:/msys64/ucrt64/bin/g++.exe，命令写成一行。）
//
//  【怎么运行】
//      build/light_pool_probe.exe
//    退出码 0 = 全部通过；非 0 = 有失败项。
//
//  【为什么退出码而不是解析 stdout】
//    CI / 脚本只关心“过没过”；退出码是唯一的稳定信号。stdout 里的
//    逐条 PASS 是给人看的，不是给机器解析的。失败时同时打印文件行号，
//    方便直接定位。
//
//  【为什么测试用固定数字（32767 / 4096 / 5000）】
//    这些数字是契约里的硬上限，不是实现细节。探针用它们验证“正好
//    等于上限可以、超过就拒绝”；若将来契约改了数字，探针也要改 ——
//    这是有意的：上限变化应当是一次显式的、被测试覆盖的改动。
//
//  【注释量说明】
//    本文件按项目约定保持高注释量：每个断言都说明它对应哪条契约。
//    读者不需要去翻契约正文也能知道“为什么这条必须成立”。
// =============================================================================

#include "light/light_frame.hpp"
#include "light/light_pool.hpp"

#include <cstdio>
#include <cstdint>
#include <vector>

// =============================================================================
//  探针的公共结构
// =============================================================================
//
//  【失败计数与检查计数】
//    g_failures 统计失败；g_checks 统计总检查数。全部跑完后打印一行
//    “N checks, M failures”。只打印失败会让“0 failures”与“一个检查
//    都没跑”在输出上无法区分；两个计数一起打印，读者一眼能看出
//    探针确实跑过。
//
//  【为什么不用异常】
//    CHECK 宏只记录失败、继续跑。探针要一次看到所有失败，而不是第一条
//    失败就停 —— 那会让“修一条、再跑、再修一条”变成循环。用计数
//    继续跑，一次跑完所有断言。
//
//  【为什么断言宏带 __FILE__ / __LINE__】
//    失败输出里的文件行号能直接定位到断言；没有它，读者要在几百行里
//    找“哪个 CHECK 失败了”。探针的读者是引擎作者，不是 CI 平台，
//    定位速度比输出格式重要。
//
//  【为什么每个断言都写“它对应哪条契约”】
//    断言失败时，最想知道的是“哪条契约被破坏”，而不是“第几个 CHECK
//    失败”。把契约编号写在断言旁边，失败输出就能直接指向契约条目。
//
//  【为什么探针不依赖 gtest / catch2】
//    wag_light 是纯数据模块，探针也应当零依赖。一个 printf + 计数已经
//    足够；引入测试框架会让探针的编译命令变复杂，而收益只是更好看的
//    输出。探针的读者是引擎作者，不是 CI 平台。
//
//  【为什么测试函数分八组】
//    每组对应一类语义：基本池、满池、clear、基本提交、重复、失效、
//    4096 额度、两个上限独立。分组让失败输出能直接指向“哪类语义
//    出问题”；也便于将来单独跑某一组（把 main 里的调用注释掉即可）。
//
//  【为什么测试用固定数字（32767 / 4096 / 5000）】
//    这些数字是契约里的硬上限，不是实现细节。探针用它们验证“正好
//    等于上限可以、超过就拒绝”；若将来契约改了数字，探针也要改 ——
//    这是有意的：上限变化应当是一次显式的、被测试覆盖的改动。
//
//  【为什么“满池”测试要 spawn 32767 次】
//    池满的语义是“第 32768 次 spawn 返回 0，且不破坏已有条目”。
//    要验证它，必须真的把池填满；跳过或 mock 都会让“满池边界”
//    变成未测试的假设。32767 次 spawn 在毫秒级，可以接受。
//
//  【为什么“4096 额度”测试要 spawn 4096 个】
//    同理：4096 是每帧提交上限，必须验证“正好 4096 可以、4097 拒绝”。
//    只测小数量无法发现“额度检查差一”这类错误。
//
//  【为什么“两个上限独立”测试用 5000】
//    5000 > 4096 且 < 32767，正好验证“池里可以有超过每帧上限的光”。
//    这个数字不需要是边界值；它只需要明确大于 4096。
//
//  【为什么 clear 测试检查 gen 递增而不是 gen 重置为 1】
//    这是探针发现的真实缺陷：若 clear 把 gen 重置为 1，而某个槽位在
//    clear 前恰好也是 gen=1，旧句柄会与新句柄在数值上完全相同 ——
//    旧句柄“复活”。探针断言“新句柄 ≠ 旧句柄”，就是钉住这条语义。
//
//  【为什么探针不测 Lua 绑定】
//    Lua 绑定需要 LuaJIT 与引擎实例；探针保持纯数据、零依赖。
//    Lua 层的行为在 Project 实机测试里验证（runtime/Luminosa/Project）。
//
//  【为什么探针不测 band / commit / 渲染】
//    那些需要 GL 上下文与 renderer；探针不链接 wag_draw。它们的验证
//    在 Project 实机测试与引擎自检里。
//
//  【为什么探针文件放在 probes/ 而不是 tests/】
//    本仓库没有 tests/ 目录；主仓库的 probes/ 放的是独立可执行探针
//    （loop_logic_probe / ttf_probe 等）。把光池探针放这里，与主仓库
//    的组织方式一致；构建上它不属于 CMake 目标（只手动编译），
//    与主仓库的探针习惯一致。
//
//  【已知非目标】
//    · 不做性能基准（池的复杂度是 O(1) spawn / O(1) 查询，不需要基准）。
//    · 不做模糊测试（句柄是数值，没有解析器；边界由固定测试覆盖）。
//    · 不做多线程测试（引擎单线程）。
//
// =============================================================================

namespace {

int g_failures = 0;
int g_checks = 0;

// -----------------------------------------------------------------------------
//  断言宏
// -----------------------------------------------------------------------------
//
// 【为什么自己写而不引 gtest】
//   wag_light 是纯数据模块，探针也应当零依赖。一个 printf + 计数已经
//   足够：探针的读者是引擎作者，不是 CI 平台。失败时打印文件行号，
//   方便直接定位。
//
// 【宏的展开形态】
//   ++g_checks; 无论成败都计数；
//   失败时 ++g_failures 并打印 what + 文件 + 行号。
//   不 break、不 return：探针要一次跑完所有断言。
#define CHECK(cond, what)                                                      \
    do {                                                                       \
        ++g_checks;                                                            \
        if (!(cond)) {                                                         \
            ++g_failures;                                                      \
            std::printf("FAIL  %s  (%s:%d)\n", (what), __FILE__, __LINE__);    \
        }                                                                      \
    } while (0)

/// 造一盏可辨认的点光。
///
/// 【为什么每次用不同 x】
///   如果断言把两盏光搞混，位置是最容易看出来的字段。x 不同，探针
///   输出能直接告诉读者“读到的是哪一盏”。
///
/// 【为什么给全字段】
///   light 的字段都有默认值；这里显式给全，是为了让探针的意图清楚：
///   它不依赖任何默认值。若将来默认值改了，探针仍然描述的是“一盏
///   明确给定的点光”。
///
/// 【为什么返回 by value】
///   light 是纯数据聚合（约 64 B），返回 by value 没有堆分配；
///   调用点可以直接 pool.spawn(make_light(1.0f))。
wag::light::light make_light(float x) {
    wag::light::light l;
    l.k = wag::light::kind::point;
    l.x = x;
    l.y = 0.0f;
    l.radius = 100.0f;
    l.color = 0xFFFFFFFFu;
    l.intensity = 1.0f;
    l.layer = 0;
    l.r = wag::light::reach::below;
    l.depth = 0;
    return l;
}

// -----------------------------------------------------------------------------
//  1. 光池：spawn / alive / write / kill
// -----------------------------------------------------------------------------
//
// 【对应契约】
//   C-002：spawn / write / kill / alive；稳定下标；kill 递增 gen；
//          失效句柄 ⇒ L3（探针里是 false / 0）。
//   C-001：容量 32767（满池测试单独验证）。
//
// 【这组验证什么】
//   · 新 spawn 的句柄非 0、alive 为 true；
//   · 前两个句柄下标为 0、1（空闲表从 0 开始）；
//   · write 整体替换数据但不改 gen；
//   · kill 后 alive=false、try_get=nullptr，且不影响其它句柄；
//   · 失效句柄再次 kill / write 返回 false；
//   · 槽位复用后 gen 递增，旧句柄仍失效。
//
// 【为什么先测“下标 0、1”】
//   空闲表顺序是调试可读性的一部分；如果分配顺序变成 32766,32765,...，
//   探针输出会很难读。这条断言把“从 0 开始”钉住。
void test_pool_basic() {
    using namespace wag::light;

    light_pool pool;

    // 初始：空池。
    CHECK(pool.alive_count() == 0, "初始 alive_count 应为 0");
    CHECK(pool.peak_count() == 0, "初始 peak_count 应为 0");

    // spawn：句柄非 0；alive 为 true。
    const std::uint64_t h1 = pool.spawn(make_light(1.0f));
    CHECK(h1 != invalid_handle, "spawn 应返回非 0 句柄");
    CHECK(pool.alive(h1), "spawn 后 alive 应为 true");
    CHECK(pool.alive_count() == 1, "spawn 后 alive_count 应为 1");
    CHECK(pool.peak_count() == 1, "spawn 后 peak_count 应为 1");

    // 稳定下标：第二个 spawn 的 index 应为 1（空闲表从 0 开始）。
    const std::uint64_t h2 = pool.spawn(make_light(2.0f));
    CHECK(handle_index(h1) == 0, "第一个句柄的下标应为 0");
    CHECK(handle_index(h2) == 1, "第二个句柄的下标应为 1");
    CHECK(handle_gen(h1) == 1, "第一个句柄的 gen 应为 1");
    CHECK(handle_gen(h2) == 1, "第二个句柄的 gen 应为 1");

    // write：整体替换数据；gen 不变。
    light changed = make_light(99.0f);
    changed.radius = 250.0f;
    CHECK(pool.write(h1, changed), "write 有效句柄应成功");
    const light* got = pool.try_get(h1);
    CHECK(got != nullptr, "write 后 try_get 应非空");
    CHECK(got != nullptr && got->x == 99.0f, "write 后 x 应为 99");
    CHECK(got != nullptr && got->radius == 250.0f, "write 后 radius 应为 250");
    CHECK(handle_gen(h1) == 1, "write 不应改变 gen");

    // kill：旧句柄失效；存活数减一。
    CHECK(pool.kill(h1), "kill 有效句柄应成功");
    CHECK(!pool.alive(h1), "kill 后 alive 应为 false");
    CHECK(pool.try_get(h1) == nullptr, "kill 后 try_get 应为空");
    CHECK(pool.alive_count() == 1, "kill 后 alive_count 应为 1");
    CHECK(pool.peak_count() == 2, "peak_count 应保留历史峰值 2");

    // kill 失效句柄：返回 false（不是静默成功）。
    CHECK(!pool.kill(h1), "kill 已失效句柄应返回 false");
    CHECK(!pool.write(h1, changed), "write 已失效句柄应返回 false");
    CHECK(!pool.alive(h1), "失效句柄 alive 仍为 false");

    // 稳定下标：再 spawn 应复用下标 0，但 gen 递增 ⇒ 旧句柄仍失效。
    const std::uint64_t h3 = pool.spawn(make_light(3.0f));
    CHECK(handle_index(h3) == 0, "复用槽位的下标应为 0");
    CHECK(handle_gen(h3) == 2, "复用槽位的 gen 应为 2");
    CHECK(!pool.alive(h1), "旧句柄在槽位复用后仍应失效");
    CHECK(pool.alive(h3), "新句柄应有效");

    // h2 未受影响（稳定下标：kill 不搬动其它条目）。
    CHECK(pool.alive(h2), "kill h1 不应影响 h2");
    CHECK(handle_index(h2) == 1, "h2 的下标仍应为 1");

    // -------------------------------------------------------------------------
    //  这组测试的读法
    // -------------------------------------------------------------------------
    //
    // 【为什么把断言排成这个顺序】
    //   先验证“新对象”，再验证“改写”，再验证“销毁”，最后验证“槽位复用”。
    //   这是对象的生命周期顺序；每一步都依赖前一步的结果（例如复用测试
    //   需要 h1 已被 kill）。顺序错了，后面的断言会读到未初始化的状态。
    //
    // 【为什么不用“先 spawn 一大堆再统一断言”】
    //   那样失败时很难判断是哪一步引入的。这里的每一条断言都紧跟
    //   它验证的操作；失败行号直接指向那个操作。
    //
    // 【为什么检查 peak_count 保留 2】
    //   peak 是“历史峰值”，不是“当前存活”。kill 后 alive 减到 1，但
    //   peak 仍是 2 —— 这是诊断需要的（作者想知道池曾经到过多大）。
    //   C-005 的 pool_peak 字段就是它。
    //
    // 【为什么 write 后检查 gen 仍为 1】
    //   write 是“改写数据”，不是“换一个对象”。若 write 改 gen，
    //   旧句柄会在 write 后失效 —— 那与 C-002 的 write 语义（部分更新）
    //   不符。句柄的失效只由 kill 触发。
    //
    // 【为什么失效句柄的 kill / write 都要返回 false】
    //   它们是对“已销毁对象”的命令；成功返回会让调用方误以为操作生效。
    //   在 Lua 层，这两个 false 会被翻成 L3（kill / write 的句柄已失效）。
    //
    // 【为什么 alive 查询失败只返回 false、不报错】
    //   alive 是查询，不是命令。查询的完整答案就是“能不能用”；
    //   若查询也报错，脚本就不得不用 pcall 包住每一次判断。
    //
    // 【为什么槽位复用后检查 h3 != h1】
    //   这是句柄语义的核心：下标复用是允许的（节省内存），但旧句柄
    //   不能因此复活。h3 的 gen 是 2，h1 的 gen 是 1；两者数值不同。
    //   若将来有人把 gen 重置为 1，这条断言会失败。
    //
    // 【为什么检查 h2 的下标仍为 1】
    //   稳定下标意味着 kill 不搬动其它条目。若有人改成“kill 时把最后
    //   一个元素搬到被删位置”，h2 的下标会变，旧句柄就会指向错对象。
    //   这条断言把“不搬动”钉住。
    //
    // 【这组测试的边界】
    //   它不验证池满、不验证 4096、不验证 clear；那些在后面的组里。
    //   它也不验证“句柄在 Lua 里的精度”—— 探针是 C++，句柄是 u64；
    //   Lua 的 double 精度在 Project 实机测试里验证。
    //
    // 【如果这条测试失败，先看什么】
    //   ① 下标不对：检查 free_ 的填充顺序与 spawn 的取值；
    //   ② gen 不对：检查 kill 是否递增、spawn 是否保留；
    //   ③ alive 不对：检查 meta_ 的 alive 与 gen 比较；
    //   ④ peak 不对：检查 spawn 是否更新 peak_。
    //
    // 【为什么这些排查提示写在探针里】
    //   探针失败时，读者最需要的是“下一步去哪看”。把提示写在断言
    //   附近，比让读者去翻实现更省时间。它们是注释，不改变探针行为。
    //
    // 【为什么探针把“契约编号”写在每组标题里】
    //   探针的断言是契约的投影。标题里写 C-002 / C-001，读者可以
    //   直接去契约里核对“这条语义的完整表述”。没有编号，读者只能
    //   猜“这条断言为什么必须成立”。
    //
    // 【为什么探针不打印每一条 PASS】
    //   全部通过时只打印“81 checks, 0 failures”；失败时才打印具体条目。
    //   这样成功输出很短（适合 CI 日志），失败输出足够定位。若每条
    //   PASS 都打印，几百行输出会淹没真正重要的失败行。
    //
    // 【为什么探针用 printf 而不是 std::cout】
    //   探针是纯 C++ 小工具；printf 的格式更直接，也避免 iostream 的
    //   初始化开销。输出只有英文 + 中文，UTF-8 编码与源码一致。
    //
    // 【为什么探针的 CHECK 宏带 do { } while (0)】
    //   这是宏的标准写法：让它在 if/else 里表现得像一条语句。
    //   没有 do/while，`if (x) CHECK(...); else ...` 会产生悬空 else。
    //
    // 【为什么探针不把 g_failures / g_checks 做成原子】
    //   探针是单线程的。原子变量会让代码更复杂，而没有任何收益。
    //   引擎本身也是单线程帧循环（见 light_pool.cpp 的说明）。
    //
    // 【为什么探针把测试函数都放在匿名命名空间】
    //   它们是文件内实现细节，不需要外部链接。匿名命名空间也避免
    //   与其它探针文件的符号冲突（主仓库的 probes/ 是一堆独立可执行）。
    //
    // 【为什么探针的 main 只做调用与汇总】
    //   main 不做断言、不做初始化；它只是“按顺序跑八组”。这样每组的
    //   失败输出能直接指向组名，而不是 main 里的某一行。
}

// -----------------------------------------------------------------------------
//  2. 光池：池满返回 0
// -----------------------------------------------------------------------------
//
// 【为什么这个测试不 spawn 32767 次】
//   32767 次 spawn 本身很快（约毫秒级），但为了保持探针输出简洁，
//   这里只验证“填满”的边界：spawn 到容量，再 spawn 一次应返回 0。
//   容量是编译期常量，循环次数由它决定，不写死数字。
void test_pool_full() {
    using namespace wag::light;

    light_pool pool;
    std::vector<std::uint64_t> handles;
    handles.reserve(pool_capacity);
    for (std::uint32_t i = 0; i < pool_capacity; ++i) {
        handles.push_back(pool.spawn(make_light(static_cast<float>(i))));
    }

    CHECK(pool.alive_count() == pool_capacity, "填满后 alive_count 应等于容量");
    CHECK(pool.peak_count() == pool_capacity, "填满后 peak_count 应等于容量");
    CHECK(handles.back() != invalid_handle, "最后一个 spawn 应成功");

    // 第 32768 个：池满 ⇒ 返回 0，不抛错、不覆盖任何已有槽位。
    const std::uint64_t overflow = pool.spawn(make_light(-1.0f));
    CHECK(overflow == invalid_handle, "池满时 spawn 应返回 0");
    CHECK(pool.alive_count() == pool_capacity, "池满后 alive_count 不变");

    // 已有句柄仍然有效（池满不应破坏已有条目）。
    CHECK(pool.alive(handles.front()), "池满后旧句柄仍应有效");
    CHECK(pool.alive(handles.back()), "池满后最后句柄仍应有效");
}

// -----------------------------------------------------------------------------
//  3. 光池：clear（热重载）
// -----------------------------------------------------------------------------
void test_pool_clear() {
    using namespace wag::light;

    light_pool pool;
    const std::uint64_t h1 = pool.spawn(make_light(1.0f));
    const std::uint64_t h2 = pool.spawn(make_light(2.0f));
    CHECK(pool.alive(h1) && pool.alive(h2), "clear 前两个句柄应有效");

    pool.clear();
    CHECK(pool.alive_count() == 0, "clear 后 alive_count 应为 0");
    CHECK(pool.peak_count() == 0, "clear 后 peak_count 应为 0");
    CHECK(!pool.alive(h1), "clear 后旧句柄应失效");
    CHECK(!pool.alive(h2), "clear 后旧句柄应失效");

    // 清空后重新分配：下标从 0 开始，gen 递增（旧句柄不复活）。
    const std::uint64_t h3 = pool.spawn(make_light(3.0f));
    CHECK(handle_index(h3) == 0, "clear 后首个句柄下标应为 0");
    CHECK(handle_gen(h3) > 1, "clear 后新句柄 gen 应递增（不能复活旧句柄）");
    CHECK(h3 != h1, "clear 后新句柄应不同于旧句柄");
    CHECK(!pool.alive(h1), "clear 后旧句柄仍失效");
}

// -----------------------------------------------------------------------------
//  4. 提交集合：begin_frame / submit / 4096 额度
// -----------------------------------------------------------------------------
void test_frame_basic() {
    using namespace wag::light;

    light_pool pool;
    light_frame frame;

    // 造 5 盏光。
    std::vector<std::uint64_t> hs;
    for (int i = 0; i < 5; ++i) {
        hs.push_back(pool.spawn(make_light(static_cast<float>(i))));
    }

    // 提交 3 个：成功，额度 = 3。
    submit_error e = frame.submit(pool, hs.data(), 3);
    CHECK(e.ok(), "首次 submit 3 个应成功");
    CHECK(frame.submitted_count() == 3, "提交后额度应为 3");
    CHECK(frame.handles().size() == 3, "提交集合大小应为 3");
    CHECK(!frame.full(), "3 < 4096，不应满");

    // 再提交剩下 2 个：成功，额度 = 5。
    e = frame.submit(pool, hs.data() + 3, 2);
    CHECK(e.ok(), "再次 submit 2 个应成功");
    CHECK(frame.submitted_count() == 5, "累计额度应为 5");

    // begin_frame：清空集合与额度。
    frame.begin_frame();
    CHECK(frame.submitted_count() == 0, "begin_frame 后额度应为 0");
    CHECK(frame.handles().empty(), "begin_frame 后集合应为空");

    // begin_frame 之后可以再次提交同一批句柄（新的一帧）。
    e = frame.submit(pool, hs.data(), 5);
    CHECK(e.ok(), "begin_frame 后同一批句柄应可再次提交");
}

// -----------------------------------------------------------------------------
//  5. 提交集合：重复提交 ⇒ duplicate，整批拒绝
// -----------------------------------------------------------------------------
void test_frame_duplicate() {
    using namespace wag::light;

    light_pool pool;
    light_frame frame;
    const std::uint64_t h1 = pool.spawn(make_light(1.0f));
    const std::uint64_t h2 = pool.spawn(make_light(2.0f));

    // 批内重复：数组里同一句柄出现两次。
    const std::uint64_t batch_dup[2] = {h1, h1};
    submit_error e = frame.submit(pool, batch_dup, 2);
    CHECK(e.result == submit_result::duplicate, "批内重复应返回 duplicate");
    CHECK(e.index == 1, "批内重复的位置应为 1");
    CHECK(frame.submitted_count() == 0, "批内重复应整批拒绝（额度仍 0）");

    // 先正常提交 h1；再单独提交 h1 ⇒ 跨批重复。
    const std::uint64_t one[1] = {h1};
    e = frame.submit(pool, one, 1);
    CHECK(e.ok(), "首次提交 h1 应成功");
    e = frame.submit(pool, one, 1);
    CHECK(e.result == submit_result::duplicate, "跨批重复应返回 duplicate");
    CHECK(frame.submitted_count() == 1, "跨批重复不应增加额度");

    // 另一句柄仍可提交。
    const std::uint64_t two[1] = {h2};
    e = frame.submit(pool, two, 1);
    CHECK(e.ok(), "另一句柄应可提交");
    CHECK(frame.submitted_count() == 2, "额度应为 2");

    // 新的一帧：重复检查表已清，h1 可以再次提交。
    frame.begin_frame();
    e = frame.submit(pool, one, 1);
    CHECK(e.ok(), "begin_frame 后 h1 应可再次提交");
}

// -----------------------------------------------------------------------------
//  6. 提交集合：失效句柄 ⇒ invalid_handle，整批拒绝
// -----------------------------------------------------------------------------
void test_frame_invalid() {
    using namespace wag::light;

    light_pool pool;
    light_frame frame;
    const std::uint64_t h1 = pool.spawn(make_light(1.0f));
    const std::uint64_t h2 = pool.spawn(make_light(2.0f));
    CHECK(pool.kill(h2), "kill h2 应成功");

    // 有效 + 失效混合：整批拒绝，额度不变。
    const std::uint64_t batch[2] = {h1, h2};
    submit_error e = frame.submit(pool, batch, 2);
    CHECK(e.result == submit_result::invalid_handle,
          "含失效句柄应返回 invalid_handle");
    CHECK(e.index == 1, "失效句柄的位置应为 1");
    CHECK(frame.submitted_count() == 0, "含失效句柄应整批拒绝");

    // 0 句柄也是失效句柄。
    const std::uint64_t zero[1] = {invalid_handle};
    e = frame.submit(pool, zero, 1);
    CHECK(e.result == submit_result::invalid_handle, "0 句柄应返回 invalid_handle");
}

// -----------------------------------------------------------------------------
//  7. 提交集合：4096 额度（跨批累计、commit/kill 不减）
// -----------------------------------------------------------------------------
//
// 【为什么这个测试要造 4096 盏光】
//   4096 是契约的硬上限，必须验证“正好 4096 可以、4097 拒绝”。
//   池容量 32767 足够容纳；4096 次 spawn 与一次 submit 都在毫秒级。
void test_frame_capacity() {
    using namespace wag::light;

    light_pool pool;
    light_frame frame;

    std::vector<std::uint64_t> hs;
    hs.reserve(submit_capacity + 1);
    for (std::uint32_t i = 0; i < submit_capacity; ++i) {
        hs.push_back(pool.spawn(make_light(static_cast<float>(i))));
    }

    // 4096 个一次提交：正好到上限。
    submit_error e = frame.submit(pool, hs.data(), submit_capacity);
    CHECK(e.ok(), "提交 4096 个应成功");
    CHECK(frame.submitted_count() == submit_capacity, "额度应为 4096");
    CHECK(frame.full(), "4096 时应为满");

    // 再提交 1 个：over_cap，整批拒绝，额度仍 4096。
    const std::uint64_t extra = pool.spawn(make_light(5000.0f));
    e = frame.submit(pool, &extra, 1);
    CHECK(e.result == submit_result::over_cap, "第 4097 个应返回 over_cap");
    CHECK(frame.submitted_count() == submit_capacity, "over_cap 后额度仍为 4096");

    // kill 一个已提交的句柄：额度不退（C-003）。
    CHECK(pool.kill(hs.front()), "kill 已提交句柄应成功");
    CHECK(frame.submitted_count() == submit_capacity,
          "kill 不应退还额度");
    CHECK(!pool.alive(hs.front()), "被 kill 的句柄应失效");

    // 下一帧：额度归零。
    frame.begin_frame();
    CHECK(frame.submitted_count() == 0, "begin_frame 后额度应为 0");
}

// -----------------------------------------------------------------------------
//  8. 两个上限独立（C-001）
// -----------------------------------------------------------------------------
//
// 【为什么单独一个测试】
//   C-001 的核心就是“32767 与 4096 不互相替代”。这里用“池里 5000 盏、
//   本帧只提交 10 盏”验证：池可以有超过 4096 盏；提交只认本帧额度。
void test_two_caps_independent() {
    using namespace wag::light;

    light_pool pool;
    light_frame frame;

    std::vector<std::uint64_t> hs;
    for (int i = 0; i < 5000; ++i) {
        hs.push_back(pool.spawn(make_light(static_cast<float>(i))));
    }
    CHECK(pool.alive_count() == 5000, "池里应有 5000 盏（超过 4096）");

    // 本帧只提交前 10 盏：成功。
    submit_error e = frame.submit(pool, hs.data(), 10);
    CHECK(e.ok(), "池里 5000 盏时本帧提交 10 盏应成功");
    CHECK(frame.submitted_count() == 10, "额度应为 10");

    // 池里超过 4096 不影响本帧额度。
    CHECK(pool.alive_count() > submit_capacity,
          "池容量与每帧提交上限是两个独立数字");
}

} // namespace

int main() {
    test_pool_basic();
    test_pool_full();
    test_pool_clear();
    test_frame_basic();
    test_frame_duplicate();
    test_frame_invalid();
    test_frame_capacity();
    test_two_caps_independent();

    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
