# LuaWAG-Lucis

[LuaWAG](https://github.com/Community-LuaWAG/LuaWAG) 引擎（0.3.0）的光照特化分支。
本分支在帧线、钩子、池与绘制原语之上，提供内置的 2D 光照原语。

## 本分支提供

- 2D 光池：光源的创建、改写、销毁与每帧提交
- 带（band）与 commit：按 layer 分层合成光
- 光图、遮挡者池与遮蔽图
- 可编程光 shader、合成 shader、`u_light` 受光采样
- gobo、每灯参数、遮挡者颜色与 `image` alpha
- `kathetos` 法线贴图与 `katakoruphos` 法线缓冲
- `light.read` / `light.cast` 查询
- `Lumi.Lucis` 增强库：批量创建与提交、预设风格

用法、字段、限制都在 `doc/`。

## 文档

- [文档索引](doc/00-索引.md)
- [光照文档](doc/50-渲染/光照/README.md)
- [原语总表](doc/90-原语与API/原语总表.md)

## 构建

环境：Windows x64、MSYS2 UCRT64、CMake ≥ 3.28、Ninja、SDL3、LuaJIT。

```powershell
# UCRT64 的外部依赖（另需 gcc / cmake / ninja）
pacman -S mingw-w64-ucrt-x86_64-sdl3 mingw-w64-ucrt-x86_64-luajit

$env:Path = "C:\msys64\ucrt64\bin;" + $env:Path
cmake --preset debug-with-deps
cmake --build --preset debug-with-deps
```

产物：

```text
build/debug-with-deps/bin/LuaWAG-Luminosa-ver0.3.0/LuaWAG-Lucis.exe
```

运行：

```powershell
.\build\debug-with-deps\bin\LuaWAG-Luminosa-ver0.3.0\LuaWAG-Lucis.exe --diagnostics
```

`Project` 自带的实机测试会在 120 帧后自动退出，并打印
`light_pool_project: N checks, M failures`；日志在 exe 同目录的 `engine.log`。

## 目录

| 路径 | 内容 |
|---|---|
| `src/` | C++20 引擎源码 |
| `runtime/Luminosa/` | 随引擎发布的脚本层：`WagLib` / `Lumi` / `Project` |
| `doc/` | 使用文档 |
| `probes/` | 探针 |
| `cmake/` | 构建配置 |
| `third_party/` | 随源码的第三方单文件库 |

## License

Apache-2.0，见 [LICENSE](LICENSE)。
