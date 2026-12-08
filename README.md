# 零～刺青之声～ 简体中文版 PS Vita 移植（非官方）

这是 [ReiPan-SimplifiedChinese](https://github.com/kasumi-ko/ReiPan-SimplifiedChinese) 的 PS Vita 非官方移植，放在本仓库的 `vita` 分支：

- ReiPan-SimplifiedChinese 由 kasumi-ko 维护，上游是 [Mikompilation/ReiPan](https://github.com/Mikompilation/ReiPan)；
- 许可证为 AGPL-3.0，见 [LICENSE](LICENSE) 和 [vita/NOTICE.txt](vita/NOTICE.txt)；
- 本项目不是上述项目的官方发布，也不包含任何游戏数据，需要自备光盘镜像；
- Windows 版的说明见 [ReiPan-SimplifiedChinese 的 README](https://github.com/kasumi-ko/ReiPan-SimplifiedChinese#readme)。

做法参考 [ICO-Vita](https://github.com/Rinnegatamante/ICO-Vita)：游戏逻辑和 PS2 SDK 层直接用 ReiPan 的源码编译成 ARM 原生代码，只替换桌面端专用的部分。SDL_GPU 渲染器换成基于 [vitaGL](https://github.com/Rinnegatamante/vitaGL) 的实现，ImGui/RmlUi 菜单换回游戏原版菜单。

## 现状

- 整个游戏可以正常游玩：3D 场景、镜子、取景器和照片、相册、菜单、过场动画、声音都已经可以使用。
- 锁定 30 帧（与 PS2 原版相同）。渲染前端在核心 2，GL 提交在核心 1，后台线程避开游戏主线程所在的核心 0；如果系统允许，也会用到核心 3。
- 菜单和提示里的按键图标使用 PS 风格（✕ ○ △ □）。
- 气泡、LiveArea 背景和启动图标用游戏封面制作。

## 按键

| Vita | 功能 |
| --- | --- |
| ○ | 确认、调查、拍照 |
| ✕ | 返回 / 取消，固有能力 |
| △ | 举起 / 放下相机，相册和照片菜单中删除照片 |
| □ | 跑步 |
| 十字键左右 | 取景器中切换胶卷 |
| 左摇杆 | 移动；取景器中瞄准 |
| L / R | 与 PS2 的 L1 / R1 相同 |
| START | 暂停菜单 |

## 安装

1. 安装 `libshacccg.suprx`（vitaGL 运行时编译着色器需要），方法见 [这篇指南](https://samilops2.gitbook.io/vita-troubleshooting-guide/shader-compiler/extract-libshacccg.suprx)。
2. 建议安装 [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker)，可以多用一个 CPU 核心和更多内存。
3. **建议超频到 500 MHz 以获得最佳体验。** 游戏启动时会把 CPU 设为系统允许的最高频率 444 MHz；要到 500 MHz，需要用超频插件（例如 [PSVshell](https://github.com/Electry/PSVshell)）为本游戏设置 500 MHz。
4. 安装 VPK（在 [Releases](../../releases) 页面下载）。
5. 把扑家汉化组的日版汉化 ISO（SLPS-25544）放到 `ux0:data/zero3chs/binary/`。可以放解包后的文件（`IMG_BD.BIN`、`ZERO3.FHD`、`SLPS_255.44` 等），也可以直接放整个 ISO，命名为 `zero3.iso`。
6. 存档写在 `ux0:data/Mikompilation/ReiPan-CHS/`，日志是同一目录下的 `reipan.log`（正式版只记录警告和错误）。

## 编译（Windows + Docker Desktop）

1. 编译一次过场动画用的 FFmpeg（只含 MPEG-2 解码器和 swscale，装到 `vita/deps/ffmpeg`；vitasdk 自带的 libavcodec 没有 MPEG-2 解码器）。不做这一步也能编译，只是过场动画只有声音没有画面。在仓库根目录执行：

   ```bash
   docker run --rm -v "%cd%:/src" -w /src/vita vitasdk/vitasdk:latest sh scripts/build_ffmpeg.sh
   ```

2. 编译 VPK（在仓库根目录执行）：

   ```bash
   vita\build.cmd
   ```

   产物是 `vita/build/ReiPanVita.vpk`。

默认编译的是正式版（`VITA_FINAL=ON`）：不读调试开关文件、不做性能计时、日志只记录警告和错误。需要测性能时，用 `-DVITA_FINAL=OFF` 重新配置，日志里每 2 秒会输出一次各核心的耗时。

### 重新生成气泡和 LiveArea 图片

图片由 `vita/assets/cover.webp` 生成，结果放在 `vita/sce_sys/`（Vita 要求 8 位索引色 PNG）。在 `vita/` 目录执行：

```powershell
.\scripts\make_livearea.ps1 -Cover (Resolve-Path assets\cover.webp).Path -OutDir (Join-Path (Get-Location) 'sce_sys')
```

## 目录

| 路径 | 内容 |
| --- | --- |
| `src/` | ReiPan 的游戏代码，带有 Vita 需要的修改（用 `REIPAN_VITA` 区分），例如 32 位指针布局、IOP 内存、按键布局 |
| `vita/src/vita_boot.cpp` | 堆大小、CPU/GPU 频率、数据目录、查找游戏文件、后台线程的核心分配 |
| `vita/src/vita_renderer.cpp` | vitaGL 初始化、每帧呈现、场景渲染目标、性能报告 |
| `vita/src/vita_rft.cpp` | 渲染前端线程（核心 2）：游戏线程的渲染调用排队到这里执行 |
| `vita/src/vita_glrt.cpp` | GL 提交线程（核心 1） |
| `vita/src/vita_draw2d.cpp` | 2D 绘制、纹理缓存、GS 寄存器状态 |
| `vita/src/vita_draw3d*.cpp` | 3D 网格、常驻网格、光照、影子、镜面 |
| `vita/tools/gen_stubs.py` | 为尚未实现的渲染器和 UI 接口生成空实现，保证能链接通过 |
| `vita/sce_sys/` | 气泡和 LiveArea 图片 |

## 致谢

感谢 Mikompilation 及 [ReiPan](https://github.com/Mikompilation/ReiPan) 的所有贡献者、kasumi-ko 的简体中文适配、扑家汉化组的汉化工作，以及 Rinnegatamante 的 vitaGL 和 ICO-Vita。

## 版权

《零～刺青之声～ / Fatal Frame III: The Tormented》原版作品的版权署名包括 TECMO, LTD.。《零》系列及相关名称、角色、美术、音乐和程序代码的权利属于 KOEI TECMO GAMES CO., LTD. 及其他权利人。“PlayStation”和“PS Vita”是 Sony Interactive Entertainment Inc. 的注册商标或商标。

气泡和 LiveArea 图片取自游戏封面（© TECMO, LTD. 2005），仅用于标识本移植所对应的游戏。

开源移植代码采用 [GNU Affero General Public License v3.0](LICENSE) 许可。扑家汉化组的汉化文本与资源保留原团队署名，运行所需的 ISO 与光盘数据请自行准备。
