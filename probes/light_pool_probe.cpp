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
//  【注释量说明】
//    本文件按项目约定保持高注释量：每个断言都说明它对应哪条契约。
//    读者不需要去翻契约正文也能知道“为什么这条必须成立”。
// =============================================================================

#include "light/light_frame.hpp"
#include "light/light_pool.hpp"

#include <cstdio>
#include <cstdint>
#include <vector>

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
