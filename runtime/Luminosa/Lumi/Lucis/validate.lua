-- =============================================================================
--  Luminosa/Lumi/Lucis/validate.lua
--
--  光照定义的纯数据校验（C-006 的预检半边）。
--
--  【它是什么】
--    `spawn_all` 要在真正 `wag.light.spawn` 之前把整批定义检查完；
--    任何一条不合法都必须整批拒绝，不能留下“前几条已创建”的半成品。
--    本文件只放校验，不做创建、不做提交、不认识风格。
--
--  【为什么用 Lua 复刻引擎校验】
--    引擎的 `wag.light.spawn` 是单条、失败即 L3；库层要整批原子，
--    只能先预检。预检规则与 `src/script/primitives.cpp` 的 `l_light_read`
--    一一对应：必填集、类型、枚举、范围、有限值、gobo 句柄、params 长度。
--    这里**不新增**引擎没有的字段语义；引擎忽略的未知字段，这里也忽略。
--
--  【错误等级】
--    全部走 `wag.fail { level = raise }`（L3）：有落点时抛回脚本，
--    由 pcall 接住；与引擎侧边界校验同一级别。
-- =============================================================================

local M = {}

-- -----------------------------------------------------------------------------
--  常量：全部与引擎侧同源
-- -----------------------------------------------------------------------------
--
-- 【为什么这些数写在这里】它们是 `src/script/primitives.cpp` 与
--   `src/light/light.hpp` 里的值；库层预检要复刻同一套边界，否则
--   “预检通过、引擎仍报错”或反过来“预检拒绝、引擎本来接受”都会出现。
--   它们不是可配置项，也不应成为第二套“容量来源”：真正的容量查询
--   走 `stats().pool_free` / `stats().pool_cap`，这里只是字段值域。

-- float 能表示的最大有限值。引擎把 double 转 float 后还会再查一次有限性
-- （见 l_light_bad_field），所以预检也要拦“double 有限但转 float 溢出”的值。
local F32_MAX = 3.4028234663852886e38

-- layer 的合法范围：引擎用 int64 存 layer，转之前检查 double 落在
-- [-2^63, 2^63) 内（见 l_light_read 的 layer 分支）。
local INT64_MIN = -9223372036854775808.0
local INT64_MAX = 9223372036854775808.0

-- 精确句柄上限：Lua number 能精确表示的最大整数（2^53 - 1）。
local EXACT_HANDLE_MAX = 9007199254740991.0

-- 统一报错入口（与 Lumi.Basic.text / node 的 fail 同形）。
--
-- 【为什么用 wag.fail 而不是 error()】`wag.fail` 走引擎的报错通道：
--   它把 where/got/want 写进日志与 errors.jsonl，并且能按 level 映射到
--   L1–L4。`error()` 只是一条 Lua 字符串，不带这些字段。
-- 注意：`wag.fail` 的 level 默认是 L2（只记不抛），这里必须显式 raise。
function M.raise(where, got, want)
    wag.fail {
        level = wag.log.level.raise,
        where = where,
        got = tostring(got),
        want = tostring(want),
    }
end

-- 有限实数：排除 NaN、±Inf 与非数字。
-- 【为什么不用 type(v) == "number" 就够】Lua 的 number 包含 NaN/Inf；
--   引擎的 `read_light_num` 与 `l_light_bad_field` 都按有限性拒绝，
--   库层预检必须在同一处拒绝，否则会在引擎侧才失败。
function M.finite(v)
    return type(v) == "number" and v == v and
           v ~= math.huge and v ~= -math.huge
end

-- 能安全存进 float 的有限实数。
-- 【为什么比 finite 更严】引擎字段是 float：`1e300` 是有限 double，
--   但转 float 后变成 Inf（`l_light_bad_field` 会报字段非有限）。
function M.f32(v)
    return M.finite(v) and v >= -F32_MAX and v <= F32_MAX
end

-- 精确的非负整数句柄（与引擎 exact_handle 同口径）。
-- 【为什么要查 floor】LuaJIT 的 number 是 double；`1.5` 能过 type 检查，
--   却不是句柄。引擎用 `exact_handle` 拦它，库层同样要拦。
function M.handle(v)
    return type(v) == "number" and M.finite(v) and v >= 0.0 and
           v <= EXACT_HANDLE_MAX and math.floor(v) == v
end

-- 读一个连续数组：只允许 1..n 的整数键，且没有空洞。
--
-- 【为什么不用 `#t`】Lua 5.1 对带空洞的表，`#` 的结果未定义；
--   直接用它会让“整批预检”在坏输入上漏检。
-- 【为什么先扫键再扫空洞】先找出最大下标 n，再检查 1..n 是否齐全；
--   两遍都是 O(n)，但能把“非数组键”“空洞”报成两条不同的话，
--   作者一眼知道是键写错还是漏项。
-- 【为什么拒绝带元表】元表可以让 `__index` 凭空造出元素，`pairs` 看不见；
--   那会让“预检看到的内容”与“spawn 看到的内容”不是同一份数据。
function M.array_len(t, where)
    if type(t) ~= "table" then
        M.raise(where, type(t), "一个数组表")
    end
    if getmetatable(t) ~= nil then
        M.raise(where, "带元表的表", "纯数据数组")
    end
    local n = 0
    for k in pairs(t) do
        if type(k) ~= "number" or k < 1 or math.floor(k) ~= k then
            M.raise(where, "非数组键 " .. tostring(k), "只含 1..n 的数组")
        end
        if k > n then
            n = k
        end
    end
    for i = 1, n do
        if t[i] == nil then
            M.raise(where, "数组有空洞（缺第 " .. i .. " 项）", "连续数组")
        end
    end
    return n
end

-- 纯数据表：不含函数 / 线程 / 用户数据，也不带元表。
--
-- 【为什么检查元表】“带方法的对象”通常靠元表实现；C-006 明确不接受。
-- 【为什么递归】`params` 是嵌套数组，里面的元素也必须是数字；递归能挡住
--   “params 里塞函数”这种绕开顶层检查的写法。深度上限只是防环。
-- 【为什么连键也查】数组必须从 1 开始；字符串键才是字段名。布尔键 /
--   表键会让 `spawn` 的字段读取与预检的遍历不一致。
-- 【为什么用户数据也拒】图片句柄是数字，不是 userdata；userdata 只能来自
--   宿主或 FFI，而 FFI 已被 harden 封死。拒绝它是防御性的。
function M.pure(t, where, depth)
    depth = depth or 0
    if type(t) ~= "table" then
        M.raise(where, type(t), "纯数据表")
    end
    if getmetatable(t) ~= nil then
        M.raise(where, "带元表的表", "纯数据表")
    end
    if depth > 4 then
        M.raise(where, "嵌套层数过深", "纯数据表（嵌套不超过 4 层）")
    end
    for k, v in pairs(t) do
        local tk = type(k)
        if tk ~= "string" and tk ~= "number" then
            M.raise(where, "键类型 " .. tk, "字符串或数字键")
        end
        local tv = type(v)
        if tv == "function" or tv == "thread" or tv == "userdata" then
            M.raise(where, "字段 " .. tostring(k) .. " 是 " .. tv,
                    "纯数据（不含函数/线程/用户数据）")
        end
        if tv == "table" then
            M.pure(v, where .. "." .. tostring(k), depth + 1)
        end
    end
end

-- 必填数值字段：存在、有限、落在指定范围。
--
-- 【参数】as_f32 区分“引擎字段是 float”与“引擎字段按 double 读后再收窄”
--   （color / depth / layer 走后者）。范围上下界传 nil 表示不限。
local function need_num(def, name, where, min_v, max_v, as_f32)
    local v = def[name]
    if v == nil then
        M.raise(where, "缺少字段 " .. name, "必填数字 " .. name)
    end
    if as_f32 then
        if not M.f32(v) then
            M.raise(where, name .. "=" .. tostring(v), "有限 float 范围内的数字")
        end
    elseif not M.finite(v) then
        M.raise(where, name .. "=" .. tostring(v), "有限实数")
    end
    if (min_v ~= nil and v < min_v) or (max_v ~= nil and v > max_v) then
        M.raise(where, name .. "=" .. tostring(v),
                tostring(min_v) .. ".." .. tostring(max_v))
    end
end

-- 可选数值字段：缺省跳过；出现则必须是有限 float。
-- 【为什么不在这里补默认值】默认值（softness=2 / falloff=1）是引擎的；
--   库层若也写一份，将来引擎改默认就会分叉。预检只检查“给了就合法”。
local function opt_num(def, name, where)
    local v = def[name]
    if v == nil then
        return
    end
    if not M.f32(v) then
        M.raise(where, name .. "=" .. tostring(v), "有限 float 范围内的数字")
    end
end

-- 校验一条光定义（与引擎 spawn 的必填集一致）。
--
-- 【顺序】先纯数据、再枚举/必填、再范围、最后 gobo/params。
--   这个顺序与 `l_light_read` 一致，报错位置才和引擎单条 spawn 对得上。
-- 【不检查的字段】引擎不认识的字段这里也不检查；库层不替引擎加语义。
--   （例如 `label` / `id` 这类编辑器字段，引擎忽略，预检也忽略。）
function M.light(def, where)
    if type(def) ~= "table" then
        M.raise(where, type(def), "一条光定义表")
    end
    M.pure(def, where)

    -- kind：必填枚举。
    -- 【为什么不用表查】枚举只有四个值，逐项比较读起来更直接；
    --   报错时也能把允许值原样写出来（"point / cone / beam / quad"）。
    local kind = def.kind
    if type(kind) ~= "string" then
        M.raise(where, "kind=" .. tostring(kind),
                "point / cone / beam / quad")
    end
    if kind ~= "point" and kind ~= "cone" and kind ~= "beam" and kind ~= "quad" then
        M.raise(where, "kind=" .. kind, "point / cone / beam / quad")
    end

    -- 位置与必填数值：x / y / color / intensity / layer / depth。
    -- 【color 为什么按 double 查】它是 u32 的位模式（0xAARRGGBB），
    --   引擎按 double 读入后检查 0..2^32-1，再转 uint32；这里同口径。
    -- 【depth 同理】0..255 的 u8；引擎读 double 后检查范围再转 uint8。
    need_num(def, "x", where, nil, nil, true)
    need_num(def, "y", where, nil, nil, true)
    need_num(def, "color", where, 0.0, 4294967295.0, false)
    need_num(def, "intensity", where, nil, nil, true)
    need_num(def, "layer", where, INT64_MIN, INT64_MAX, false)
    if def.layer >= INT64_MAX then
        -- 引擎的判据是 `v >= 2^63` 拒绝；上界是开区间。
        M.raise(where, "layer=" .. tostring(def.layer), "int64 范围内的数")
    end
    need_num(def, "depth", where, 0.0, 255.0, false)

    -- radius / width：至少给一个；给了就必须是有限 float。
    -- 【为什么不要求只能给一个】引擎的判据是“至少一个”，两个都给时
    --   两个都会写入；光 shader 怎么解释由 shader 决定（引擎不解释）。
    --   库层不替引擎加“二选一”的限制。
    local has_radius = def.radius ~= nil
    local has_width = def.width ~= nil
    if not has_radius and not has_width then
        M.raise(where, "radius 与 width 都缺失",
                "至少给一个（世界单位）")
    end
    opt_num(def, "radius", where)
    opt_num(def, "width", where)

    -- reach：必填枚举。
    -- 【为什么和 kind 一样逐项比较】报错文本要带允许值；两个枚举
    --   用同一种写法，读者不用猜。
    local reach = def.reach
    if type(reach) ~= "string" then
        M.raise(where, "reach=" .. tostring(reach), "below / self_only")
    end
    if reach ~= "below" and reach ~= "self_only" then
        M.raise(where, "reach=" .. reach, "below / self_only")
    end

    -- angle / spread / softness / falloff：可选，出现则有限 float。
    -- 【为什么不校验语义】angle/spread 的单位与方向、softness/falloff 的
    --   衰减曲线都由光 shader 解释；引擎只检查“是有限 float”，库层同样
    --   只做这一层。库层若替 shader 判“spread 必须小于 360”就是加了语义。
    opt_num(def, "angle", where)
    opt_num(def, "spread", where)
    opt_num(def, "softness", where)
    opt_num(def, "falloff", where)

    -- gobo：0 或仍有效的图片句柄（C-016）。
    -- 【为什么用 wag.image.size 判有效】它是查询语义：失效返回 nil、不抛；
    --   库层预检只要“仍有效”这个事实。真正的资源失效仍由引擎在 commit
    --   时 L3（C-016），这里只是提前挡明显无效的句柄。
    local gobo = def.gobo
    if gobo ~= nil then
        if not M.handle(gobo) then
            M.raise(where, "gobo=" .. tostring(gobo),
                    "0 或一个有效图片句柄")
        end
        if gobo ~= 0 and wag.image.size(gobo) == nil then
            M.raise(where, "gobo 句柄无效", "0 或一个仍有效的图片句柄")
        end
    end

    -- params：最多 8 个有限 float（C-017）。
    -- 【为什么上限是 8】引擎实例属性是 a_params0/1 两个 vec4；
    --   超过 8 个没有地方送。这是引擎结构决定的，不是库层偏好。
    -- 【为什么缺失项不补 0】预检只检查；补 0 由引擎 spawn 做
    --   （缺省全 0 是引擎的默认值，库层不复制一份）。
    local params = def.params
    if params ~= nil then
        local n = M.array_len(params, where .. ".params")
        if n > 8 then
            M.raise(where, "params 有 " .. n .. " 项", "最多 8 个有限数")
        end
        for i = 1, n do
            if not M.f32(params[i]) then
                M.raise(where, "params[" .. i .. "]=" .. tostring(params[i]),
                        "有限 float 范围内的数字")
            end
        end
    end
end

return M
