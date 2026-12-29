# 光 shader

> 本页讲光通道需要项目提供的光 shader；光池、带与提交见 [光池与提交](光池与提交.md)。
> 脚本合成 shader（把光图叠回场景）见 [合成shader](合成shader.md)。

## 目录与文件

光通道需要项目提供 `light.vs` / `light.fs`：

```lua
wag.light.load_shader("Luminosa/Project/shaders")
```

目录下必须有：

```text
light.vs
light.fs
```

## 引擎的边界

引擎不内置一份“物理正确”的衰减公式；  
片元着色器决定光怎么衰减、怎么叠色、怎么过曝。

如果未显式加载，第一次有光时会尝试默认目录；失败会走内部错误，而不是静默黑屏。

## 光 shader 能拿到什么

光 shader 的实例属性由引擎按每盏光传入（位置、尺寸、颜色、强度、角度、软边、衰减、`reach`），
片元 shader 还能采样遮蔽图（`u_mask`）、本带掩码（`u_band_mask`）和光空间矩形（`u_light_space`）。

### light shader v2 接口（C-016–C-019）

旧 v1 shader 仍可加载；未声明的 uniform / 属性忽略（引擎不做编译期版本检查）。

纹理单元：

| 单元 | uniform | 含义 |
|---|---|---|
| 0 | `u_mask` | 遮蔽图（R=覆盖度、B=透射率、A=保留） |
| 1 | `u_band_mask` | 本带掩码（self_only） |
| 2 | `u_gobo` | 每灯 gobo 贴图（C-016；无 gobo 绑 1×1 白纹理） |
| 3 | `u_katakoruphos` | 法线缓冲（C-008b/C-012） |
| 4 | `u_mask_color` | 遮挡者颜色 mask（C-018；RGB=颜色、A=覆盖度） |

`u_mask` 的 A 通道按契约保留（清 0 后不再写）；光 shader 只用 R（覆盖度）与 B（透射率）。

实例属性：

| 位置 | 名字 | 含义 |
|---|---|---|
| 0–7 | （同 v1） | `a_corner` / `a_center` / `a_size` / `a_color` / `a_intensity` / `a_angle_spread` / `a_soft_falloff` / `a_shape` |
| 8 | `a_params0` | 每灯 `params[0..3]`（C-017） |
| 9 | `a_params1` | 每灯 `params[4..7]`（C-017） |

gobo 采样 UV 是光的四边形角 `a_corner`（0..1）；引擎按 gobo 纹理分批（同纹理同批），
无 gobo 的灯用 1×1 白纹理（采样得到 1）。`u_gobo` 与 `u_mask_color` 在旧 v1 shader 里
不声明就是 `-1`，引擎跳过设置，行为不变。

画面级自检：`WAG_LIGHT_VISUAL_SELFTEST=1` 渲染真实像素并回读，验证 gobo 棋盘明暗交替、
遮挡者颜色把光染红、`image` alpha 半覆盖、法线缓冲 +X / +Z 写入。

验收闭环：`WAG_LIGHT_ACCEPT_SELFTEST=1` 渲染真实像素并回读，验证旧 v1 shader 兼容、
band 隔离下 `u_light` / `light.read` 各读本带光图、自定义 light space 不偏、合成档位
（软膝 / 曝光一次 / MulAlpha / RevSub）、`light.cast` 与画面遮挡一致、法线方向。

`u_mask_color` 与遮蔽图分开存：`transmission` 仍在遮蔽图的 B，颜色在独立 color mask；
引擎不做颜色乘法，由光 shader 决定怎么乘进光。

法线缓冲（`u_katakoruphos`，unit 3）及其 `u_katakoruphos_size` / `u_katakoruphos_uv`
已由引擎写入并绑定；项目 `light.fs`（v2 接口）已采样它：`A=0` 时保留原公式，
`A=1` 时解码 `n = rgb*2-1` 并乘 `N·L / L.z`（默认法线 (0,0,1) 为中性 1.0，
朝光法线更亮、背光变暗）。旧 v1 shader 不声明就忽略。
法线缓冲本身怎么生成见 [法线与法线缓冲](法线与法线缓冲.md)。

## 场景 shader 采样光图：`u_light`（C-014）

自定义场景 shader（`wag.draw.load_shader`）可以声明以下 uniform 采样光图：

| uniform | 类型 | 含义 |
|---|---|---|
| `u_light` | sampler2D | 光图，固定绑纹理单元 2 |
| `u_light_size` | vec2 | 光图像素尺寸（960×540） |
| `u_light_uv` | vec4 | 渲染 UV → 光图 UV 的缩放/偏移 |

采样写法与光通道一致：

```glsl
vec2 render_uv = (gl_FragCoord.xy - u_box.xy) / u_box.zw;
vec2 light_uv = render_uv * u_light_uv.xy + u_light_uv.zw;
vec3 light = texture(u_light, light_uv).rgb;
```

要点：

- 读的是**最近一次有光 commit** 留下的光图；空 commit 不清光图；第一次 commit 之前是黑（引擎绑 1×1 黑纹理）。
- 无显式 band 时，默认单带在帧末光通道里绘制；场景绘制发生在其之前，因此场景 shader 读到的是**上一帧**的光图。要本帧隔离，使用显式 band/commit，并在 commit 之后的带里画受光对象。
- 全局绑定：不是批状态，不进排序键，不触发 flush。
- V1 只给自定义场景 shader；内建变体与容器不采样。`draw_image` / `draw_image_scaled` / `draw_mesh` 拒绝自定义 shader，`draw_vertices` 接受。
- 没有声明 `u_light` 的 shader 行为不变。
- `u_light_uv` 使用与光图相同的 `light_space` / `render` 矩形；自定义 `light space` 不偏。

完整说明见 [查询与回读](查询与回读.md)。
