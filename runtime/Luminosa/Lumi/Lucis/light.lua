-- =============================================================================
--  Luminosa/Lumi/Lucis/light.lua
--
--  光照库的数据面（C-006）：批量创建 / 批量提交 / 风格 / 按带 commit 便利。
--
--  【它是什么】
--    引擎 `wag.light.*` 是单条原语：`spawn{...}` 一次一条、`submit{handles}`
--    一次一批句柄。本文件只做**库层便利**：
--      · spawn_all(list)  -> 句柄数组（整批原子）
--      · submit_all(handles) -> 转发引擎 submit（不拆分）
--      · style(name, overrides) -> 纯数据定义表（不 spawn / 不 submit）
--      · auto_commit(band_id) -> 只做按带 commit 的便利
--
--  【它不做什么】
--    · 不提供 `apply(list)`（C-006 已退役：每帧 spawn 的泄漏源）；
--    · 不提供 `clear` / 批量 kill（V1 不做）；
--    · 不做稳定 id / upsert（句柄是运行时唯一身份）；
--    · 不读编辑器文件（编辑器输出与手写定义是同一种纯数据表）。
--
--  【为什么整批原子在库层做】
--    引擎的 spawn 是单条；若库层直接循环，前几条成功、后面失败会留下
--    半成品。C-006 要求“整批拒绝”，所以先预检：容量（stats().pool_free）、
--    逐条字段（validate.light）、必填项；全部通过后才逐条 spawn。
--    预检后到 spawn 之间不调用任何可能触发其他 spawn/kill 的钩子。
--
--  【错误等级】
--    全部 L3（`wag.fail { level = raise }`），与引擎边界校验同级；
--    有落点时可被 pcall 接住，池状态不变。
-- =============================================================================

local validate = require("Lumi.Lucis.validate")
local style_mod = require("Lumi.Lucis.style")

local M = {}

-- 统一 L3 报错（与 validate.raise 同形）。
local function fail3(where, got, want)
    validate.raise(where, got, want)
end

-- 取数组长度；只接受连续数组（复用 validate 的判据）。
local function array_len(t, where)
    return validate.array_len(t, where)
end

--- 批量创建光：整批原子。
--- @param list table 光定义表的数组（纯数据，字段名 = 引擎 spawn 参数名）
--- @return table 句柄数组（与输入同序）
--
--- 【为什么空表也走一遍】空批不创建任何东西，是合法的 no-op；
---   但 `list` 本身仍必须是连续数组（非表 / 带空洞 ⇒ L3）。
function M.spawn_all(list)
    local n = array_len(list, "Lumi.Lucis.light.spawn_all 的 list")

    -- ① 逐条校验字段（纯数据 + 必填 + 枚举 + 范围 + 有限值 + gobo/params）。
    for i = 1, n do
        validate.light(list[i], "Lumi.Lucis.light.spawn_all[" .. i .. "]")
    end

    -- ② 容量预检：用引擎只读的 pool_free，不写死 32767。
    -- 【为什么取当前值】`stats()` 是当前时刻的池占用；预检后立即 spawn。
    if n > 0 then
        local s = wag.light.stats()
        local free = s.pool_free
        if type(free) ~= "number" then
            fail3("Lumi.Lucis.light.spawn_all 的池剩余容量",
                  "stats().pool_free 缺失", "引擎提供 pool_free 查询")
        end
        if n > free then
            fail3("Lumi.Lucis.light.spawn_all 的批大小",
                  "需要 " .. n .. " 个槽位，剩余 " .. tostring(free),
                  "整批不超过当前 pool_free")
        end
    end

    -- ③ 逐条创建。预检已通过，这里按输入顺序立即 spawn，中间不触发钩子。
    local handles = {}
    for i = 1, n do
        handles[i] = wag.light.spawn(list[i])
    end
    return handles
end

--- 批量提交：只转发引擎的 submit 数组入口，不拆分、不重试。
--- @param handles table 句柄数组
--
--- 【为什么不在这里做逐项校验】引擎的 `submit` 已经是整批原子：
---   无效 / 重复 / 超 4096 都整批拒绝。库层再查一遍只会多一条路径，
---   而两条路径迟早会不一致（判据见 C-003）。
function M.submit_all(handles)
    -- 只做“是不是表”的边界检查；句柄有效性与原子性由引擎保证。
    if type(handles) ~= "table" then
        fail3("Lumi.Lucis.light.submit_all 的 handles", type(handles),
              "一个句柄数组")
    end
    wag.light.submit(handles)
end

--- 取预设风格定义表（纯数据；不 spawn / 不 submit）。
--- @param name      string 预设名
--- @param overrides table|nil 覆盖字段
--- @return table 定义表
function M.style(name, overrides)
    return style_mod.get(name, overrides)
end

--- 风格名清单。
function M.styles()
    return style_mod.names()
end

--- 按带 commit 的便利：只调用引擎的 `wag.light.commit`。
--- @param band_id string 已声明的带 id
function M.auto_commit(band_id)
    if type(band_id) ~= "string" then
        fail3("Lumi.Lucis.light.auto_commit 的 band_id", type(band_id),
              "一个带 id 字符串")
    end
    wag.light.commit(band_id)
end

-- 自注册（与 Lumi.Basic.* 同一约定）。
lumi = lumi or {}
lumi.light = M

return M
