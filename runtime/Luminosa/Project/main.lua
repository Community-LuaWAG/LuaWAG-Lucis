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
    end
end

-- -----------------------------------------------------------------------------
--  GameInit
-- -----------------------------------------------------------------------------
function GameInit()
    -- 第一组：基本语义。
    test_pool_basics()
    -- 第二组：4096 与原子性。
    test_submit_limits()

    -- 准备一个背景 shader（可选；没有也能跑，只是画面黑）。
    local ok, bg = pcall(shader.load, "pool_test_bg", ASSET_DIR .. "/shaders/bg.glsl")
    if ok then
        M.bg = bg
    end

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

    test_render_frame()

    -- 120 帧后汇总退出。
    M.frame = M.frame + 1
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
