# 光 shader

> 本页讲光通道需要项目提供的光 shader；光池、带与提交见 [光池与提交](光池与提交.md)。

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

法线缓冲（`u_katakoruphos`，unit 3）及其 `u_katakoruphos_size` / `u_katakoruphos_uv`
已由引擎写入并绑定；当前 v1 光 shader 还没有采样它，等 light shader v2 才读取。
法线缓冲本身怎么生成见 [法线与法线缓冲](法线与法线缓冲.md)。
