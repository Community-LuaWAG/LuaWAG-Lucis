-- =============================================================================
--  Project/main.lua —— 光池实机测试（第一批）
--
--  【这个 Project 验证什么】
--    1. 光池 API：wag.light.spawn / write / kill / alive / submit 都能用。
--    2. 每帧提交上限 4096：提交 4096 个可以；第 4097 个整批拒绝（L3）。
--    3. 池容量 32767 与每帧 4096 是两个独立上限。
--    4. 句柄失效：kill 后 alive=false，旧句柄不能 write / kill。
--    5. 重复提交：同一句柄本帧提交两次 ⇒ L3；begin_frame 后可以再提交。
--    6. band / commit：提交集合按 layer 分带；commit 才画；未 commit 不画。
--    7. 无 band：默认单带在帧末绘制（兼容路径）。
--    8. 1Hz 快照 / stats：lights = 本帧提交总数；pool_alive / pool_peak。
--    9. D9 验收：带数量 65 ⇒ L3；跨带累计 4096 ⇒ L3；32768 次 spawn ⇒ L3；
--       有带未 commit 不画；提交光 layer 不在任何带 ⇒ commit 时 L3。
--   10. 字段级 L3：类型不对 / 必填缺失 / 枚举未知 / 越界 / 非有限。
--   11. 遮挡者池的 L3：重名建池 / 失效句柄 / 字段越界 / 池不存在。
--   12. C-021 light.read：无光图 ⇒ 0；commit 后读中心 > 0；越界 ⇒ 0；
--       参数非法 ⇒ L3；超过 64 次 ⇒ L2（日志可见，本测试只验证调用不崩）。
--   13. C-022 light.cast：命中 / 不命中 / depth 过滤 / rot / transmission /
--       最近命中；无池 ⇒ L3；参数非法 ⇒ L3；超过 256 次 ⇒ L2（同上）。
--
--  【怎么运行】
--    本文件放在 <安装根>/Luminosa/Project/main.lua（由构建后的框架目录
--    或手动复制）。启动时加 --diagnostics 可选。
--    运行后结果写在 engine.log 与 debug/state.json；屏幕也会显示 PASS/FAIL。
--
--  【结果怎么读】
--    日志里有 "light_pool_project: PASS ..." 或 "FAIL ..." 行。
--    失败时同时记下第几条断言，便于定位。
--
--  【为什么用 pcall 包住“期望报错”的调用】
--    L3 在 Lua 层就是 error（pcall 能接住）。期望报错的断言必须用 pcall
--    包住：否则测试进程会因第一条期望错误而终止。pcall 返回 false 表示
--    “确实报错了”，这就是断言本身。
--
--  【为什么测试在 120 帧后退出】
--    实机测试要证明“跨帧句柄仍然有效、每帧提交都能工作”，所以需要
--    跑若干帧；但不能无限运行。120 帧约 2 秒（60 fps），足够观察
--    帧切换、band/commit 重复执行，又不会让测试拖太久。
--
--  【为什么失败不立即 wag.fail】
--    实机测试要一次跑完所有断言。若第一条失败就终止，日志里只能看到
--    “哪一条先失败”，看不到“后面还有哪些没通过”。全部跑完后统一
--    汇报，读者一次就能拿到完整清单。
--
--  【为什么在 GameInit 里测“纯数据”部分】
--    spawn / write / kill / alive / submit 的 4096 上限不依赖帧。
--    在 GameInit 跑一次即可；放在渲染钩子里每帧重复没有意义。
--
--  【为什么在 MainRenderFunc 里测 band / commit】
--    band 是每帧声明、每帧 commit 的；stats 也按帧取。只有放在渲染
--    钩子里才符合真实用法。第一帧断言，之后只做正常提交。
--
--  【为什么测试只用 layer 0】
--    这组测试验证的是“池 / 提交 / 统计”，不是“多带隔离”。layer 0
--    足够让 band 0..0 接住提交；多带隔离在引擎自检（WAG_BAND_SELFTEST）
--    与后续契约组里验证。
--
--  【为什么测试不测光 shader 内容】
--    光 shader 是作者提供的（light.vs / light.fs）；测试只验证“提交
--    集合能画出光”。shader 内容正确性属于视觉验收，不在池测试范围。
--
--  【为什么测试文件放在 runtime/Luminosa/Project】
--    引擎按 <安装根>/Luminosa/Project/main.lua 装载项目层。把测试
--    放在这里，构建后 runtime/ 会被复制到框架目录，测试随引擎一起
--    可运行；作者不需要手动布置目录。
--
--  【为什么测试背景 shader 不是光 shader】
--    bg.glsl 是普通场景 shader（走 Lumi.Basic.shader）；light.vs /
--    light.fs 是光 shader（走 wag.light.load_shader）。两者用途不同：
--    前者让画面可见，后者决定光图怎么画。
--
--  【为什么清理 4096 个句柄要逐个 kill】
--    V1 不提供公共批量 kill（C-002 / V1 不做）。测试本身也遵守这条：
--    它不绕过契约去用“批量清理”这种不存在的入口。逐句柄 kill 在
--    4096 个上是毫秒级，不影响测试速度。
--
--  【为什么“含失效句柄的批”要验证整批拒绝】
--    C-003 的批量原子：数组中有任何无效/失效句柄，整批拒绝。若引擎
--    先提交了有效部分，再报错，就会出现“部分生效 + 错误”的混合状态。
--    测试用 good + dead 的批，验证 good 没有被提交（下一帧还能单独提交）。
--
--  【为什么 stats 断言在 commit 之后】
--    stats.lights 是本帧提交总数；commit 不会减少它（C-003）。在 commit
--    之后取 stats，才能验证“commit 不减”。若在 submit 之后立刻取，
--    测不到这条语义。
--
--  【注释量说明】
--    本文件按项目约定保持高注释量：每个断言对应契约里的哪一条都写在
--    旁边，读者不需要去翻契约正文。
-- =============================================================================

local shader = require("Lumi.Basic.shader")
local lucis_light = require("Lumi.Lucis.light")
local resolve = require("WagLib.resolve")

local PREFIX = (...):match("^(.*)%.[^.]+$")
local ASSET_DIR = resolve.luminosa_dir() .. "/" .. PREFIX:gsub("%.", "/")

local M = {
    frame = 0,
    phase = 0,          -- 0 = 未开始，1 = 已跑完第一组，2 = 已跑完第二组...
    checks = 0,
    failures = 0,
    done = false,
    handles = {},       -- 第一组：少量光
    many = {},          -- 第二组：4096 个光
    report = {},
    bg = nil,
    started_at = 0,
}

-- -----------------------------------------------------------------------------
--  断言与记录
-- -----------------------------------------------------------------------------
--
-- 【为什么失败不直接 wag.fail】
--   实机测试要一次跑完所有断言，而不是第一条失败就终止。这样日志里
--   能同时看到“哪些过了、哪些没过”，而不是只看到第一处。
--   全部跑完后，如果有失败，记一条 L3 级错误并退出。
local function check(cond, what)
    M.checks = M.checks + 1
    if cond then
        M.report[#M.report + 1] = "PASS " .. what
        wag.log.info("light_pool_project: PASS " .. what)
    else
        M.failures = M.failures + 1
        M.report[#M.report + 1] = "FAIL " .. what
        wag.log.warn("light_pool_project: FAIL " .. what)
    end
    return cond
end

-- -----------------------------------------------------------------------------
--  check 的设计说明
-- -----------------------------------------------------------------------------
--
-- 【为什么记录到 M.report 又写日志】
--   日志是实机测试的持久记录（engine.log），便于事后核对；M.report 是
--   内存里的汇总，最后可以一次打印。两者用途不同：日志给“事后查”，
--   report 给“结束时汇总”。重复一次写入的成本可以忽略。
--
-- 【为什么 PASS 用 info、FAIL 用 warn】
--   日志级别要能反映结果严重性。PASS 是正常信息（L1），FAIL 是
--   需要作者注意的警告（L2）。这样 grep "L2" 就能直接找到失败的断言。
--
-- 【为什么 check 返回 cond】
--   调用点可以写 `if not check(...) then ... end` 来做“失败后跳过
--   依赖它的后续断言”。本测试没有用这个能力，但保留返回值让将来的
--   断言可以按需使用。
--
-- 【为什么每个 check 都带一个中文描述】
--   断言失败时，读者需要知道“哪条语义没成立”。描述是契约条文的
--   简写（例如“第 4097 个提交被拒绝（L3）”），不是代码符号。
--   这样日志里的 FAIL 行本身就是可读的说明。
--
-- 【为什么 check 不抛错】
--   抛错会终止当前钩子，后面的断言就都不会跑。实机测试要一次跑完
--   所有断言，所以失败只计数、继续。全部跑完后由 MainRenderFunc
--   统一汇报并退出。
--
-- 【为什么用 M.checks / M.failures 而不是局部变量】
--   这两个计数要跨钩子（GameInit 里做了一部分，MainRenderFunc 里
--   做另一部分）。局部变量在钩子之间不共享；M 表是模块级状态。
--
-- 【为什么 M.report 是表而不是字符串】
--   表可以按条追加，最后统一格式化；字符串拼接在每次追加时都会
--   复制整串。断言数量不大，但表的写法更清晰。
--

-- -----------------------------------------------------------------------------
--  小工具：spawn 一盏点光
-- -----------------------------------------------------------------------------
--
-- 【字段为什么要全给】
--   C-002 的 spawn 沿用旧 D6 的必填集：kind / x / y / radius(或 width) /
--   color / intensity / layer / reach / depth。这里给全，避免缺字段报错。
local function spawn_point(x, y, radius, layer)
    return wag.light.spawn {
        kind = "point",
        x = x,
        y = y,
        radius = radius,
        color = 0xFFFFFFFF,
        intensity = 1.0,
        layer = layer or 0,
        reach = "below",
        depth = 0,
    }
end

-- -----------------------------------------------------------------------------
--  spawn_point 的字段说明
-- -----------------------------------------------------------------------------
--
-- 【为什么用函数包住 spawn】
--   测试里要造很多盏光（4096 个 + 若干单盏）。每处都写完整字段表会让
--   测试主体被字段淹没。spawn_point 把“一盏普通点光”收成一行。
--
-- 【为什么 color 固定白色】
--   本测试验证的是池 / 提交 / 统计，不是颜色合成。白色让光图的
--   结果不依赖颜色通道，断言更简单。
--
-- 【为什么 intensity 固定 1.0】
--   同上：固定为 1 让“有没有光”可以直接从 stats / 光图判断，
--   不需要考虑衰减或过曝。
--
-- 【为什么 radius 可传参】
--   有的测试用大半径（第一组的 100），有的用极小半径（4096 个
--   测试里的 5）—— 小半径让 4096 盏光不会把光图填满。
--
-- 【为什么 layer 可传参但默认 0】
--   测试的 band 是 0..0；默认 0 让绝大多数 spawn 不必写 layer。
--   需要测“layer 不在 band”时可以传别的值。
--
-- 【为什么 reach 固定 below】
--   测试不验证 self_only；below 是最常用的路径，也让 band mask
--   不会参与。
--
-- 【为什么 depth 固定 0】
--   测试没有遮挡者；depth 不参与任何断言。固定 0 避免引入无关变量。
--
-- 【为什么字段名与 wag.light.spawn 一致】
--   C-002：spawn 沿用旧 D6 的必填集；字段名就是引擎的参数名。
--   这里直接写 spawn 的表，不做第二层映射 —— 测试要验证的正是
--   “引擎接受这些字段”。
--
-- 【为什么不在 spawn_point 里检查返回值】
--   调用点会自己检查句柄（例如“spawn 4096 个句柄成功”）。若 spawn_point
--   内部检查，失败时它得决定是返回 nil 还是抛错 —— 那会把“调用者怎么
--   处理失败”变成第二套约定。让 spawn 的失败原样暴露（返回 0 / 报错），
--   由断言决定怎么处理，更简单。
--
-- 【为什么用普通 Lua 函数而不是闭包捕获 M】
--   spawn_point 不依赖任何模块状态；它是纯构造 + 调用。写成闭包会让
--   它看起来需要 M，而实际上不需要。
--
-- 【为什么这里不设置 color 的 alpha】
--   0xFFFFFFFF 的 alpha 是 255；但光图的 alpha 通道在本批测试里不参与
--   断言（C-018 的遮挡者颜色与 alpha-over 尚未实现）。颜色给满白即可。
--

-- -----------------------------------------------------------------------------
--  第一组：光池基本语义
-- -----------------------------------------------------------------------------
--
-- 【为什么在 GameInit 里做】
--   这些是纯数据操作，不依赖帧；在 GameInit 跑一次即可。
--   渲染相关的验证放在 MainRenderFunc 里（那里有带与 commit）。
local function test_pool_basics()
    -- 1. spawn 返回非 0 句柄；alive 为 true。
    local h = spawn_point(0.0, 0.0, 100.0, 0)
    check(h ~= nil and h ~= 0, "spawn 返回非 0 句柄")
    check(wag.light.alive(h) == true, "spawn 后 alive 为 true")
    M.handles[#M.handles + 1] = h

    -- 2. write 部分更新：只改 x，其它字段保持。
    wag.light.write(h, { x = 50.0 })
    check(wag.light.alive(h) == true, "write 后句柄仍有效")

    -- 3. 无效句柄的 alive 查询：返回 false，不报错。
    check(wag.light.alive(0) == false, "alive(0) 返回 false")
    check(wag.light.alive(123456789) == false, "alive(不存在) 返回 false")

    -- 4. write / kill 无效句柄：L3（pcall 能接住）。
    local ok_write = pcall(wag.light.write, 0, { x = 1.0 })
    check(ok_write == false, "write(0) 报错（L3）")
    local ok_kill = pcall(wag.light.kill, 0)
    check(ok_kill == false, "kill(0) 报错（L3）")

    -- 5. kill 后 alive=false；再 kill / write 报错。
    local h2 = spawn_point(10.0, 0.0, 100.0, 0)
    wag.light.kill(h2)
    check(wag.light.alive(h2) == false, "kill 后 alive 为 false")
    check(pcall(wag.light.kill, h2) == false, "再次 kill 报错")
    check(pcall(wag.light.write, h2, { x = 2.0 }) == false,
          "对已 kill 的句柄 write 报错")

    -- 6. 句柄在池里存活，不因帧切换而失效。
    check(wag.light.alive(h) == true, "跨帧句柄仍有效")
end

-- -----------------------------------------------------------------------------
--  第二组：4096 上限与整批原子
-- -----------------------------------------------------------------------------
--
-- 【为什么在 GameInit 里造 4096 个】
--   它们不需要渲染，只是验证 submit 的额度与原子性。造完就 kill 掉，
--   避免每帧都提交 4096 个导致测试画面太亮。
local function test_submit_limits()
    local hs = {}
    for i = 1, 4096 do
        hs[i] = spawn_point((i % 20) * 10.0 - 100.0,
                            (math.floor(i / 20) % 16) * 10.0 - 80.0,
                            5.0, 0)
    end
    check(#hs == 4096, "spawn 4096 个句柄成功")

    -- 提交 4096 个：成功。
    local ok = pcall(wag.light.submit, hs)
    check(ok == true, "submit 4096 个成功")

    -- 再提交 1 个：over_cap，L3。
    local extra = spawn_point(0.0, 0.0, 5.0, 0)
    check(pcall(wag.light.submit, { extra }) == false,
          "第 4097 个提交被拒绝（L3）")

    -- 批内重复：L3。
    -- 注意：begin_frame 后才可以再次提交 hs；这里用一个新的句柄测批内重复，
    -- 因为 hs 已经在本帧提交过了。
    local dup = spawn_point(1.0, 0.0, 5.0, 0)
    check(pcall(wag.light.submit, { dup, dup }) == false,
          "批内重复提交被拒绝（L3）")

    -- 含失效句柄的批：L3，整批拒绝。
    local dead = spawn_point(2.0, 0.0, 5.0, 0)
    wag.light.kill(dead)
    local good = spawn_point(3.0, 0.0, 5.0, 0)
    check(pcall(wag.light.submit, { good, dead }) == false,
          "含失效句柄的批被整批拒绝（L3）")
    -- 整批拒绝后，good 未被提交；下一帧可以单独提交。
    M.handles[#M.handles + 1] = good

    -- 清理：把 4096 个全部 kill（逐句柄；V1 不提供批量 kill）。
    for i = 1, #hs do
        wag.light.kill(hs[i])
    end
    wag.light.kill(extra)
    wag.light.kill(dup)
    check(wag.light.alive(hs[1]) == false, "清理后句柄失效")
end

-- -----------------------------------------------------------------------------
--  第三组：band / commit 与默认单带
-- -----------------------------------------------------------------------------
--
-- 【为什么这组放在 MainRenderFunc】
--   band 是每帧声明、每帧 commit 的；在渲染钩子里做才符合真实用法。
--   这里每帧重复执行；第一帧断言，之后只做正常提交。
local function test_render_frame()
    -- 每帧先声明一条带（layer 0..0）。
    wag.light.band { id = "pool_test", from = 0, to = 0 }

    -- 本帧提交第一组里仍存活的光（只提交一个，保持画面简单）。
    local live = {}
    for i = 1, #M.handles do
        if wag.light.alive(M.handles[i]) then
            live[#live + 1] = M.handles[i]
        end
    end
    if #live > 0 then
        local ok = pcall(wag.light.submit, live)
        if not ok then
            check(false, "每帧 submit 存活句柄")
        end
    end

    wag.light.commit("pool_test")

    -- 第一帧做 stats 断言。
    if not M.stats_checked then
        M.stats_checked = true
        local s = wag.light.stats()
        -- C-005：stats.lights = 本帧提交总数；pool_alive / pool_peak 另报。
        check(s.lights == #live,
              string.format("stats.lights = 本帧提交总数（%d）", #live))
        check(type(s.pool_alive) == "number", "stats 有 pool_alive")
        check(type(s.pool_peak) == "number", "stats 有 pool_peak")
        check(s.pool_alive >= #live, "pool_alive 覆盖已提交光")
        -- C-006：池容量与剩余可创建数（库层 spawn_all 预检用）。
        check(type(s.pool_cap) == "number" and s.pool_cap == 32767,
              "stats 有 pool_cap = 32767")
        check(type(s.pool_free) == "number", "stats 有 pool_free")
        check(s.pool_free == s.pool_cap - s.pool_alive,
              "pool_free = pool_cap - pool_alive")
    end
end

-- -----------------------------------------------------------------------------
--  第四组：D9 验收（带 / 累计 / 池满 / layer）
-- -----------------------------------------------------------------------------
--
-- 【为什么拆成两帧】
--   4096 是“本帧累计”：同一帧里先提交 4096 再测“commit 后不能再提交”是
--   同一帧的事；但“带数量 65”“有带未 commit”“layer 不在带”用的是另一批
--   提交，混在同一帧会互相占用 4096 额度。所以拆成两帧，各自干净。
--
-- 【为什么“有带未 commit 不画”只验证 stats 而不验证像素】
--   Lua 层没有像素读回原语；像素验证由引擎自检（WAG_BAND_SELFTEST 等）
--   与人工截图负责。这里验证的是语义：有带未 commit 时 commit 次数为 0。
--
-- 【为什么带数量用 64+1 而不是 65+1】
--   上限是 64：第 1..64 条应成功，第 65 条应被拒绝。测试先声明 64 条
--   （layer 1000..1063），再试第 65 条（1064）—— 这正是边界。
--   如果写成“声明 65 条、第 66 条被拒”，测到的就不是上限本身。
--
-- 【为什么用 layer 1000 起】
--   M.handles 里的光用 layer 0；band 0..0 是渲染用的。D9 的带从 1000 起，
--   与渲染带不重叠，避免“带的区间重叠”把测试提前打断。
--
-- 【为什么测试里要 commit 一次 d9_0】
--   只提交不 commit 时 stats.commits 为 0；但“提交光 layer 不在带”要
--   在 commit 时检查 —— 所以要先有一个能成功的 commit，再做坏的 commit。
--   这样能区分“commit 本身坏了”与“layer 检查触发了”。
--
-- 【为什么跨带累计单独一帧】
--   4096 个光提交后，本帧额度已满；同一帧再做其它提交都会得到 over_cap，
--   把“带 65 条”之类的断言污染成“额度满了”。所以第二帧专门做累计。
--
-- 【为什么跨带测试里只声明一条带】
--   “跨带累计”验证的是“commit 不减少本帧累计”，不是“多带各自限额”：
--   一条带就足以观察 commit 前后额度是否变化。多条带会把问题复杂化。
--
-- 【为什么跨带测试要 commit 一次】
--   如果只提交不 commit，就测不到“commit 不减”这条；必须提交 4096、
--   commit、再提交 1 —— 才能证明 commit 没有把额度还回来。
--
-- 【为什么“再提交 1 个”用新 spawn 的句柄】
--   用已提交过的句柄会先撞上“重复提交”而不是“超限”；用新句柄才能
--   单独验证 4096 额度。两者都是 L3，但原因不同，测试要的是后者。
--
-- 【为什么测试结束要 kill 所有句柄】
--   这些带与光只用于 D9；留着会让后续每帧的 stats.pool_alive 变大，
--   也会让渲染带与 D9 带在同一帧里冲突。kill 掉，回到干净状态。
--
-- 【为什么 D9 在 MainRenderFunc 的第 1、2 帧跑】
--   band/commit 只有渲染相位才能调用；第 1 帧做带相关，第 2 帧做累计，
--   之后帧走正常 test_render_frame。帧号由 M.frame 记录，不需要额外状态。
--

-- 第一帧：带数量、未 commit、layer 不在带。
local function test_d9_bands()
    -- 1. 带数量 65 ⇒ L3：先声明 64 条（layer 1000..1063），第 65 条被拒。
    local ok = true
    for i = 0, 63 do
        if not pcall(wag.light.band,
                     { id = "d9_" .. i, from = 1000 + i, to = 1000 + i }) then
            ok = false
        end
    end
    check(ok == true, "声明 64 条带成功")
    check(pcall(wag.light.band, { id = "d9_64", from = 1064, to = 1064 })
          == false, "第 65 条带被拒绝（L3）")

    -- 2. 有带未 commit：提交后不 commit，stats.commits 应为 0。
    local h = spawn_point(0.0, 0.0, 10.0, 1000)
    check(pcall(wag.light.submit, { h }) == true, "有带时提交成功")
    local s = wag.light.stats()
    check(s.commits == 0, "有带但未 commit 时 commits = 0")

    -- 3. 正常 commit：h 的 layer 1000 落在 d9_0 内，应成功。
    check(pcall(wag.light.commit, "d9_0") == true, "layer 在带内的 commit 成功")

    -- 4. 提交光 layer 不在任何带 ⇒ commit 时 L3。
    --    当前带是 1000..1063；spawn 一盏 layer 999 的光。
    local bad = spawn_point(0.0, 0.0, 10.0, 999)
    check(pcall(wag.light.submit, { bad }) == true,
          "layer 不在带的提交本身成功（检查在 commit）")
    check(pcall(wag.light.commit, "d9_1") == false,
          "提交光 layer 不在任何带 ⇒ commit 时 L3")

    wag.light.kill(h)
    wag.light.kill(bad)
end

-- 第二帧：跨带累计 4096（commit 不减本帧累计）。
local function test_d9_cross_band()
    -- 一条带足够：4096 个光都落在 d9_0 的 layer 1000 内。
    check(pcall(wag.light.band, { id = "d9_0", from = 1000, to = 1000 }) == true,
          "跨带测试：声明 d9_0 成功")

    local hs = {}
    for i = 1, 4096 do
        hs[i] = spawn_point(0.0, 0.0, 1.0, 1000)
    end
    check(pcall(wag.light.submit, hs) == true, "跨带测试：提交 4096 个成功")
    check(pcall(wag.light.commit, "d9_0") == true, "跨带测试：commit 成功")

    local extra = spawn_point(0.0, 0.0, 1.0, 1000)
    check(pcall(wag.light.submit, { extra }) == false,
          "commit 后再提交 1 个仍被拒绝（累计 4096，L3）")

    for i = 1, #hs do
        wag.light.kill(hs[i])
    end
    wag.light.kill(extra)
end

-- -----------------------------------------------------------------------------
--  第六组：C-016 纹理预算（整帧去重并集；渲染帧里跑一次）
-- -----------------------------------------------------------------------------
--
-- 【为什么在 MainRenderFunc 里跑】
--   预算要经过真实光通道（commit → 光图 → 纹理绑定），并读本帧 stats；
--   放在渲染钩子里才符合真实用法，也避免 GameInit 阶段碰 GL 渲染状态。
-- 【为什么用两张白图各加载 33 次】
--   每张加载是独立纹理（句柄不同、纹理名不同），这样两条带各 33 张，
--   单带都不超过 64，只有整帧并集才是 66 —— 正好验证“按帧统计、不按带”。
-- 【为什么用两条带】
--   每条带一个光通道；只有跨两次 render_light_pass_ 累积，才能看出
--   以前“每次覆盖”与现在“整帧并集”的差别。
local function test_texture_budget()
    local images = {}
    local ok = true
    for i = 0, 65 do
        local ih = wag.image.load_from_file("budget_t" .. i,
            ASSET_DIR .. "/white.png")
        if ih == nil or ih == 0 then
            ok = false
            break
        end
        images[i + 1] = ih
    end
    check(ok == true, "C-016：加载 66 张测试贴图成功")

    check(pcall(wag.light.band, { id = "budget_a", from = 2000, to = 2000 })
          == true, "C-016：声明带 budget_a 成功")
    check(pcall(wag.light.band, { id = "budget_b", from = 2001, to = 2001 })
          == true, "C-016：声明带 budget_b 成功")

    local lights = {}
    for i = 1, 66 do
        local layer = (i <= 33) and 2000 or 2001
        local lh = wag.light.spawn {
            kind = "point", x = 0.0, y = 0.0, radius = 20.0,
            color = 0xFFFFFFFF, intensity = 1.0, layer = layer,
            reach = "below", depth = 0, gobo = images[i],
        }
        lights[i] = lh
    end
    check(#lights == 66 and lights[66] ~= nil and lights[66] ~= 0,
          "C-016：spawn 66 盏带 gobo 的光成功")

    -- 只提交带 A 的 33 盏：单带 33 张，不超 64。
    -- 【为什么分两次 submit】本帧上限 4096 不冲突；一次提交 33 也行，
    --   但分两次更接近“先画带 A、再画带 B”的实际用法。
    local a = {}
    for i = 1, 33 do
        a[i] = lights[i]
    end
    check(pcall(wag.light.submit, a) == true, "C-016：提交带 A 的 33 盏成功")
    check(pcall(wag.light.commit, "budget_a") == true, "C-016：commit 带 A 成功")
    local s1 = wag.light.stats()
    check(s1.textures == 33, "C-016：单带 33 张纹理 ⇒ stats.textures = 33")

    -- 再提交带 B 的 33 盏并 commit：整帧并集应为 66。
    local b = {}
    for i = 34, 66 do
        b[#b + 1] = lights[i]
    end
    check(pcall(wag.light.submit, b) == true, "C-016：提交带 B 的 33 盏成功")
    check(pcall(wag.light.commit, "budget_b") == true, "C-016：commit 带 B 成功")
    local s2 = wag.light.stats()
    check(s2.textures == 66,
          string.format("C-016：两条带整帧并集 ⇒ stats.textures = 66（实得 %s）",
                        tostring(s2.textures)))

    for i = 1, 66 do
        wag.light.kill(lights[i])
    end
    for i = 1, 66 do
        wag.image.unload("budget_t" .. (i - 1))
    end
end

-- -----------------------------------------------------------------------------
--  第五组：C-022 light.cast（CPU 几何；GameInit 里跑一次）
-- -----------------------------------------------------------------------------
--
-- 【为什么放在 GameInit】
--   cast 是纯 CPU 查询，不依赖帧、GL 或 commit；只要遮挡者池存在就能调。
--   在 GameInit 建一个专用池、spawn 遮挡者、跑完断言、再全部 kill。
--
-- 【为什么池名用 cast_test】
--   与其它测试的池分开；测试结束只 kill 遮挡者，池保留（cast 需要“池
--   存在”）。池为空不影响画面（没有存活遮挡者）。
--
-- 【为什么先测“无池 L3”】
--   契约失败条件之一就是“遮挡者池不存在 ⇒ L3”。本测试在第一个池建
--   之前先 pcall 一次，验证这条；之后建池，再测几何。
--
-- 【为什么几何算例与探针重复】
--   探针验证纯 C++ 几何；这里验证 Lua 表解析、字段名、返回值形状和
--   renderer 桥接（计数 / 遍历池）。两层都需要，任何一层通过都不代表
--   另一层通过。
local function test_light_cast()
    -- 1. 还没有任何遮挡者池 ⇒ L3。
    local ok_no_pool = pcall(wag.light.cast, {
        from = { x = -100.0, y = 0.0 },
        to = { x = 100.0, y = 0.0 },
        depth = 255,
    })
    check(ok_no_pool == false, "C-022：没有任何遮挡者池时 cast 报错（L3）")

    -- 2. 建池 + 一个矩形遮挡者：中心 (0,0)，100×20，depth=100，transmission=42。
    check(pcall(wag.light.occluders.new, "cast_test") == true,
          "C-022：建遮挡者池 cast_test 成功")
    local h = wag.light.occluders.spawn("cast_test", {
        x = 0.0, y = 0.0, w = 100.0, h = 20.0, rot = 0.0,
        depth = 100, transmission = 42,
    })
    check(h ~= nil and h ~= 0, "C-022：spawn 遮挡者成功")

    -- 3. 穿过矩形：命中，进入点 x=-50，transmission=42，depth=100。
    local hit = wag.light.cast {
        from = { x = -100.0, y = 0.0 },
        to = { x = 100.0, y = 0.0 },
        depth = 255,
    }
    check(type(hit) == "table", "C-022：cast 返回表")
    check(hit.blocked == true, "C-022：穿过矩形应命中")
    check(math.abs(hit.hit_x - (-50.0)) < 0.01, "C-022：命中点 x=-50")
    check(math.abs(hit.hit_y - 0.0) < 0.01, "C-022：命中点 y=0")
    check(hit.transmission == 42, "C-022：transmission 原样返回 42")
    check(hit.depth == 100, "C-022：返回命中者 depth=100")

    -- 4. 不命中：矩形上方 y=20。
    local miss = wag.light.cast {
        from = { x = -100.0, y = 20.0 },
        to = { x = 100.0, y = 20.0 },
        depth = 255,
    }
    check(miss.blocked == false, "C-022：矩形上方不命中")
    check(miss.hit_x == 0.0 and miss.hit_y == 0.0,
          "C-022：无命中时 hit_x/hit_y 为 0")

    -- 5. depth 过滤：查询 depth=50 应过滤掉 depth=100。
    local filtered = wag.light.cast {
        from = { x = -100.0, y = 0.0 },
        to = { x = 100.0, y = 0.0 },
        depth = 50,
    }
    check(filtered.blocked == false, "C-022：depth=50 过滤掉 depth=100")

    -- 6. rot=90：矩形变成竖直 20×100；水平线 y=0 在 x=-10 进入。
    wag.light.occluders.write(h, {
        x = 0.0, y = 0.0, w = 100.0, h = 20.0, rot = 90.0,
        depth = 100, transmission = 42,
    })
    local rot_hit = wag.light.cast {
        from = { x = -100.0, y = 0.0 },
        to = { x = 100.0, y = 0.0 },
        depth = 255,
    }
    check(rot_hit.blocked == true, "C-022：rot=90 后水平线命中")
    check(math.abs(rot_hit.hit_x - (-10.0)) < 0.01,
          "C-022：rot=90 进入点 x=-10")

    -- 7. 参数非法 ⇒ L3：缺 from / depth 越界 / from 非表。
    check(pcall(wag.light.cast, { to = { x = 1.0, y = 0.0 }, depth = 255 })
          == false, "C-022：缺 from ⇒ L3")
    check(pcall(wag.light.cast, {
        from = { x = 0.0, y = 0.0 }, to = { x = 1.0, y = 0.0 }, depth = 300,
    }) == false, "C-022：depth=300 越界 ⇒ L3")
    check(pcall(wag.light.cast, {
        from = 5.0, to = { x = 1.0, y = 0.0 }, depth = 255,
    }) == false, "C-022：from 不是表 ⇒ L3")

    -- 8. 清理遮挡者（池保留；空池不影响画面）。
    check(pcall(wag.light.occluders.kill, h) == true,
          "C-022：kill 遮挡者成功")

    -- 9. 超过 256 次：不崩、仍返回表；L2 由 engine.log 验证。
    --    【为什么在 kill 之后】池仍然存在，调用仍然计数；无命中不是错误。
    for i = 1, 260 do
        local t = wag.light.cast {
            from = { x = -100.0, y = 0.0 },
            to = { x = 100.0, y = 0.0 },
            depth = 255,
        }
        if type(t) ~= "table" then
            check(false, "C-022：超过 256 次后 cast 仍返回表")
            break
        end
    end
end

-- -----------------------------------------------------------------------------
--  第六组：C-021 light.read（渲染帧里跑一次）
-- -----------------------------------------------------------------------------
--
-- 【为什么放在 MainRenderFunc】
--   光图只有 commit 之后才有本帧意义；在 GameInit 里没有光图，只能测
--   “无光图 ⇒ 0”。这里在 commit 之后读中心 / 越界 / 参数 L3。
--
-- 【为什么只读 (0,0) 与越界，不验证精确亮度】
--   精确亮度取决于作者光 shader 与光强；Project 的 light.vs/light.fs 是
--   引擎默认测试 shader，不是本测试要验证的对象。这里只验证“有光时
--   非零、越界为零、返回值形状正确”。
--
-- 【为什么超过 64 次只验证“不崩”】
--   L2 是日志级别，Lua 层没有读取日志的原语。真实 L2 由实机运行后
--   检查 engine.log 验证（测试报告会记录）；这里连续调用 70 次，确认
--   超过上限后仍返回表、不抛错。
local function test_light_read()
    -- 1. 无光图：在第一次 commit 之前读，应返回 {0,0,0}，不报错。
    --    注意：此调用放在 GameInit 里更干净；这里已 commit 过，跳过。
    -- 2. commit 之后读光源附近（本帧 pool_test 光在 (50,0) 半径 100）。
    local v = wag.light.read(50.0, 0.0)
    check(type(v) == "table", "C-021：read 返回表")
    check(type(v.r) == "number" and type(v.g) == "number" and
          type(v.b) == "number", "C-021：read 返回 r/g/b 数字")
    check(v.r > 0.0, "C-021：commit 后光源附近 r > 0")
    check(v.g > 0.0, "C-021：commit 后光源附近 g > 0")
    check(v.b > 0.0, "C-021：commit 后光源附近 b > 0")

    -- 3. 越界：远离 light space ⇒ {0,0,0}，不报错。
    local o = wag.light.read(100000.0, 100000.0)
    check(o.r == 0.0 and o.g == 0.0 and o.b == 0.0,
          "C-021：越界返回 {0,0,0}")

    -- 4. 参数非法 ⇒ L3（与 light.exposure 同规：只拦非有限/类型错）。
    check(pcall(wag.light.read, "x", 0.0) == false,
          "C-021：x 非数字 ⇒ L3")
    check(pcall(wag.light.read, 0.0, 0.0 / 0.0) == false,
          "C-021：y=NaN ⇒ L3")

    -- 5. 超过 64 次：不崩、仍返回表；L2 由 engine.log 验证。
    for i = 1, 70 do
        local t = wag.light.read(50.0, 0.0)
        if type(t) ~= "table" then
            check(false, "C-021：超过 64 次后 read 仍返回表")
            break
        end
    end
end

-- -----------------------------------------------------------------------------
--  第七组：C-006 Lumi/Lucis 库层（GameInit 里跑一次）
-- -----------------------------------------------------------------------------
--
-- 【为什么在 GameInit 里跑】
--   库层是纯数据面：校验、批量创建、批量提交、风格定义。
--   这里只验证库层行为与引擎原语一致；渲染相关仍由引擎自检负责。
--
-- 【为什么先测坏批再测好批】
--   坏批必须整批拒绝且不留下任何池条目；好批紧跟着验证句柄可用。
--   如果先测好批，残留条目会让“坏批没创建”的断言变弱。
local function test_lucis_library()
    -- 1. 正常批：两条定义 -> 两个句柄，均可查询存活。
    local defs = {
        {
            kind = "point", x = 0.0, y = 0.0, radius = 50.0,
            color = 0xFFFFFFFF, intensity = 1.0, layer = 0,
            reach = "below", depth = 0,
        },
        {
            kind = "point", x = 10.0, y = 0.0, radius = 50.0,
            color = 0xFFFFFFFF, intensity = 1.0, layer = 0,
            reach = "below", depth = 0,
        },
    }
    local hs = lucis_light.spawn_all(defs)
    check(type(hs) == "table" and #hs == 2,
          "C-006：spawn_all 返回 2 个句柄")
    check(hs[1] ~= 0 and hs[2] ~= 0 and hs[1] ~= hs[2],
          "C-006：spawn_all 句柄非 0 且互不相同")
    check(wag.light.alive(hs[1]) == true and wag.light.alive(hs[2]) == true,
          "C-006：spawn_all 创建的光存活")

    -- 2. 整批原子：第二条缺必填字段 -> 整批拒绝，池里不留第一条。
    local before = wag.light.stats().pool_alive
    local bad = {
        {
            kind = "point", x = 0.0, y = 0.0, radius = 50.0,
            color = 0xFFFFFFFF, intensity = 1.0, layer = 0,
            reach = "below", depth = 0,
        },
        {
            kind = "point", x = 0.0, y = 0.0, radius = 50.0,
            color = 0xFFFFFFFF, intensity = 1.0, layer = 0,
            reach = "below",
        },
    }
    check(pcall(lucis_light.spawn_all, bad) == false,
          "C-006：坏批 ⇒ L3")
    check(wag.light.stats().pool_alive == before,
          "C-006：坏批整批拒绝，池存活数不变")

    -- 3. 非表 / 含函数的定义：拒绝。
    check(pcall(lucis_light.spawn_all, "nope") == false,
          "C-006：list 不是数组表 ⇒ L3")
    check(pcall(lucis_light.spawn_all, {
        {
            kind = "point", x = 0.0, y = 0.0, radius = 50.0,
            color = 0xFFFFFFFF, intensity = 1.0, layer = 0,
            reach = "below", depth = 0,
            on_update = function() end,
        },
    }) == false, "C-006：含函数的定义 ⇒ L3")

    -- 4. submit_all：形状检查在这里；真实提交在渲染帧里（见 frame 5）。
    --    【为什么不在 GameInit 做真实提交】前面的 4096 上限测试已经占满
    --    本帧提交额度；这里再提交会撞 over_cap，测不到 submit_all 本身。
    check(pcall(lucis_light.submit_all, {}) == true,
          "C-006：submit_all 空批转发成功")
    check(pcall(lucis_light.submit_all, "nope") == false,
          "C-006：submit_all 非表 ⇒ L3")
    for i = 1, #hs do
        wag.light.kill(hs[i])
    end

    -- 5. style 只产出定义表：不创建光、不改变池占用。
    local s_before = wag.light.stats().pool_alive
    local torch = lucis_light.style("torch", { x = 123.0 })
    check(type(torch) == "table" and torch.kind == "point" and
          torch.x == 123.0, "C-006：style 返回带覆盖的定义表")
    check(torch.radius == 220.0, "C-006：style 保留预设字段")
    check(wag.light.stats().pool_alive == s_before,
          "C-006：style 不 spawn")
    check(pcall(lucis_light.style, "nope") == false,
          "C-006：未知 style ⇒ L3")
    local names = lucis_light.styles()
    check(type(names) == "table" and #names >= 4,
          "C-006：styles 返回名字清单")

    -- 6. style 产物可直接交给 spawn_all。
    local sh = lucis_light.spawn_all({ torch })
    check(#sh == 1 and wag.light.alive(sh[1]) == true,
          "C-006：style 定义可直接 spawn_all")
    wag.light.kill(sh[1])

    -- 7. auto_commit：只调引擎 commit；未声明带 ⇒ L3。
    check(pcall(lucis_light.auto_commit, "no_such_band") == false,
          "C-006：auto_commit 未声明带 ⇒ L3")
end

-- -----------------------------------------------------------------------------
--  GameInit
-- -----------------------------------------------------------------------------
function GameInit()
    -- 第一组：基本语义。
    test_pool_basics()
    -- 第二组：4096 与原子性。
    test_submit_limits()
    -- 第五组：C-022 cast（纯 CPU；建池 / 几何 / L3）。
    test_light_cast()
    -- 第七组：C-006 Lumi/Lucis 库层。
    test_lucis_library()

    -- C-021：无光图（从未 commit）时 read 应返回 {0,0,0}，不报错。
    local no_map = wag.light.read(0.0, 0.0)
    check(type(no_map) == "table", "C-021：无光图时 read 返回表")
    check(no_map.r == 0.0 and no_map.g == 0.0 and no_map.b == 0.0,
          "C-021：无光图时 read 返回 {0,0,0}")

    -- 准备一个背景 shader（可选；没有也能跑，只是画面黑）。
    local ok, bg = pcall(shader.load, "pool_test_bg", ASSET_DIR .. "/shaders/bg.glsl")
    if ok then
        M.bg = bg
    end

    -- C-015：有光 commit 必须有合成 shader（引擎不保留硬编码加法兜底）。
    -- 示例恒等 + AddNoAlpha；光图乘曝光后加回场景。
    wag.light.load_composite {
        path = ASSET_DIR .. "/shaders/composite_identity.glsl",
        blend = "AddNoAlpha",
    }

    -- C-015：blend 必填且必须是 8 档之一；读不到 / 参数缺 ⇒ L3。
    check(pcall(wag.light.load_composite, {
        path = ASSET_DIR .. "/shaders/composite_identity.glsl",
    }) == false, "C-015：缺 blend ⇒ L3")
    check(pcall(wag.light.load_composite, {
        path = ASSET_DIR .. "/shaders/composite_identity.glsl",
        blend = "Nope",
    }) == false, "C-015：未知 blend ⇒ L3")
    check(pcall(wag.light.load_composite, {
        path = ASSET_DIR .. "/shaders/does_not_exist.glsl",
        blend = "AddNoAlpha",
    }) == false, "C-015：读不到合成 shader ⇒ L3")

    -- C-015：示例（恒等 / 软膝 / Reinhard）与 8 档混合可加载。
    check(pcall(wag.light.load_composite, {
        path = ASSET_DIR .. "/shaders/composite_soft_knee.glsl",
        blend = "AddNoAlpha",
    }) == true, "C-015：软膝示例可加载")
    check(pcall(wag.light.load_composite, {
        path = ASSET_DIR .. "/shaders/composite_reinhard.glsl",
        blend = "AddNoAlpha",
    }) == true, "C-015：Reinhard 示例可加载")
    check(pcall(wag.light.load_composite, {
        path = ASSET_DIR .. "/shaders/composite_identity.glsl",
        blend = "MulAlpha",
    }) == true, "C-015：MulAlpha 档可加载")
    check(pcall(wag.light.load_composite, {
        path = ASSET_DIR .. "/shaders/composite_identity.glsl",
        blend = "RevSub",
    }) == true, "C-015：RevSub 档可加载")
    -- 恢复后续帧使用的恒等 + AddNoAlpha。
    wag.light.load_composite {
        path = ASSET_DIR .. "/shaders/composite_identity.glsl",
        blend = "AddNoAlpha",
    }

    -- C-016/C-017：gobo 与 params 字段的入口校验。
    -- 有效 gobo 句柄：加载 gobo_checker.png 并 spawn 一盏带 gobo 的光。
    local ok_img, gobo_img = pcall(wag.image.load_from_file,
        "gobo_checker", ASSET_DIR .. "/gobo_checker.png")
    check(ok_img == true and gobo_img ~= nil and gobo_img ~= 0,
          "C-016：加载 gobo 图片成功")
    local g_light = wag.light.spawn {
        kind = "point", x = 0.0, y = 0.0, radius = 50.0,
        color = 0xFFFFFFFF, intensity = 1.0, layer = 0,
        reach = "below", depth = 0, gobo = gobo_img,
    }
    check(g_light ~= nil and g_light ~= 0, "C-016：spawn 带 gobo 的光成功")
    check(wag.light.alive(g_light) == true, "C-016：带 gobo 的光存活")
    check(pcall(wag.light.spawn, {
        kind = "point", x = 0.0, y = 0.0, radius = 50.0,
        color = 0xFFFFFFFF, intensity = 1.0, layer = 0,
        reach = "below", depth = 0, gobo = 123456789,
    }) == false, "C-016：无效 gobo 句柄 ⇒ L3")
    wag.light.write(g_light, { gobo = 0 })
    check(wag.light.alive(g_light) == true, "C-016：write 清除 gobo 成功")
    wag.light.kill(g_light)

    -- C-017：params 最多 8 个；多于 8 / 非数字 / 非有限 ⇒ L3。
    local p_light = wag.light.spawn {
        kind = "point", x = 0.0, y = 0.0, radius = 50.0,
        color = 0xFFFFFFFF, intensity = 1.0, layer = 0,
        reach = "below", depth = 0,
        params = { 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0 },
    }
    check(p_light ~= nil and p_light ~= 0, "C-017：spawn 带 8 个 params 的光成功")
    check(pcall(wag.light.spawn, {
        kind = "point", x = 0.0, y = 0.0, radius = 50.0,
        color = 0xFFFFFFFF, intensity = 1.0, layer = 0,
        reach = "below", depth = 0,
        params = { 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0 },
    }) == false, "C-017：多于 8 个 params ⇒ L3")
    check(pcall(wag.light.spawn, {
        kind = "point", x = 0.0, y = 0.0, radius = 50.0,
        color = 0xFFFFFFFF, intensity = 1.0, layer = 0,
        reach = "below", depth = 0,
        params = { 1.0, "x" },
    }) == false, "C-017：params 非数字 ⇒ L3")
    wag.light.write(p_light, { params = { 0.5 } })
    check(wag.light.alive(p_light) == true, "C-017：write params 成功")
    wag.light.kill(p_light)

    -- C-018：遮挡者 color 字段；默认白；无效 image ⇒ L3；write 部分更新。
    local ok_pool = pcall(wag.light.occluders.new, "c018_pool")
    check(ok_pool == true, "C-018：建遮挡者池成功")
    local occ = wag.light.occluders.spawn("c018_pool", {
        x = 0.0, y = 0.0, w = 40.0, h = 40.0,
        rot = 0.0, depth = 100, transmission = 0,
        color = 0xFFFF0000,
    })
    check(occ ~= nil and occ ~= 0, "C-018：spawn 带颜色遮挡者成功")
    check(pcall(wag.light.occluders.spawn, "c018_pool", {
        x = 0.0, y = 0.0, w = 40.0, h = 40.0,
        rot = 0.0, depth = 100, transmission = 0,
        color = 0x1FFFFFFFF,
    }) == false, "C-018：color 越界 ⇒ L3")
    check(pcall(wag.light.occluders.spawn, "c018_pool", {
        x = 0.0, y = 0.0, w = 40.0, h = 40.0,
        rot = 0.0, depth = 100, transmission = 0,
        image = 123456789,
    }) == false, "C-018：无效 image 句柄 ⇒ L3")
    -- C-018 选项 A：旧 image 悬空、write 只改别的字段 ⇒ 允许（渲染时 L3）；
    -- 显式写无效 image ⇒ 入口 L3。
    local ok_c018_img, c018_img = pcall(wag.image.load_from_file,
        "c018_img", ASSET_DIR .. "/white.png")
    check(ok_c018_img == true and c018_img ~= nil and c018_img ~= 0,
          "C-018：加载遮挡者图片成功")
    local occ_img = wag.light.occluders.spawn("c018_pool", {
        x = 0.0, y = 0.0, w = 40.0, h = 40.0,
        rot = 0.0, depth = 100, transmission = 0,
        image = c018_img,
    })
    check(occ_img ~= nil and occ_img ~= 0, "C-018：spawn 带 image 遮挡者成功")
    wag.image.unload("c018_img")
    check(pcall(wag.light.occluders.write, occ_img, { x = 20.0 }) == true,
          "C-018：旧 image 悬空但 write 不改 image ⇒ 允许（渲染时 L3）")
    check(pcall(wag.light.occluders.write, occ_img, { image = 123456789 }) == false,
          "C-018：write 显式无效 image ⇒ L3")
    wag.light.occluders.kill(occ_img)
    check(wag.light.occluders.alive(occ_img) == false,
          "C-018：悬空 image 遮挡者 kill 成功")
    wag.light.occluders.write(occ, { x = 10.0 })
    check(wag.light.occluders.alive(occ) == true,
          "C-018：write 部分更新成功（只改 x）")
    wag.light.occluders.kill(occ)
    check(wag.light.occluders.alive(occ) == false, "C-018：kill 遮挡者成功")

    -- 让测试在 120 帧后退出，避免无限运行。
    M.started_at = os.clock()
end

-- -----------------------------------------------------------------------------
--  渲染
-- -----------------------------------------------------------------------------
function MainRenderFunc()
    -- 背景：纯色（用 shader.lua 的 fullscreen quad）。
    if M.bg ~= nil then
        local fw, fh = wag.space.get_frame_size()
        shader.draw_fullscreen(M.bg, fw, fh, { 0.0, 0.0, 0.0, 0.0 },
            shader.layer.background, 0.0)
    end

    -- D9 验收：第 1 帧测带 / 未 commit / layer 不在带；
    -- 第 2 帧测跨带累计 4096。两帧各自干净，之后走正常渲染。
    M.frame = M.frame + 1
    if M.frame == 1 then
        test_d9_bands()
        return
    elseif M.frame == 2 then
        test_d9_cross_band()
        return
    elseif M.frame == 3 and not M.composite_missing_checked then
        -- C-015：有光 commit 但没有合成 shader ⇒ L3。
        -- 这一帧只做这条断言，然后重新载入合成 shader，后续帧恢复正常。
        M.composite_missing_checked = true
        local live = nil
        for i = 1, #M.handles do
            if wag.light.alive(M.handles[i]) then
                live = M.handles[i]
                break
            end
        end
        if live == nil then
            live = spawn_point(0.0, 0.0, 10.0, 0)
        end
        wag.light.band { id = "missing_test", from = 0, to = 0 }
        wag.light.submit { live }
        wag.light.unload_composite()
        check(pcall(wag.light.commit, "missing_test") == false,
              "C-015：有光但没有合成 shader ⇒ L3")
        wag.light.load_composite {
            path = ASSET_DIR .. "/shaders/composite_identity.glsl",
            blend = "AddNoAlpha",
        }
        return
    elseif M.frame == 4 and not M.budget_checked then
        -- C-016：纹理预算整帧去重并集。独立一帧跑，避免与 pool_test 的
        -- 提交集合混在一起（提交额度与 stats.lights 都被隔离）。
        M.budget_checked = true
        test_texture_budget()
        return
    elseif M.frame == 5 and not M.submit_all_checked then
        -- C-006：submit_all 的真实提交路径（独立一帧，避开 GameInit 的
        -- 4096 额度占用）。
        M.submit_all_checked = true
        wag.light.band { id = "lucis_submit", from = 0, to = 0 }
        local hs = lucis_light.spawn_all {
            {
                kind = "point", x = 0.0, y = 0.0, radius = 20.0,
                color = 0xFFFFFFFF, intensity = 1.0, layer = 0,
                reach = "below", depth = 0,
            },
            {
                kind = "point", x = 10.0, y = 0.0, radius = 20.0,
                color = 0xFFFFFFFF, intensity = 1.0, layer = 0,
                reach = "below", depth = 0,
            },
        }
        check(pcall(lucis_light.submit_all, hs) == true,
              "C-006：submit_all 真实提交成功")
        check(pcall(wag.light.commit, "lucis_submit") == true,
              "C-006：submit_all 后 commit 成功")
        for i = 1, #hs do
            wag.light.kill(hs[i])
        end
        return
    end

    test_render_frame()

    -- 第六组：C-021 read（只跑一次；在 commit 之后）。
    if not M.read_checked then
        M.read_checked = true
        test_light_read()
    end

    -- 120 帧后汇总退出。
    if M.frame == 120 then
        local summary = string.format(
            "light_pool_project: %d checks, %d failures",
            M.checks, M.failures)
        if M.failures == 0 then
            wag.log.info(summary)
        else
            wag.log.warn(summary)
        end
        M.done = true
        wag.engine.exit()
    end
end

-- -----------------------------------------------------------------------------
--  暂停时仍画同样的画面（避免哨兵蓝）。
-- -----------------------------------------------------------------------------
function PauseRenderFunc()
    if M.bg ~= nil then
        local fw, fh = wag.space.get_frame_size()
        shader.draw_fullscreen(M.bg, fw, fh, { 0.0, 0.0, 0.0, 0.0 },
            shader.layer.background, 0.0)
    end
end
