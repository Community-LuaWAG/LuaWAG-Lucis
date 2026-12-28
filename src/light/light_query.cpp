// =============================================================================
//  light/light_query.cpp —— light.cast 的 CPU 几何（C-022）
//
//  【本文件的全部工作】
//    把一个世界点按遮挡者的 rot 反旋转到局部坐标，再用 AABB slab 测试
//    线段与矩形是否相交，取最近的 t。
//
//  【C-022 逐条对应】
//
//  1. 语义：CPU 几何查询，问“从 from 到 to 这条线段有没有被遮挡者挡住”。
//     → 本文件只做旋转、平移、slab；不读遮蔽图、不读光图、不碰 GL、
//       不查纹理、不依赖窗口/分辨率。输入只有 cast_query 与 occluder。
//  2. API：wag.light.cast { from = {x, y}, to = {x, y}, depth = ... }
//     → 命中表 { blocked, hit_x, hit_y, transmission, depth }。
//     → 表解析与返回表在 script/primitives.cpp 的 l_light_cast；本文件只填
//       cast_hit（多一个内部 t，用于“最近”比较，Lua 不暴露）。
//  3. 遮挡者来源：遮挡者池的几何（矩形 + rot），不含 image alpha。
//     → 本文件从不读 occluder.image；transmission 只原样返回，不参与
//       是否命中的判断（transmission=255 也照样算命中）。
//  4. depth：只考虑 occluder.depth <= 查询 depth 的遮挡者；返回最近命中。
//     → 见 cast_occluder 第 1 步；过滤在几何之前，被过滤者不付 slab 成本。
//     → “最近”= 线段参数 t 最小（from 为 0、to 为 1），不是 depth 最小。
//       depth 只负责过滤；t 相同（重叠表面）时才用 depth 小者打破平局。
//  5. transmission：返回命中遮挡者的原值（0..255），不返回衰减后的光。
//     → 见 cast_pool 写 hit.transmission = o.transmission。
//  6. 调用时机：任意逻辑钩子；CPU 侧；不碰 GL。
//     → 本文件没有任何 GL/日志/引擎依赖；wag_light 是纯数据模块。
//  7. 频率上限：每帧 256 次；超过 ⇒ L2 一次。
//     → 计数与 L2 在 renderer::light_cast（draw/light/occluders.cpp），
//       因为上限是“每次引擎帧”的状态，属于 renderer 而不是纯几何。
//  8. 失败：遮挡者池不存在 / 参数非法 ⇒ L3；无命中不是错误。
//     → 参数校验与“一个池都没有”的 L3 在 Lua 原语层；
//       本文件对无命中返回 false / blocked=false，不产生任何错误。
//  9. 验收：几何命中与画面遮挡一致（不含 alpha）；depth 过滤正确；rot 正确；
//     transmission 正确；超过 256 有 L2。
//     → 几何与 occluders.cpp 的顶点公式同一套（见下）；探针
//       probes/light_query_probe.cpp 覆盖命中/不命中/rot/depth/最近/退化。
//
//  【为什么反旋转而不是正旋转线段】
//    遮挡者的顶点在渲染时由“中心 + R(rot) * 局部角点”生成。把查询点
//    反旋转 R(-rot) 之后，矩形就轴对齐了；slab 测试只需要四次除法/比较。
//    若旋转线段，就要算旋转后的四边形四条边，复杂度更高、边界更难统一。
//
//  【与渲染几何逐项对齐】occluders.cpp 的顶点公式：
//      local = (corner * 2 - 1) * (w/2, h/2)
//      world = center + (local.x*cos - local.y*sin, local.x*sin + local.y*cos)
//    所以世界点 p 在局部空间是：
//      d = p - center
//      local = ( d.x*cos + d.y*sin, -d.x*sin + d.y*cos )
//    这正是 R(-rot) 作用在 d 上。w/h 用绝对值：渲染里负 w 只翻转角点顺序，
//    覆盖区域不变；cast 也不应因符号不同而改变“有没有挡住”。
//
//  【slab 测试的推导】
//    线段 p(t) = from + t * dir，t ∈ [0, 1]。
//    矩形在局部空间是 [-hw, hw] × [-hh, hh]。对 x 轴：
//      -hw <= ox + t*dx <= hw
//    解出 t 的区间（dx 为 0 时要么恒成立、要么恒不成立）；y 轴同理。
//    两个区间的交集就是“线段落在矩形内”的 t 范围；交集中最小的 t 就是
//    线段第一次进入矩形的时刻。
//    · 若 dir 分量为 0：该轴要么全程在内（区间为 (-inf, +inf)），
//      要么全程在外（直接不交）。
//    · 除法结果可能是 inf：用比较即可，不需要特别处理；只需保证
//      “区间为空”的判断正确（tmin > tmax）。
//    · 浮点容差：边界命中算命中；这里不加 epsilon，因为渲染的覆盖同样
//      以顶点坐标为准，加容差反而会与画面差半个像素。
//    · tmin 初始为 0、tmax 初始为 1：这一步同时把区间与线段范围求交。
//      因此 from 在矩形内时 tmin 会被夹到 0（最近命中就是 from）。
//
//  【为什么不用 std::fabs 以外的数学库】
//    cos/sin 是标准库；slab 只需要除法与 min/max。没有 sqrt、没有 atan2，
//    结果在不同平台上更容易一致。
//
//  【depth 过滤的位置】
//    在 cast_occluder 里先比较 depth，再做几何；这样被过滤掉的遮挡者
//    不付旋转与 slab 的成本，也避免“先命中再丢弃”导致的 t 选择错误。
//
//  【t 相同怎么办】
//    线段恰好在同一个 t 穿过两个遮挡者（例如两块墙在一点相接）。渲染里
//    depth 小的后画、覆盖 depth 大的，所以 cast 也取 depth 小者。再相同
//    时保留先遇到的那个：池按下标遍历，结果确定、不依赖 unordered 顺序。
//
//  【为什么不在这里遍历 occluder_pools_】
//    池表（名字 → 池）属于 renderer；wag_light 只知道 occluder_pool。
//    cast_pool 只遍历一个池；renderer 对每个池调用它并保留全局最近的
//    命中。这样 wag_light 不依赖 std::map 的命名池结构，C-027 的模块
//    边界保持干净。
//
//  【退化与非法值的处理清单】
//    · w/h 为 0：矩形不覆盖任何面积 ⇒ 不命中（渲染也不会覆盖像素）。
//    · w/h 为负：用绝对值，覆盖区域与渲染翻转角点后一致。
//    · 遮挡者字段 NaN/Inf：跳过，不让 NaN 传播进 hit_x/hit_y。
//    · 查询点 NaN/Inf：跳过（Lua 层已先报 L3，这里是 C++ 兜底）。
//    · 零长度线段：退化为点；点在矩形内 ⇒ t=0 命中，否则不命中。
//    · 起点在矩形内：t=0 命中（不是从矩形出口算起）。
//    · 终点恰在边界：t=1 命中（闭区间）。
//
//  【为什么没有自检环境变量】
//    本文件是纯函数，探针 probes/light_query_probe.cpp 可以直接构造
//    occluder_pool 调 cast_pool / cast_occluder，不需要窗口或 GL；
//    把自检放在探针里比在引擎里加 WAG_* 环境变量更直接。
//
//  【注释量说明】
//  本文件按项目约定保持高注释量：上面这些说明是为了让后来者不必靠猜。
// =============================================================================

#include "light/light_query.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace wag::light {

namespace {
// 数值容差：只用于“t 几乎相同”的比较，不用于几何相交判定。
// 【为什么用 1e-6】线段参数 t ∈ [0,1]；1e-6 远大于 float 的舍入误差
//   量级，又远小于任何有意设计的“前后两块墙”的间距。
// 【为什么不做“t 在容差内就算更近”】t 是几何事实，不能因为浮点噪声
//   就把“后面那块墙”当成更近；容差只用于同一交点处的 depth 平局。
constexpr float kTieEpsilon = 1e-6f;

// 【点是否在矩形内】slab 测试的退化版本：dir 两个分量都为 0 时，
//   “线段”退化成一个点。此时直接判断该点是否落在矩形内。
// 【为什么单独处理】slab 在 dir=0 时会把区间算成 (-inf, +inf)，
//   两个轴都如此时交集也是 (-inf, +inf)，tmin 会停在 -inf，不能正确
//   表示“点在矩形内且 t=0”。
// 【边界】四边都算在内（闭矩形），与 slab 的 inclusive 口径一致。
bool point_in_rect(float lx, float ly, float hw, float hh) noexcept {
    return lx >= -hw && lx <= hw && ly >= -hh && ly <= hh;
}

// 【单轴 slab】返回 false 表示该轴与线段不相交。
//   t0/t1 是输入输出参数：进入时是本轴外已累积的 [tmin, tmax]。
//   dir 为 0 时：起点在区间外 ⇒ 整条线段都不在；在内 ⇒ 该轴不限制 t。
//   dir 非 0 时：两个端点参数 a/b 排序后与 [tmin, tmax] 求交。
//   【为什么返回 bool 而不是就地改】调用方要能立即在第一个失败轴返回；
//   把“区间为空”的判定放在这里，调用点不会忘记检查。
bool slab_axis(float origin, float dir, float lo, float hi,
               float& tmin, float& tmax) noexcept {
    if (dir == 0.0f) {
        // 该轴方向不动：起点在区间外就永不相交；在内则区间不变。
        return origin >= lo && origin <= hi;
    }
    // 两个交点 t = (lo - origin)/dir 与 (hi - origin)/dir；
    // dir 为负时两者大小相反，用 min/max 排序即可。
    float a = (lo - origin) / dir;
    float b = (hi - origin) / dir;
    if (a > b) {
        std::swap(a, b);
    }
    tmin = std::max(tmin, a);
    tmax = std::min(tmax, b);
    return tmin <= tmax;
}
} // namespace

bool cast_occluder(const cast_query& q, const occluder& o,
                   float& t_hit) noexcept {
    // 1) depth 过滤：契约“只考虑 depth <= 查询 depth 的遮挡者”。
    if (o.depth > q.depth) {
        return false;
    }
    // 2) 非有限字段：不参与命中（避免 NaN 传播到 hit_x/hit_y）。
    //    这属于数据护栏，不是“非法参数”；cast 的非法参数在 Lua 层 L3。
    if (!std::isfinite(o.x) || !std::isfinite(o.y) ||
        !std::isfinite(o.w) || !std::isfinite(o.h) ||
        !std::isfinite(o.rot)) {
        return false;
    }
    if (!std::isfinite(q.from_x) || !std::isfinite(q.from_y) ||
        !std::isfinite(q.to_x) || !std::isfinite(q.to_y)) {
        return false;
    }
    // 3) 退化矩形：w/h 为 0 不覆盖任何面积；与渲染一致（顶点重合，
    //    覆盖度 0），cast 也返回“没挡住”。
    const float hw = std::fabs(o.w) * 0.5f;
    const float hh = std::fabs(o.h) * 0.5f;
    if (hw <= 0.0f || hh <= 0.0f) {
        return false;
    }

    // 4) 世界 → 局部：先平移到中心，再按 -rot 旋转。
    //    rot 是度、逆时针；渲染的顶点公式用 cos/sin 正方向，所以这里
    //    用同一对角度的相反方向（矩阵转置 = 逆旋转）。
    //    【为什么用 float】occluder 字段本身就是 float；全部在 float 下
    //    计算，和渲染顶点/遮蔽图的精度口径一致，不会出现 double 算出的
    //    “理论上命中、渲染却没覆盖”的偏差。
    const float rad = o.rot * 0.017453292519943295f; // π/180
    const float cs = std::cos(rad);
    const float sn = std::sin(rad);
    const auto to_local = [cs, sn, &o](float x, float y) {
        const float dx = x - o.x;
        const float dy = y - o.y;
        return std::pair<float, float>{dx * cs + dy * sn, -dx * sn + dy * cs};
    };
    const auto from_local = to_local(q.from_x, q.from_y);
    const auto to_local_to = to_local(q.to_x, q.to_y);
    const float ox = from_local.first;
    const float oy = from_local.second;
    const float dx = to_local_to.first - ox;
    const float dy = to_local_to.second - oy;

    // 5) 零长度线段：整条线段是一个点。
    //    契约的 from→to 可以是同一点（例如“当前位置到自身”的查询）；
    //    点在矩形内 ⇒ t=0 命中。
    //    【为什么不让 slab 处理】slab 对 dir=0 的区间是 (-inf, +inf)，
    //    两个轴都如此时 tmin 会停在 -inf；显式判点更清楚，也避免把
    //    “点在矩形内”误写成“没命中”。
    if (dx == 0.0f && dy == 0.0f) {
        if (!point_in_rect(ox, oy, hw, hh)) {
            return false;
        }
        t_hit = 0.0f;
        return true;
    }

    // 6) slab：两个轴求交，得到线段与矩形的参数区间。
    //    tmin/tmax 初始为 [0,1]，所以最后得到的 tmin 已经在线段范围内。
    //    任一轴返回 false（该轴不交或区间为空）⇒ 整条线段不交。
    float tmin = 0.0f;
    float tmax = 1.0f;
    if (!slab_axis(ox, dx, -hw, hw, tmin, tmax)) {
        return false;
    }
    if (!slab_axis(oy, dy, -hh, hh, tmin, tmax)) {
        return false;
    }
    // 区间与 [0,1] 已在 slab 初始化时求交；tmin 就是第一次进入的时刻。
    // 【为什么不是 tmax】from 在矩形内时 tmin 会是负数（由 slab 算出的
    //   进入时刻）；但初始化 tmin=0，所以“起点已在矩形内”自然得到 t=0。
    t_hit = tmin;
    return true;
}

void cast_pool(const cast_query& q, const occluder_pool& pool,
               cast_hit& hit) noexcept {
    // 【为什么用 for_each_live】池是固定容量数组；for_each_live 只访问
    //   存活条目，死条目的 generation/字段可能仍是旧值，不能参与查询。
    // 【为什么捕获 hit 引用】renderer 跨多个池查询时，hit 里保存的是
    //   当前全局最近；本池只负责“如果更近就覆盖”。
    pool.for_each_live([&hit, &q](const occluder& o) {
        float t = 0.0f;
        if (!cast_occluder(q, o, t)) {
            return;
        }
        // 最近：t 更小者胜；t 相同（容差内）取 depth 更小者（渲染里近者）。
        // 【为什么先比 t 再比 depth】线段上的先后是几何事实；depth 只在
        //   同一交点（重叠表面）时打破平局，不改变“先撞到谁”。
        const bool closer = !hit.blocked || t < hit.t - kTieEpsilon;
        const bool tie_nearer =
            hit.blocked && std::fabs(t - hit.t) <= kTieEpsilon &&
            o.depth < hit.depth;
        if (!closer && !tie_nearer) {
            return;
        }
        hit.blocked = true;
        hit.t = t;
        hit.depth = o.depth;
        hit.transmission = o.transmission;
        hit.hit_x = q.from_x + t * (q.to_x - q.from_x);
        hit.hit_y = q.from_y + t * (q.to_y - q.from_y);
    });
}

} // namespace wag::light
