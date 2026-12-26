// =============================================================================
//  light/light_frame.cpp —— 本帧提交集合的实现（C-003 / C-004）
//
//  【本文件只做三件事】
//    开始一帧、提交一批句柄、查询本帧集合。
//    它不知道 band、commit、渲染，也不知道 Lua。
//
//  【为什么“重复”要在这里查、不在池里查】
//    池关心的是“句柄是否有效”；“同一句柄本帧提交两次”是帧级规则。
//    两者混淆会让池记住帧号 —— 池就会从跨帧资源变成帧状态。
//    所以池只答有效，帧只答重复。
// =============================================================================

#include "light/light_frame.hpp"

namespace wag::light {

// -----------------------------------------------------------------------------
//  构造
// -----------------------------------------------------------------------------
//
// 【为什么 seen_gen_ 一次分配满池容量】
//   下标范围由池容量固定。按需扩容会让 submit 在中途分配，而 submit
//   的原子性要求“校验阶段不产生副作用”—— 分配不算逻辑副作用，但
//   它会让失败路径更复杂。一次分配换来更简单的原子性证明。
//
// 【为什么 batch_mark_ 也分配满池容量】
//   批内查重按池下标打标记，范围与池相同。它是草稿纸，内容由 stamp 决定
//   是否有效，所以不需要每帧清空。
light_frame::light_frame()
    : seen_gen_(pool_capacity, 0),
      batch_mark_(pool_capacity, 0) {
    handles_.reserve(submit_capacity);
    seen_touched_.reserve(submit_capacity);
}

// -----------------------------------------------------------------------------
//  begin_frame / clear
// -----------------------------------------------------------------------------
//
// 【为什么只清 touched 下标】
//   seen_gen_ 有 32767 项；每帧全清是 32767 次写。本帧最多提交 4096 个
//   不同句柄，只清这些下标就够了 —— 没碰过的下标本来就是 0。
//
// 【为什么 handles_ 也 clear】
//   handles_ 的 size 就是“本帧已用额度”。清空它等于额度归零；
//   两件事用同一处状态表达，避免“额度”与“集合”两份记账。
void light_frame::begin_frame() noexcept {
    for (const std::uint32_t index : seen_touched_) {
        seen_gen_[index] = 0;
    }
    seen_touched_.clear();
    handles_.clear();
}

void light_frame::clear() noexcept {
    // 与 begin_frame 相同的状态；语义差别只在调用方（重载 vs 帧开始）。
    begin_frame();
}

// -----------------------------------------------------------------------------
//  submit
// -----------------------------------------------------------------------------
//
// 【校验顺序】
//   1. 容量：本帧累计 + 本批长度 > 4096 ⇒ over_cap（整批拒绝）。
//   2. 逐项：句柄有效（池活着）⇒ 否则 invalid_handle。
//   3. 逐项：重复（批内或本帧已提交）⇒ duplicate。
//   全部通过后才写入 handles_ 与 seen_gen_。
//
// 【为什么先查容量再查句柄】
//   容量失败与句柄失败都会整批拒绝；先查容量让“超限”这种调用方一眼
//   能看出的问题不需要遍历整批。顺序不影响结果，只影响错误信息的优先级。
//
// 【为什么批内查重用 stamp 而不是写 seen_gen_】
//   校验阶段若写 seen_gen_，失败就得回滚；而“失败不改状态”是原子性
//   最容易被破坏的地方。batch_mark_ 只是草稿纸：写坏了也不影响本帧
//   提交集合；下一次 submit 换一个 stamp，旧标记自动失效。
submit_error light_frame::submit(const light_pool& pool,
                                 const std::uint64_t* handles,
                                 std::size_t count) {
    submit_error err;

    // ---- 1. 容量 ----
    // 用减法比较避免“handles_.size() + count”溢出（虽然 4096 很小，
    // 但 count 来自 Lua 数组长度，理论上可以极大；先判 count 是否超过
    // 剩余额度更安全）。
    if (count > submit_capacity ||
        handles_.size() > submit_capacity - count) {
        err.result = submit_result::over_cap;
        err.index = 0;
        return err;
    }

    // ---- 2. 句柄有效 ----
    // 池的 alive 已经同时检查“下标范围、存活、代号”。0 句柄返回 false。
    for (std::size_t i = 0; i < count; ++i) {
        if (!pool.alive(handles[i])) {
            err.result = submit_result::invalid_handle;
            err.index = i;
            return err;
        }
    }

    // ---- 3. 重复 ----
    // 3a. 本帧之前已提交过：查 seen_gen_。
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint32_t index = handle_index(handles[i]);
        if (seen_gen_[index] != 0 &&
            seen_gen_[index] == handle_gen(handles[i])) {
            err.result = submit_result::duplicate;
            err.index = i;
            return err;
        }
    }

    // 3b. 批内重复：用 batch_mark_ + 本批 stamp 做 O(1) 查重。
    //
    // 【stamp 回绕】batch_stamp_ 是 u32；每调用一次 submit 加一。
    //   回绕（约 42 亿次 submit）时把 batch_mark_ 清空、stamp 从 1 重来。
    //   回绕保护只是为了不依赖“不会发生”的假设；正常游戏永远碰不到。
    if (batch_stamp_ == 0xFFFFFFFFu) {
        batch_mark_.assign(pool_capacity, 0);
        batch_stamp_ = 0;
    }
    ++batch_stamp_;
    const std::uint32_t stamp = batch_stamp_;

    for (std::size_t i = 0; i < count; ++i) {
        const std::uint32_t index = handle_index(handles[i]);
        if (batch_mark_[index] == stamp) {
            // 批内重复：本批前面已经出现过同一个下标 + 代号。
            // batch_mark_ 是草稿纸，不在这里回滚 —— 本次 submit 失败，
            // 下一次 submit 会换新 stamp，旧标记不会被再读到。
            err.result = submit_result::duplicate;
            err.index = i;
            return err;
        }
        batch_mark_[index] = stamp;
    }

    // ---- 4. 写入提交集合 ----
    // 到这里整批校验通过。写入 seen_gen_（供“本帧再次提交”检查）与
    // handles_（提交顺序 + 额度）。
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint32_t index = handle_index(handles[i]);
        seen_gen_[index] = handle_gen(handles[i]);
        seen_touched_.push_back(index);
    }
    handles_.insert(handles_.end(), handles, handles + count);
    return err; // result == ok
}

} // namespace wag::light
