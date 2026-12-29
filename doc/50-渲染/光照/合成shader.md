# 合成 shader

> 本页讲 C-015 的脚本合成 shader：`wag.light.load_composite` / `unload_composite`。  
> 光通道与光 shader 见 [光shader](光shader.md)；光图读回与遮挡查询见 [查询与回读](查询与回读.md)。

## 一、它是什么

合成 shader 负责把**光图**叠回场景：

- V1 走 A：**不读场景颜色**（不提供 `u_scene`）；
- 引擎给光图、曝光、分辨率、`u_light_uv`、`u_box`；
- 合成 shader 输出由脚本选择的 8 档混合模式叠回场景；
- 曝光只乘一次，由合成 shader 乘；引擎不再乘，光 shader 也不乘；
- 没有合成 shader 而有光 ⇒ L3；引擎不保留硬编码加法兜底。

## 二、API

```lua
wag.light.load_composite {
    path = "Luminosa/Project/shaders/composite_identity.glsl",
    blend = "AddNoAlpha",
}

wag.light.unload_composite()
```

- `path`：合成片元 shader 文件路径（引擎内嵌全屏顶点 shader，作者只写片元）。
- `blend`：必填，8 档之一，不设默认。
- 再次 `load_composite` 替换当前合成 shader；读不到 / 参数非法 ⇒ L3。
- 卸载后下一次**有光** commit ⇒ L3。
- 脚本热重载会清掉合成 shader；重载后需要重新载入。

## 三、8 档混合模式

`blend` 必须是以下名字之一（大小写敏感）：

```text
Normal / Add / AddNoAlpha / Sub / SubNoAlpha / RevSub / MulAlpha / MulColor
```

常用：

- `AddNoAlpha`：纯加光（最常用的光叠加）；
- `MulAlpha`：按光色乘目标（变暗 / 染色）；
- `RevSub`：反透光（`src − dst`）；
- `Normal`：按 alpha 半透明叠加。

## 四、uniform

合成 shader 能拿到：

| uniform | 类型 | 含义 |
|---|---|---|
| `u_light` | sampler2D | 光图，固定绑纹理单元 0 |
| `u_light_size` | vec2 | 光图像素尺寸（960×540） |
| `u_light_uv` | vec4 | 渲染 UV → 光图 UV 的缩放/偏移 |
| `u_exposure` | float | 曝光；只在这里乘一次 |
| `u_resolution` | vec2 | 整帧像素尺寸 |
| `u_box` | vec4 | 渲染盒（帧缓冲像素，左下原点） |
| `v_uv` | vec2（输入） | 覆盖渲染盒，0 在底、1 在顶 |

**不提供 `u_scene`**：需要“场景颜色作为值”的公式（`scene * light`、局部调色、bloom、折射）留 V2。

采样写法：

```glsl
vec2 light_uv = v_uv * u_light_uv.xy + u_light_uv.zw;
vec3 light = texture(u_light, light_uv).rgb;
frag_color = vec4(light * u_exposure, 1.0);
```

## 五、执行时机

每次**有光**的 `commit` 的光通道末尾跑一次全屏合成；混合模式由脚本在 `load_composite` 时选的那一档决定，跑完恢复。空 commit 不进光通道，不合成。

## 六、示例

随引擎发布（`runtime/Luminosa/Project/shaders/`），**是示例不是默认值**：

```text
composite_identity.glsl    -- 恒等：light * exposure
composite_soft_knee.glsl   -- 软膝：1 - exp(-|x|)，负值对称
composite_reinhard.glsl    -- Reinhard：x / (1 + x)
composite_revsub.glsl      -- RevSub 示例：输出 alpha=0.5，结果 0.5·src − 0.5·dst
```

示例都只读 `u_light` / `u_light_uv` / `u_exposure`；`u_light_size` / `u_box` / `u_resolution` 声明了但未使用。

验收：`WAG_LIGHT_ACCEPT_SELFTEST=1` 用真实像素校验软膝、曝光只乘一次、MulAlpha
与 RevSub 的公式结果，以及自定义 light space 下的合成不偏。

## 七、失败与边界

- 没有合成 shader 而有光 ⇒ **L3**（可被 `pcall` 捕获）。
- 缺 `path` / `blend`、`blend` 不认识、读不到文件 ⇒ **L3**。
- 合成片元 shader 编译 / 链接失败走引擎既有的 L4 纪律。
- 合成 shader 没有句柄、没有名字、全局一份；替换用再次 `load_composite`。
- 只支持一个全屏 pass；不做多 pass、多纹理、bloom、折射。
- 不提供 `u_time` / `u_params`。
- 曝光由 shader 乘；引擎 CPU 侧不乘。

## 八、实现位置

| 内容 | 位置 |
|---|---|
| 合成 pass、加载 / 替换 / 卸载、内嵌顶点 shader | `src/draw/light/composite.cpp` |
| `renderer` 成员与接口 | `src/draw/renderer.hpp` |
| Lua `load_composite` / `unload_composite` | `src/script/primitives.cpp` |
| 示例 shader | `runtime/Luminosa/Project/shaders/composite_*.glsl` |
| 热重载清理 | `src/draw/renderer.cpp`（`reset_for_reload`） |
| 自检 | `WAG_LIGHT_SELFTEST=1` 时 `debug_light_selftest_` 会加载恒等示例 |
