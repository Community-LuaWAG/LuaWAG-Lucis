# 光照

> 这是 2D 光的**原语层**：脚本在光池里创建光、每帧提交句柄、声明带、提交带、写遮挡者。  
> 库层 `Lumi.Lucis.light` 提供 `spawn_all` / `submit_all` / `style` / `auto_commit`（C-006）；下面的示例直接调 `wag.light.*`。

## 文档地图

| 想了解 | 去哪 |
|---|---|
| 光池、字段、每帧提交、带与 `commit`、重载、曝光与统计 | [光池与提交](光池与提交.md) |
| 遮挡者池、遮蔽图 | [遮挡者](遮挡者.md) |
| 光图读回（`light.read`）与遮挡查询（`light.cast`） | [查询与回读](查询与回读.md) |
| 光 shader（`light.vs` / `light.fs`） | [光shader](光shader.md) |
| 脚本合成 shader（`load_composite` / `unload_composite`、8 档混合） | [合成shader](合成shader.md) |
| 法线贴图（`kathetos`）与法线缓冲（`katakoruphos`） | [法线与法线缓冲](法线与法线缓冲.md) |

## 一、它是什么，不是什么

引擎负责：

- 把光栅格化到一张光图；
- 用遮挡者生成遮蔽；
- 按 `band` 把场景与光合成；
- 提供曝光、统计与遮挡者池；
- 提供光图读回（`light.read`）与遮挡查询（`light.cast`）；
- 提供脚本合成 shader（C-015）与场景 shader 的 `u_light` 受光采样（C-014）；
- 按已画对象与 `kathetos` 生成 `katakoruphos` 法线缓冲（光 shader v2 起消费）。

引擎不负责：

- 自动反射 / 折射；
- 光必须走直线；
- 物理正确的衰减；
- 体积光 / bloom / 光照贴图；
- 容器自发光。

光的“长什么样”由项目的光 shader 决定；引擎只给几何、遮挡和合成机制。

### 1.1 真·光照，不是“现实光照”

这是**真·光照系统**：有光图、遮挡、带、合成、曝光，不是拿一张加色贴图冒充光。

但它不是**现实光学模拟器**。引擎不规定：

- 光必须按平方反比衰减；
- 光必须走直线；
- 光谱必须是现实可见光；
- 透射必须符合现实材质。

所以下面这些都是合法玩法：

- **黑光**：`intensity` 为负，做减光；
- **反透光 / 任意透射**：用光 shader 和遮挡者参数表达；
- **非现实光谱**：颜色和 shader 由你定；
- **现实光学**：只是你在脚本 / shader 里写出来的一种风格，不是引擎默认。

写法是 `wag.light.spawn` / `wag.light.submit` / `band` / `commit`；  
区别只在参数和 shader——引擎不替你判定“这不物理”。

## 二、坐标与光空间

光使用**世界坐标**。  
光图覆盖的世界矩形由：

```lua
wag.light.set_space { l = -960, b = -540, w = 1920, h = 1080 }
```

读取：

```lua
local s = wag.light.get_space()   -- { l, b, w, h }
```

不显式设置时，第一次渲染会采用当前渲染矩形；之后即使视口变化也不会自动跟随。  
所以需要稳定的光空间时，在初始化时显式设一次。

`w` / `h` 必须大于 0。

### 2.1 与 `render` 的关系

`light space` 决定光图覆盖的世界范围；`render` 决定场景显示的范围。两者可以不同：

- 局部光照（只照亮屏幕一角）：把 `light space` 设小，光图分辨率更集中；
- 大范围光照：把 `light space` 设大，光图更粗；
- 需要 `self_only` 时，两者应当保持一致（`self_only` 的带掩码按 `render` 空间生成）。

`light space` 与 `render` 不一致是合法用法；引擎只在两者不一致时记一条 L1 提示，不会自动跟随，也不会报错。

## 三、玩法伪代码

### 3.1 单带：火光

```lua
-- 示例伪代码
wag.light.set_space { l = -960, b = -540, w = 1920, h = 1080 }
wag.light.load_shader("Luminosa/Project/shaders")
wag.light.exposure(1.0)

local torch = wag.light.spawn {
    kind = "point",
    x = 0, y = 0,
    radius = 260,
    color = 0xFFFFB060,
    intensity = 1.6,
    layer = 10,
    reach = "below",
    depth = 100,
    softness = 8,
    falloff = 2,
}

function MainRenderFunc()
    draw_background()

    wag.light.band { id = "world", from = 0, to = 99 }
    wag.light.submit { torch }
    wag.light.commit("world")
end
```

### 3.2 多带：背景 / 角色 / UI

```lua
-- 示例伪代码
wag.light.band { id = "bg", from = 0, to = 9 }
draw_background()
wag.light.submit { bg_light }
wag.light.commit("bg")

wag.light.band { id = "chars", from = 10, to = 19 }
draw_characters()
wag.light.submit { player_light }
wag.light.commit("chars")

wag.light.band { id = "ui", from = 1000000, to = 1000000 }
draw_ui()
wag.light.commit("ui")
```

UI 带可以不放光；`commit` 仍然是带边界。  
如果 UI 要完全不受光，保持在光带之外或使用单独的合成策略。

### 3.3 遮挡：墙后变暗

```lua
-- 示例伪代码
wag.light.occluders.new("walls")

local wall = wag.light.occluders.spawn("walls", {
    x = 0, y = 0, w = 480, h = 32,
    rot = 0, depth = 128, transmission = 0,
})

wag.light.band { id = "world", from = 0, to = 99 }
wag.light.submit { torch }
wag.light.commit("world")
```

墙后的区域被遮住；移动墙时用 `write`，不要每帧重建。

### 3.4 `self_only`：只照 UI

```lua
-- 示例伪代码
wag.light.band { id = "ui_light", from = 1000000, to = 1000000 }
wag.light.submit { ui_light }
wag.light.commit("ui_light")
```

`self_only` 只照本层；不要把主世界和 UI 放进同一条带。

### 3.5 负光 / 黑光

```lua
wag.light.spawn {
    kind = "point", x = 0, y = 0,
    radius = 300, color = 0xFFFFFFFF, intensity = -1.0,
    layer = 10, reach = "below", depth = 0,
}
```

`intensity` 有符号；负值是减光，不是“黑色光”。

## 四、性能与边界

- 光池上限 32767；每帧提交上限 4096（跨带合计）；
- 每条带每帧最多 commit 一次；带数量上限 64；
- commit 次数超过 8 会记 L2；
- 光数超过 256 会提示拆带（按本帧提交总数）；
- 光图固定 **960×540**；它覆盖的世界矩形由 `light space` 决定，两者解耦；
- `katakoruphos` 法线缓冲固定 **960×540** RGBA8，与光图同矩形、同半分辨率，但分两张纹理；
- 填充像素会统计到 `fill_ratio`；填充超过 32× 光图像素会记 L2；
- 光贴图（gobo + 遮挡者图片，整帧去重并集，只计进入光通道的）超过 64 记 L2 一次；统计字段 `stats.textures`；
- `light.read` 每帧最多 64 次读回调用，超过记 L2；`light.cast` 每帧最多 256 次调用，超过记 L2；
- 有光 commit 必须已加载合成 shader，否则 L3；合成 shader 曝光只乘一次；
- 验收自检：`WAG_LIGHT_ACCEPT_SELFTEST=1` 覆盖旧 v1 shader、band 隔离、自定义 light space、合成档位、`light.read`、`light.cast` 与法线方向；
- 场景自定义 shader 的 `u_light` 固定绑纹理单元 2；合成 shader 的 `u_light` 固定绑纹理单元 0；
- 遮挡者池容量 32767/池；
- 不要每帧重建遮挡者池；
- 不要把光 shader 当普通绘制状态；它单独加载；
- 没有高层 `apply` 时，批量提交用 `Lumi.Lucis.light.spawn_all` / `submit_all`，或自己写；
