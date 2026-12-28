// =============================================================================
//  light/light_query.hpp —— light.cast 的 CPU 几何查询（C-022）
//
//  【它是什么】
//    一个纯 CPU 的线段—矩形相交查询：给定 from/to 与 depth，遍历遮挡者池的
//    几何（矩形 + rot），找出最近的命中。它不读遮蔽图、不读光图、不碰 GL。
//
//  【为什么放在 wag_light】（C-027）
//    wag_light 是纯数据模块：没有 GL、没有 Lua、没有日志、没有引擎。
//    light.cast 的结果只取决于遮挡者池里的几何与查询参数 —— 它和渲染
//    分辨率、窗口大小、GL 状态都无关。放进 wag_light 之后，探针可以在
//    没有窗口的环境里验证几何语义，符合 C-027 的模块边界。
//
//  【它不做什么】
//    · 不吃 image alpha：V1 的 cast 只按矩形几何判断；alpha 留给遮蔽图。
//    · 不计算透射衰减：transmission 原样返回命中者的 0..255，不做乘法。
//    · 不做深度排序：它只比较 depth 是否 <= 查询 depth；谁“最近”由线段
//      参数 t 决定，而不是由 depth 决定。depth 只用于过滤。
//    · 不访问池的名字：池的遍历由 renderer 做（occluder_pools_ 在那里）。
//
//  【与渲染口径的一致性】
//    渲染的遮挡者顶点由 occluders.cpp 生成：
//      local = (a_corner * 2 - 1) * (w/2, h/2)
//      world = center + (local.x*cos(rot) - local.y*sin(rot),
//                        local.x*sin(rot) + local.y*cos(rot))
//    ⇒ 矩形以 (x, y) 为中心、rot 为逆时针角度（度）。
//    本文件把世界点反变换到局部空间（旋转 -rot）后做 AABB slab 测试，
//    与上面的顶点公式是同一几何。负的 w/h 在渲染里只是翻转角点顺序，
//    覆盖的区域与 |w|/|h| 相同；这里用 fabs 处理，保持一致。
//
//  【为什么不做“射线”而做“线段”】
//    契约是 from → to 的线段：命中点必须落在线段内（t ∈ [0,1]）。
//    如果 to 之外还有遮挡者，那不属于这次查询；返回 t 超出 1 的命中
//    会让“这条光路到不到得了”的语义变成“无限延长线上有没有墙”。
// =============================================================================
#pragma once

#include "light/occluder_pool.hpp"

#include <cstdint>

namespace wag::light {

// -----------------------------------------------------------------------------
//  查询与结果
// -----------------------------------------------------------------------------

/// light.cast 的输入。
///
/// 【字段含义】
///   from_x/from_y：线段起点（世界坐标）
///   to_x/to_y：线段终点（世界坐标）
///   depth：深度过滤阈值；只考虑 occluder.depth <= depth 的遮挡者。
///
/// 【为什么 depth 默认 255】
///   255 是 u8 的最大值，等价于“不过滤”。cast 的 depth 是可选过滤条件；
///   省略时返回全部遮挡者里的最近命中，是最直观的默认。
struct cast_query {
    float from_x = 0.0f;
    float from_y = 0.0f;
    float to_x = 0.0f;
    float to_y = 0.0f;
    std::uint8_t depth = 255;
};

/// light.cast 的结果（最近命中）。
///
/// 【blocked】是否命中任何遮挡者。false 时其余字段为 0。
/// 【hit_x/hit_y】命中点（世界坐标）。命中点由 from + t*(to-from) 算得。
/// 【transmission】命中遮挡者的 transmission（0..255）；不是衰减后的光。
/// 【depth】命中遮挡者的 depth（0..255）。
/// 【t】命中在线段上的参数（0=from，1=to）。这是给调用方/测试用的内部量，
///   Lua 层不暴露；保留它是因为“最近”必须有一个可比较的数，而不是靠
///   距离平方再开方（开方只会多一次舍入误差）。
struct cast_hit {
    bool blocked = false;
    float hit_x = 0.0f;
    float hit_y = 0.0f;
    std::uint8_t transmission = 0;
    std::uint8_t depth = 0;
    float t = 2.0f;  ///< 初始值大于 1，保证任何线段内命中都能覆盖它
};

// -----------------------------------------------------------------------------
//  查询函数
// -----------------------------------------------------------------------------

/// 单个遮挡者是否与线段相交；相交时把最近的 t 写入 t_hit。
///
/// 【过滤】occluder.depth > query.depth 的遮挡者直接返回 false。
/// 【几何】矩形以 (x, y) 为中心、w/h 为尺寸、rot 为逆时针角度（度）。
/// 【边界】线段端点或矩形边界上的命中都算命中；完全重合的零长度线段
///   若落在矩形内也算命中（t=0）。
/// 【退化】w/h 为 0 的矩形不覆盖任何面积 ⇒ 不相交；非有限的遮挡者字段
///   直接跳过（不崩溃、不产生 NaN 命中点）。
/// 【不含】image alpha、transmission 的透明度判断。
[[nodiscard]] bool cast_occluder(const cast_query& q, const occluder& o,
                                 float& t_hit) noexcept;

/// 遍历一个遮挡者池，把比当前 hit 更近的命中写入 hit。
///
/// 【最近的定义】t 更小者更近；t 相同（数值容差内）时取 depth 更小者，
///   与渲染里“depth 小的后画、覆盖 depth 大的”一致。再相同则保留先遇到
///   的那个（池按固定下标遍历，结果确定）。
/// 【为什么传 hit 引用而不是返回】renderer 要跨多个池找全局最近；让调用方
///   持有当前最好结果，逐池更新，避免把所有命中收集成数组再排序。
void cast_pool(const cast_query& q, const occluder_pool& pool,
               cast_hit& hit) noexcept;

} // namespace wag::light
