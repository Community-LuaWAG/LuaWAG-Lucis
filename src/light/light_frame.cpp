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

// =============================================================================
//  实现说明：为什么“本帧提交集合”是一个独立对象
// =============================================================================
//
//  【职责边界】
//    本文件只实现“开始一帧 / 提交一批句柄 / 查询本帧集合”。它不知道
//    band、commit、渲染、Lua。池负责“句柄是否有效”；本对象负责
//    “这一帧提交了谁、额度用了多少、有没有重复”。
//
//  【为什么提交集合不存 light 拷贝】
//    提交集合的身份是句柄，不是数据快照。光的数据留在池里，commit /
//    渲染时再按句柄取。这样 spawn 之后 write 的改动会在本帧立刻
//    被看到 —— 提交的是“那盏光”，不是“提交那一刻的副本”。
//    代价是每次解析都要按句柄查池（O(n) 次查表），而 n ≤ 4096；
//    这与“提交集合只存句柄”的语义清晰度相比是值得的。
//
//  【为什么额度就是 handles_.size()】
//    4096 额度是“本帧提交总数”的上限（C-001/C-003）。handles_ 只追加、
//    不删除：commit 不减、kill 不退。于是“已用额度”与“集合大小”
//    是同一个量 —— 不需要第二个计数器，也就不会出现两份记账分歧。
//    begin_frame 清空 handles_，额度随之归零。
//
//  【为什么重复检查存 gen 而不是布尔】
//    同一槽位 kill 后复用会得到新句柄（新 gen）。若只记“这个下标提交
//    过”，新句柄会被误判为重复。存 gen 才能区分“同一个句柄”与
//    “同一个槽位”。重复检查按“下标 + 代号”匹配：下标相同但代号
//    不同 ⇒ 不同句柄，不算重复。
//
//  【为什么重复检查分两段】
//    第一段查“本帧之前已提交过”（seen_gen_），第二段查“本批内重复”
//    （batch_mark_ + stamp）。两段都在写入 handles_ 之前完成；任何
//    失败都整批拒绝，不修改本帧状态（原子性）。
//
//  【为什么批内查重用 stamp】
//    如果批内查重直接写 seen_gen_，失败时就要回滚已写的项。回滚代码
//    容易漏、也容易在将来加字段时失效。batch_mark_ 是草稿纸：每次
//    submit 换一个 stamp，旧标记自动失效；写坏了也不影响本帧状态。
//    代价是多一张 32767 项的 u32 表（约 128 KB），一次分配。
//
//  【为什么 stamp 回绕保护不是多余】
//    batch_stamp_ 是 u32，每调用一次 submit 加一。回绕约 42 亿次
//    submit；正常游戏碰不到。但“不会发生”的假设一旦写进注释就会
//    被当成契约 —— 所以回绕时清空 batch_mark_、stamp 从 1 重来。
//    这段代码平时不执行，执行时行为仍然正确。
//
//  【为什么校验顺序是容量 → 句柄 → 重复】
//    三者的失败都会整批拒绝，顺序不影响正确性，只影响错误信息的
//    优先级。先查容量：调用方一眼能看出“超 4096”，不需要遍历整批。
//    再查句柄：池的 alive 同时检查下标范围、存活、代号。最后查重复：
//    需要跨本帧与批内两个范围，成本最高。
//
//  【为什么失败不改状态】
//    C-003 要求“整批原子”：数组中有任何无效/失效句柄、重复句柄，或
//    超出 4096，整批拒绝，不做部分提交。这里的实现把全部校验放在
//    写入之前；batch_mark_ 的写入只影响草稿纸，不属于“状态”。
//    因此任何失败路径返回后，handles_ 与 seen_gen_ 都保持调用前的样子。
//
//  【为什么 begin_frame 只清 touched 下标】
//    seen_gen_ 有 32767 项；每帧全清是 32767 次写。本帧最多提交 4096
//    个不同句柄，只清这些下标就够了 —— 没碰过的下标本来就是 0。
//    seen_touched_ 记录本帧写过的下标；begin_frame 遍历它并清回 0。
//
//  【为什么提交集合不自己判 band / layer】
//    band 与 layer 是渲染侧概念（C-004）；提交集合不知道带的存在。
//    “提交光的 layer 不在任何 band”在 commit 时检查并 L3，而不是
//    submit 时 —— 因为 submit 时带可能还没声明。分层清楚：本对象只
//    管“提交了谁”，band/commit 管“画不画、画在哪”。
//
//  【为什么本模块不依赖日志 / 报错】
//    与 light_pool 相同：纯数据模块可以在无 Lua、无图形环境里单独测。
//    submit 的失败用 submit_result 枚举返回（over_cap / invalid_handle
//    / duplicate），调用方（原语层）负责翻译成 L3 并附上第几项出错。
//    探针可以直接断言结果枚举，不需要捕获异常或解析日志。
//
//  【为什么不用 std::unordered_set 查重】
//    查重需要“下标 + 代号”两个键；unordered_set 需要自定义哈希与
//    分配，而且每帧 clear 会有堆分配/释放。固定容量数组按下标直接
//    索引更快、无分配，且能用 touched 列表只清碰过的项。
//
//  【为什么 seen_gen_ 存 64 位代号而不是 u32】
//    句柄的 gen 是 38 位，u32 装不下。若截断到 32 位，回绕会更早，
//    两个不同句柄可能被误判为同一句柄（重复）或同一槽位（非重复）。
//    用 64 位与句柄里的 gen 同宽，比较时不需要截断。
//
//  【为什么 handles_ 的容量是 4096 而不是 32767】
//    每帧提交上限是 4096（C-001）。reserve(4096) 只是容量提示，
//    不改变 size；它在绝大多数帧里避免反复扩容。超过 4096 的提交
//    在校验阶段就被拒绝，不会进入 handles_。
//
//  【为什么 clear 与 begin_frame 实现相同】
//    两者要清的状态完全一样（handles_ / seen_gen_ / seen_touched_）。
//    语义差别只在调用方：begin_frame 是每帧开始，clear 是热重载。
//    保留两个名字是为了让调用点读起来清楚；实现共用一份，避免两份
//    清理逻辑在将来某个字段加入时分歧。
//
//  【为什么提交集合不做“自动提交”】
//    引擎只提供机制：提交是显式动作（C-003）。库层（Lumi）可以提供
//    submit_all 之类的便利，但引擎不替作者决定何时提交。自动提交会
//    让“这一帧画哪些光”变成隐式状态，违背“机制 / 法则”的分层。
//
//  【为什么提交集合不存提交时间 / 帧号】
//    帧号由帧线管理；提交集合只关心“本帧”。加帧号会让“本帧”与
//    “历史提交”混在一起，而 C-003 明确“commit 之后再 submit 不回溯
//    本帧”。不存帧号，就没有“回溯”的入口。
//
//  【为什么没有“取消提交”入口】
//    C-003 的语义是：提交之后，本帧集合与额度都由 handles_ 表达；
//    commit 不减、kill 不退。若提供 cancel，就要回答“额度退不退”
//    “重复检查表清不清”“已提交但未 commit 的灯怎么办” —— 这些
//    都会引入第二路径。没有 cancel，语义保持单向。
//
//  【已知非目标】
//    · 不做每帧提交集合的序列化（它是帧内状态）。
//    · 不做提交历史 / 回放（回放靠脚本历史，不靠集合）。
//    · 不做多帧预算（每帧独立，begin_frame 清零）。
//    · 不做“重复提交自动去重”（C-003 要求重复 ⇒ L3）。
//    · 不做“单个句柄”的 submit 形式（C-003 只收数组）。
//
//  【一个小例子（不是可执行代码）】
//    light_pool pool;
//    light::light def; def.x = 10; ...;
//    uint64_t h = pool.spawn(def);
//    light_frame frame;
//    frame.begin_frame();
//    submit_error err = frame.submit(pool, &h, 1);
//    if (!err.ok()) { /* over_cap / invalid_handle / duplicate */ }
//    // frame.handles() 即本帧提交顺序；frame.submitted_count() 即额度。
//
//  【注释量说明】
//    本文件按项目约定保持高注释量：设计判断、与契约的对应、被否决的
//    替代方案都写在代码旁边。读者不必在契约、设计文档与源码之间
//    来回跳转才能理解“为什么这样写”。
//
// =============================================================================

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
