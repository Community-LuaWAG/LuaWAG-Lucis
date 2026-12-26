// =============================================================================
//  light/light_pool.hpp —— 光源池（C-001 / C-002）
//
//  【它是什么】
//    住着“本帧可能被提交的光源”的专用池。光不再是一次性递交的数据：
//    作者先 spawn 出句柄，之后每帧只 submit 句柄。池中的光跨帧存在，
//    直到 kill 或脚本热重载。
//
//  【容量与句柄】
//    · 容量固定 32767（C-001）。不扩容、不 swap-remove，下标稳定。
//    · 句柄 53 位：index 15 位 + gen 38 位。53 位是 Lua 数字（double）
//      能精确表示的上限；再多一位，脚本侧就会开始静默舍入。
//    · 0 是无效句柄。每个槽位的初始 gen 是 1；kill 时 gen 递增，
//      所以旧句柄在槽位被复用后仍然失效。
//    · 句柄不透明：脚本只能传递、比较、当表键，不能拆位。
//
//  【它不做什么】
//    · 不负责本帧提交集合（那是 light_frame 的事）。
//    · 不负责 4096 每帧上限（那也是 light_frame 的事）。
//    · 不负责 band / commit / 渲染；它只存数据。
//    · 不依赖 GL、日志、报错。它是纯数据模块，可以在无图形环境下单独测。
// =============================================================================
#pragma once

#include "light/light.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace wag::light {

// -----------------------------------------------------------------------------
//  容量
// -----------------------------------------------------------------------------
//
// 【为什么是 32767 而不是 32768】
//   index 占 15 位 ⇒ 可表示 0..32767 共 32768 个下标。
//   留一个空位（实际只用 0..32766）不是笔误：C-001 已把容量钉成 32767，
//   而 32767 正好是 2^15 - 1，和容器池、遮挡者池同规。
//   这里用 static_assert 把“容量装得进 15 位下标”变成编译期事实。
inline constexpr std::uint32_t pool_capacity = 32767;

// -----------------------------------------------------------------------------
//  句柄编码
// -----------------------------------------------------------------------------
//
// 【为什么单池还要 gen 占 38 位】
//   单池没有 pool 位，所以 53 - 15 = 38 位全部给 gen。
//   这不是“预留将来多池”，而是把 53 位用满：gen 越大，ABA 越不可能发生。
//   （ABA：旧句柄在槽位恰好回收 2^38 次之后重新指向同一个槽。）
//
// 【初始 gen 与 0】
//   每个槽位初始 gen = 1；0 永远不会成为有效句柄。
//   0 同时是“没有句柄”的自然值（spawn 失败、未提交、未初始化）。
inline constexpr unsigned pool_index_bits = 15;
inline constexpr unsigned pool_gen_bits = 38;
inline constexpr unsigned pool_handle_bits = pool_index_bits + pool_gen_bits;

inline constexpr std::uint64_t pool_index_mask =
    (std::uint64_t{1} << pool_index_bits) - 1;
inline constexpr std::uint64_t pool_gen_mask =
    (std::uint64_t{1} << pool_gen_bits) - 1;

inline constexpr std::uint64_t invalid_handle = 0;
inline constexpr std::uint64_t max_gen = pool_gen_mask;

static_assert(pool_handle_bits <= 53,
              "光句柄超过 53 位：Lua 的 double 无法精确表示");
static_assert(pool_capacity <= (1u << pool_index_bits),
              "光池容量装不进 15 位下标");

/// 拼一个句柄。
///
/// 【为什么这里不检查 gen == 0】
/// 0 在 gen 位里是“未初始化”的哨兵；所有有效槽位都由调用方保证 gen >= 1。
/// 这里做位掩码只是防止调用方传进多余的高位。
[[nodiscard]] constexpr std::uint64_t make_handle(std::uint32_t index,
                                                  std::uint64_t gen) noexcept {
    return ((gen & pool_gen_mask) << pool_index_bits) |
           (static_cast<std::uint64_t>(index) & pool_index_mask);
}

/// 取下标。
[[nodiscard]] constexpr std::uint32_t handle_index(std::uint64_t handle) noexcept {
    return static_cast<std::uint32_t>(handle & pool_index_mask);
}

/// 取代号。
[[nodiscard]] constexpr std::uint64_t handle_gen(std::uint64_t handle) noexcept {
    return (handle >> pool_index_bits) & pool_gen_mask;
}

// -----------------------------------------------------------------------------
//  light_pool
// -----------------------------------------------------------------------------
//
// 【为什么不用 std::vector<light> 按存活压缩】
//   压缩会让下标变化 ⇒ 旧句柄指向另一个对象。
//   稳定下标是句柄语义的前提；代价是池里留“已 kill 的槽”，
//   扫描存活项时要用 alive 标记跳过。
class light_pool {
public:
    /// 与 pool_capacity 同值；给调用方一个“池对象自带容量”的读法。
    static constexpr std::uint32_t capacity = pool_capacity;

    /// 构造：一次性分配容量，之后不扩容、不搬迁。
    light_pool();

    /// 生成一盏光。成功返回非 0 句柄；池满返回 0（调用方报 L3）。
    ///
    /// 【为什么返回 0 而不是抛错】
    ///   本模块不依赖报错层；“池满”是调用方（原语层）要翻译成 L3 的事实。
    ///   返回 0 让“池满”与“句柄无效”在调用点只有一个分支。
    [[nodiscard]] std::uint64_t spawn(const light& src);

    /// 改写一盏光（整体替换字段；部分更新的语义在 Lua 边界做）。
    /// 句柄失效 / 下标越界 ⇒ false。
    bool write(std::uint64_t handle, const light& src);

    /// 销毁一盏光。成功返回 true；句柄失效 ⇒ false。
    ///
    /// 【gen 递增】销毁后旧句柄立即失效；即使该槽位马上被复用，
    /// 旧句柄的 gen 也与新句柄不同。
    bool kill(std::uint64_t handle);

    /// 句柄是否有效（活着且代号匹配）。查询失败返回 false，不报错。
    [[nodiscard]] bool alive(std::uint64_t handle) const noexcept;

    /// 取一盏光；句柄失效返回 nullptr。只读版本。
    [[nodiscard]] const light* try_get(std::uint64_t handle) const noexcept;

    /// 存活数。
    [[nodiscard]] std::uint32_t alive_count() const noexcept { return alive_; }

    /// 历史峰值（自构造或上次 clear 以来）。
    [[nodiscard]] std::uint32_t peak_count() const noexcept { return peak_; }

    /// 清空整个池（脚本热重载时调用）。旧句柄全部失效。
    ///
    /// 【为什么也重置 peak】
    ///   重载等于“新的一代脚本 + 新的池”；旧代的峰值不属于新代。
    void clear() noexcept;

    /// 遍历存活条目（提交集合解析、调试用）。
    template <typename Fn>
    void for_each_live(Fn&& fn) const {
        for (std::uint32_t i = 0; i < pool_capacity; ++i) {
            if (meta_[i].alive) {
                fn(data_[i]);
            }
        }
    }

    /// 按稳定下标直接读（调试 / 探针用；不做存活检查）。
    [[nodiscard]] const light& at(std::uint32_t index) const noexcept {
        return data_[index];
    }

private:
    /// 每个槽位的元数据：代号与存活标记。
    ///
    /// 【为什么 gen 用 64 位而不是 32 位】
    ///   句柄里 gen 占 38 位，32 位装不下；用 64 位让运算不需要截断，
    ///   回绕判断也简单。
    struct slot_meta {
        std::uint64_t gen = 1;
        bool alive = false;
    };

    /// 槽位数据（容量固定）。
    std::vector<light> data_;

    /// 槽位元数据（与 data_ 等长）。
    std::vector<slot_meta> meta_;

    /// 空闲下标表（LIFO）。back() 是下一次分配的下标。
    std::vector<std::uint32_t> free_;

    /// 当前存活数。
    std::uint32_t alive_ = 0;

    /// 历史峰值。
    std::uint32_t peak_ = 0;
};

} // namespace wag::light
