-- =============================================================================
--  Luminosa/Lumi/Lucis/style.lua
--
--  预设风格：**只产出定义表**，不直接 spawn / submit（C-006）。
--
--  【它是什么】
--    风格是“一组字段默认值 + 名字”，不是引擎概念。引擎只认识
--    `kind / x / y / radius / width / color / intensity / layer / reach /
--    depth / angle / spread / softness / falloff / gobo / params`；
--    风格只负责把常见组合写成表，作者拿到后可以继续改。
--
--  【为什么只返回表】
--    C-006 明确 `style` 不直接 `spawn` / `submit`。返回表之后：
--      · 手写定义与 `style(...)` 输出是同一种形状；
--      · 编辑器输出也能直接走 `spawn_all`；
--      · 不需要第二套解析路径。
--
--  【为什么是浅拷贝】
--    返回表必须能被作者随意改，不能污染预设本身。`params` 是数组，
--    也复制一份，避免改 `def.params[1]` 改到共享常量。
--
--  【为什么预设里写全必填字段】
--    引擎 `spawn` 的必填集是 kind / x / y / radius|width / color /
--    intensity / layer / reach / depth。预设若缺这些，作者每次都要补，
--    反而失去“预设”的意义；而且预检会先失败，与“拿到就能用”矛盾。
-- =============================================================================

local M = {}

-- 预设表：每个条目是一张纯数据表；只写风格相关的字段。
--
-- 【为什么不加 `name` 字段】名字是 `style(name)` 的入参，不是引擎字段；
--   把 `name` 写进定义表会让它进入 `spawn`，而引擎不认识它（忽略），
--   但导出给编辑器时会出现一个引擎无关字段 —— 不是我们想要的形状。
-- 【为什么值都是数字/字符串】纯数据；`copy` 才能安全地深拷贝，
--   预检的 `pure` 也才能通过。
-- 【为什么不在这里写 gobo / params】它们是资源与自定义参数，不是“风格”；
--   风格只定默认外观，资源句柄应由作者按项目给（或由编辑器占位符给）。
-- 【颜色为什么是 0xAARRGGBB】与引擎字段同格式；A 通道引擎只用于
--   透明度语义（当前光 shader 不解释），但保持与容器 rgba 同形。
-- 【depth 为什么是 128】0..255 的中间值；比 0/255 更不容易与极端值混淆，
--   也让“未显式给 depth 时”有一个明确的中性值。
local PRESETS = {
    -- 火把：暖色、较小半径、软边。
    torch = {
        kind = "point",
        x = 0.0,
        y = 0.0,
        radius = 220.0,
        color = 0xFFFFC080,
        intensity = 1.0,
        layer = 0,
        reach = "below",
        depth = 128,
        softness = 2.0,
        falloff = 1.0,
    },
    -- 月光：冷色、较大半径、很柔。
    moon = {
        kind = "point",
        x = 0.0,
        y = 0.0,
        radius = 600.0,
        color = 0xFFB0C8FF,
        intensity = 0.6,
        layer = 0,
        reach = "below",
        depth = 128,
        softness = 4.0,
        falloff = 1.0,
    },
    -- 聚光：锥形、默认朝 +x（angle=0）。
    -- 【为什么默认朝 +x】引擎角度约定：逆时针为正、0° = +x；与
    --   `angle` 字段的文档一致。作者要别的方向就覆盖 angle。
    spot = {
        kind = "cone",
        x = 0.0,
        y = 0.0,
        radius = 320.0,
        color = 0xFFFFFFFF,
        intensity = 1.0,
        layer = 0,
        reach = "below",
        depth = 128,
        angle = 0.0,
        spread = 30.0,
        softness = 2.0,
        falloff = 1.0,
    },
    -- 黑光：负强度、减法效果由合成 shader 决定。
    black = {
        kind = "point",
        x = 0.0,
        y = 0.0,
        radius = 260.0,
        color = 0xFF000000,
        intensity = -1.0,
        layer = 0,
        reach = "below",
        depth = 128,
        softness = 2.0,
        falloff = 1.0,
    },
}

-- 深拷贝一张定义表（只处理纯数据）。
--
-- 【为什么不用浅拷贝】`params` 是数组；浅拷贝会让两个调用者共享同一个
--   数组。作者改一个 `params[1]` 会悄悄改到别的光（以及下一次 `style`）。
-- 【不处理元表】预设与覆盖都应是纯数据；带元表的表在 `spawn_all` 预检
--   时会被拒绝，这里不必替它保留。
local function copy(t)
    if type(t) ~= "table" then
        return t
    end
    local out = {}
    for k, v in pairs(t) do
        out[k] = copy(v)
    end
    return out
end

-- 名字清单（排序后返回，便于测试与工具枚举）。
--
-- 【为什么排序】表遍历顺序不稳定；清单若用于 UI 或导出，顺序稳定才
--   能 diff。排序只影响展示，不影响 `get` 的查找。
-- 【为什么每次新建表】调用方可能改返回的表；返回内部表的引用会让
--   预设被外部改坏（与 `get` 的深拷贝同一个理由）。
function M.names()
    local names = {}
    for name in pairs(PRESETS) do
        names[#names + 1] = name
    end
    table.sort(names)
    return names
end

-- 取一张风格定义表；`overrides` 里的字段覆盖预设。
--
-- @param name      预设名
-- @param overrides 可选，纯数据表
-- @return 新的定义表（深拷贝 + 覆盖）
--
-- 【为什么覆盖用 pairs】作者可以只改 `x` / `color` 这类字段；未出现的
--   字段保持预设值。这是“覆盖”而不是“整体替换”，与 `write` 的部分更新
--   同形，作者不必每次写全。
-- 【未知名字为什么 L3】与引擎的枚举字段同规：拼错名字当场报错，不静默
--   回退到默认预设（那会变成第二条隐式路径）。
function M.get(name, overrides)
    local base = PRESETS[name]
    if base == nil then
        wag.fail {
            level = wag.log.level.raise,
            where = "Lumi.Lucis.style 的 name",
            got = tostring(name),
            want = "torch / moon / spot / black",
        }
    end
    local out = copy(base)
    if overrides ~= nil then
        if type(overrides) ~= "table" then
            wag.fail {
                level = wag.log.level.raise,
                where = "Lumi.Lucis.style 的 overrides",
                got = type(overrides),
                want = "一个纯数据表",
            }
        end
        for k, v in pairs(overrides) do
            out[k] = copy(v)
        end
    end
    return out
end

return M
