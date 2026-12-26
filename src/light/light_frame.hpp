// =============================================================================
//  light/light_frame.hpp —— 本帧提交集合（C-003 / C-004）
//
//  【它是什么】
//    记录“这一帧提交了哪些光句柄”。它不拥有光的数据（那在 light_pool），
//    只拥有提交顺序与 4096 额度。
//
//  【为什么需要它】
//    · 池中的光跨帧存在；但“这一帧画哪些”是帧级状态，begin_frame 清零。
//    · 4096 是按帧累计的上限（C-001）；commit 不减、kill 不退。
//    · 重复提交必须是 L3：同一句柄在一次数组内重复，或本帧再次提交。
//    · band/commit 只认本帧提交集合，池中未提交的光完全免于 band 检查。
//
//  【它不做什么】
//    · 不拥有光数据；不负责 spawn / write / kill。
//    · 不负责渲染、band 声明、commit。它只记“提交了谁”。
//    · 不依赖 GL、日志、报错；校验失败只返回结果，由原语层翻成 L3。
// =============================================================================
#pragma once

#include "light/light_pool.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace wag::light {

/// 每帧提交上限（C-001）。与池容量 32767 是两个独立上限。
inline constexpr std::uint32_t submit_capacity = 4096;

/// submit 的结果。
///
/// 【为什么用枚举而不是抛错】
///   light 模块是纯数据模块，不依赖报错层；调用方（原语层）需要知道
///   失败原因才能拼出准确的 L3 信息。返回结果让“为什么失败”可读，
///   也让模块能在无 Lua 的探针里测试。
enum class submit_result : std::uint8_t {
    ok = 0,             ///< 整批接受
    over_cap = 1,       ///< 本帧累计 + 本批长度 > 4096
    invalid_handle = 2, ///< 批内某个句柄无效 / 失效
    duplicate = 3,      ///< 批内或本帧重复提交同一句柄
};

/// 失败结果 + 出错位置（批内下标；over_cap 时为 0）。
struct submit_error {
    submit_result result = submit_result::ok;
    std::size_t index = 0;

    [[nodiscard]] bool ok() const noexcept { return result == submit_result::ok; }
};

// -----------------------------------------------------------------------------
//  light_frame
// -----------------------------------------------------------------------------
//
// 【为什么这里存 handles 而不是 light 拷贝】
//   提交集合的身份是句柄。光的数据留在池里，commit / 渲染时再按句柄取；
//   这样 spawn 之后 write 的改动会立刻被本帧看到（提交的是“那盏光”，
//   不是“提交那一刻的副本”）。
//
// 【为什么 seen_gen_ 存代号而不是布尔】
//   同一槽位 kill 后复用会得到新句柄（新 gen）。若只记“这个下标提交过”，
//   新句柄会被误判为重复。记代号才能区分“同一个句柄”与“同一个槽位”。
class light_frame {
public:
    light_frame();

    /// 每帧开始：清空提交集合与重复表。额度归零。
    ///
    /// 【为什么不清池】
    ///   池中的光是跨帧的；begin_frame 只重置“这一帧提交了谁”。
    void begin_frame() noexcept;

    /// 脚本热重载：与 begin_frame 相同，但语义上属于“旧的一代结束”。
    void clear() noexcept;

    /// 提交一批句柄。
    ///
    /// 【批量原子】先校验整批（容量、句柄有效、重复），全部通过才追加。
    ///   任何一项失败，本帧提交集合与额度都不变。
    /// 【重复检查】同一句柄在批内重复，或本帧之前已提交过，都算重复。
    /// 【额度】提交成功后额度 += count；commit 不减、kill 不退。
    [[nodiscard]] submit_error submit(const light_pool& pool,
                                      const std::uint64_t* handles,
                                      std::size_t count);

    /// 本帧提交的句柄（按提交顺序）。
    [[nodiscard]] const std::vector<std::uint64_t>& handles() const noexcept {
        return handles_;
    }

    /// 本帧提交总数（= 额度已用）。
    [[nodiscard]] std::uint32_t submitted_count() const noexcept {
        return static_cast<std::uint32_t>(handles_.size());
    }

    /// 额度是否已满（本帧不能再提交）。
    [[nodiscard]] bool full() const noexcept {
        return handles_.size() >= submit_capacity;
    }

private:
    /// 提交顺序。也是 4096 额度的唯一记账处：从不移除，故 size == 已用额度。
    std::vector<std::uint64_t> handles_;

    /// 重复检查表：按下标存“已提交的代号”；0 表示该下标本帧未提交。
    ///
    /// 【为什么按池容量分配】
    ///   下标范围由池容量固定（32767）。一次分配、永不扩容；
    ///   每帧只清“本帧碰过的下标”（seen_touched_），不清整张表。
    std::vector<std::uint64_t> seen_gen_;

    /// 本帧被标记过的下标；begin_frame 只清这些。
    std::vector<std::uint32_t> seen_touched_;

    /// 批内查重用的临时标记（每个 submit 调用一个 stamp）。
    ///
    /// 【为什么不复用 seen_gen_】
    ///   校验阶段若写 seen_gen_，失败就得回滚；而“失败不改状态”是原子性
    ///   最容易被破坏的地方。单独的 batch_mark_ 只是草稿纸：它写坏了也
    ///   不影响本帧提交集合，下一次 submit 会换 stamp 重新开始。
    std::vector<std::uint32_t> batch_mark_;

    /// 当前批的 stamp（每次 submit 递增；回绕时清空 batch_mark_ 重来）。
    std::uint32_t batch_stamp_ = 0;
};

} // namespace wag::light
