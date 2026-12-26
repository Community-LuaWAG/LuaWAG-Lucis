// =============================================================================
//  light/light_pool.cpp —— 光源池的实现（C-001 / C-002）
//
//  【本文件只做四件事】
//    分配、改写、销毁、查询。
//    它不知道 band、commit、4096、渲染，也不知道 Lua。
//
//  【为什么这些语义都在池里、不在 Lua 层】
//    句柄的代号递增、稳定下标、池满返回 0 —— 这些是“句柄能不能骗过引擎”
//    的底层保证。放在 Lua 层等于让每个入口各自记一遍，迟早有一处漏掉。
//    放在池里则只有一份实现，入口只做类型校验。
//
//  【为什么本文件不 include 日志 / 报错】
//    light 模块（wag_light）是纯数据模块。它可以在无图形、无 Lua 的环境下
//    单独编译、单独跑探针。池满 / 失效句柄由调用方决定报什么级别。
// =============================================================================

#include "light/light_pool.hpp"

namespace wag::light {

// -----------------------------------------------------------------------------
//  构造
// -----------------------------------------------------------------------------
//
// 【为什么一次性 resize 而不是 reserve】
//   下标访问 data_[i] 与 meta_[i] 必须始终合法；reserve 只保证容量，
//   不保证 size。若只 reserve，第一次 spawn 前下标访问就是 UB。
//   容量固定 32767，一次性分配的开销可以接受。
light_pool::light_pool() {
    data_.resize(pool_capacity);
    meta_.resize(pool_capacity);

    // 【空闲表为什么倒着填】
    //   back() 是下一次分配的下标。倒着填（先 32766，最后 0）之后，
    //   back() 先给出 0 ⇒ 分配顺序是 0,1,2,... ⇒ 调试时下标直观。
    //   正着填会让第一个下标是 32766，探针输出很难读。
    free_.reserve(pool_capacity);
    for (std::uint32_t i = pool_capacity; i > 0; --i) {
        free_.push_back(i - 1);
    }
}

// -----------------------------------------------------------------------------
//  spawn
// -----------------------------------------------------------------------------
//
// 【为什么“池满”返回 0 而不是报错】
//   返回 0 与“句柄无效”共用一个出口：调用方只需要检查一次“是不是 0”。
//   报错的级别（L3）与上下文（哪个原语、哪个字段）属于调用方 ——
//   池不知道自己在被谁调用，也不应该知道。
std::uint64_t light_pool::spawn(const light& src) {
    // 空闲表为空 = 没有可分配槽位。注意：已 kill 的槽会立刻回到 free_，
    // 所以“空闲表为空”等价于“存活数 == 容量”。
    if (free_.empty()) {
        return invalid_handle;
    }

    // 【为什么先取下再改元数据】
    //   取下标只碰 free_，不碰 data_；顺序清楚，失败路径也少。
    const std::uint32_t index = free_.back();
    free_.pop_back();

    slot_meta& m = meta_[index];

    // 【gen 保留而不是重置】
    //   槽位被复用时，旧句柄必须继续失效。若把 gen 重置成 1，
    //   旧句柄就会“复活”指向新对象 —— 那是句柄系统最严重的静默错误。
    //   所以这里只保留 gen，不动它；只有 kill 才递增 gen。
    const std::uint64_t keep_gen = m.gen;

    // 覆盖数据为调用方给的值。light 是纯数据聚合，没有指针成员，
    // 直接赋值即深拷贝。
    data_[index] = src;

    // 元数据：gen 不动，标记存活。
    m.gen = keep_gen;
    m.alive = true;

    // 计数与峰值。
    ++alive_;
    if (alive_ > peak_) {
        peak_ = alive_;
    }

    // 句柄 = index + gen。gen 至少为 1，所以句柄永远非 0。
    return make_handle(index, m.gen);
}

// -----------------------------------------------------------------------------
//  write
// -----------------------------------------------------------------------------
//
// 【整体替换】
//   池层不关心“哪些字段是部分更新”。部分更新的语义在 Lua 边界完成：
//   先把旧 light 读出来，覆盖调用方给的字段，再把完整 light 交给这里。
//   这样池只有一种写语义，不需要记住“缺省字段”这种上下文。
bool light_pool::write(std::uint64_t handle, const light& src) {
    // 先验句柄：0、越界、代号不匹配、槽位不存活 —— 一律 false。
    // 查询类入口不报错；命令类入口由调用方把 false 翻成 L3。
    const std::uint32_t index = handle_index(handle);
    if (handle == invalid_handle || index >= pool_capacity) {
        return false;
    }
    slot_meta& m = meta_[index];
    if (!m.alive || handle_gen(handle) != m.gen) {
        return false;
    }

    // 【gen 与存活标记必须保留】
    //   src 是 light，不含元数据；但为了防御性，这里显式只覆盖 data_。
    //   若将来 light 里加了任何“生命周期”字段，也不该被 write 改掉。
    data_[index] = src;
    return true;
}

// -----------------------------------------------------------------------------
//  kill
// -----------------------------------------------------------------------------
//
// 【kill 为什么递增 gen】
//   不递增的话，旧句柄在槽位复用后会指向新对象 —— 旧句柄“复活”。
//   递增之后，旧句柄的 gen 与槽位新 gen 不同，alive 永远返回 false。
//
// 【gen 回绕】
//   gen 用 38 位，回绕需要 2^38 次复用同一个槽。以 60 Hz 每秒 kill 一次
//   计算，也要一万年以上。这里仍然写回绕保护（回到 1，跳过 0），
//   因为“不会发生”的假设一旦写进注释，就会有人把它当契约。
bool light_pool::kill(std::uint64_t handle) {
    const std::uint32_t index = handle_index(handle);
    if (handle == invalid_handle || index >= pool_capacity) {
        return false;
    }
    slot_meta& m = meta_[index];
    if (!m.alive || handle_gen(handle) != m.gen) {
        return false;
    }

    // 标记死亡、代号 +1。
    m.alive = false;
    ++m.gen;
    if (m.gen == 0 || m.gen > max_gen) {
        // 回绕保护：0 是无效代号；超过 38 位的部分会破坏句柄编码。
        m.gen = 1;
    }

    // 槽位回到空闲表。稳定下标：data_ 不搬动，其它句柄不受影响。
    free_.push_back(index);
    --alive_;
    return true;
}

// -----------------------------------------------------------------------------
//  alive / try_get
// -----------------------------------------------------------------------------
//
// 【为什么查询类不报错】
//   alive 的调用方是在问“这个句柄还能用吗”；回答 false 就是完整答案。
//   若查询也报错，脚本就不得不用 pcall 包住每一次判断 —— 那是把
//   正常控制流变成异常控制流。
bool light_pool::alive(std::uint64_t handle) const noexcept {
    const std::uint32_t index = handle_index(handle);
    if (handle == invalid_handle || index >= pool_capacity) {
        return false;
    }
    const slot_meta& m = meta_[index];
    return m.alive && handle_gen(handle) == m.gen;
}

const light* light_pool::try_get(std::uint64_t handle) const noexcept {
    const std::uint32_t index = handle_index(handle);
    if (handle == invalid_handle || index >= pool_capacity) {
        return nullptr;
    }
    const slot_meta& m = meta_[index];
    if (!m.alive || handle_gen(handle) != m.gen) {
        return nullptr;
    }
    return &data_[index];
}

// -----------------------------------------------------------------------------
//  clear
// -----------------------------------------------------------------------------
//
// 【重载时为什么可以“清空”而不是“逐句柄 kill”】
//   脚本热重载意味着旧 Lua 状态整体作废：旧句柄不会再被任何脚本持有。
//   此时逐个 kill 既慢又没有意义；直接清空，把每个槽位的 gen 也归零重置。
//
// 【为什么 gen 重置成 1】
//   新的一代脚本应当得到“干净”的句柄空间。若 gen 继续沿用旧值，
//   旧句柄（虽然不会被旧脚本使用，但可能被调试/日志保留）仍然有
//   极小概率与新句柄撞上。重置 gen 让“重载”在句柄层面也是新的一代。
void light_pool::clear() noexcept {
    // 重建空闲表，顺序与构造时一致（倒着填，先分配 0）。
    free_.clear();
    free_.reserve(pool_capacity);
    for (std::uint32_t i = pool_capacity; i > 0; --i) {
        free_.push_back(i - 1);
    }

    // 重置每个槽位的元数据。数据内容不需要清零：
    // 下次 spawn 会整体覆盖 data_；而查询必须经过 alive 检查，
    // 未 spawn 的槽位永远读不到。
    for (std::uint32_t i = 0; i < pool_capacity; ++i) {
        meta_[i].gen = 1;
        meta_[i].alive = false;
    }

    alive_ = 0;
    peak_ = 0;
}

} // namespace wag::light
