# RadianteHybridBench 建图和机位巡检

- **日期与范围**　2026-12-29，M2 之前的独立测试存档。只验证地图和自动化，未改动游戏渲染器。
- **基线**　工作区 HEAD `33fdb3f9`，运行 [M1c 全量 Run 52525277922](https://github.com/QLFY233/FirstPrinciple/actions/runs/52525277922) 的 `7d0170f8`，客户端 JAR SHA-256 为 `e6f745e9a7d0890af0bd958a7b5db309f8446862e273a2ca0d58ea2930586a90`。无新编译。
- **设备与管线**　MC 26.4.1、Fabric 0.20.1、RTX 5060 Laptop、驱动 617.14。已有 Flux 管线，1920×1080 输出，FG 关、FOV 70、HUD 隐藏，巡检用旁观模式。沿用自动曝光，未作线性光照或帧率验收。
- **文件**　[生成器](../../../tests/hybrid/bench/New-BenchPack.ps1)、[建图和采集](../../../tests/hybrid/bench/Invoke-Bench.ps1)、[机位与开关](../../../tests/hybrid/bench/README.md)、本记录和 [STATUS](../STATUS.md)。游戏、存档、图片均留本地。

## 本机 L2 结果

1. 使用本机启动脚本的临时隔离副本，复用库和客户端文件，将 gameDir 定向至 `results/bench/final/` 下的临时实例。脚本从空白世界启动两次，逐区传送后调用施工函数。重进后核实 `advance_time=false`、`advance_weather=false`、`spawn_mobs=false`、`random_tick_speed=0`。旧版 `doDaylightCycle` 不适用于这个客户端。
2. 8 区、15 机位，每站等待 80 客户端 tick 后截一帧。首轮发现色块遮挡、远处场景入镜与材质裁切，调整机位和背景。镜头外投影单独设台。最后加宽 d01、d02、d06 灰色地面以及 d05c 背景，四站单独复拍。
3. d02b 固定 2100，唯一变量为相机东侧柱子。拆柱后右侧长影消失，左侧参照块仍在原位，补柱后长影恢复。仅为目视判断，未对 Flux PNG 设像素阈值。
4. 23 项游戏内方块条件成立，包括四档水深、火把、天窗、单墙与双墙、颜色切换和跨区块柱拆补。d06 横移 160 帧到达终点，未作拖影定量判断。另做 4 组整面方块比较，d03 两侧墙与隔墙一致、地板与闭合屋顶一致、前后墙一致。Flux 暗室截图仍有细亮线，原因未定，保留用作后续定位。
5. 本地证据位于 `results/bench/`。建图日志在 `bench_20261229_220057_720/`，全机位初拍在 `bench_20261229_220228_016/`，最终原图在 `preview/`，汇总为 `overview.png`。开关、墙面与复拍日志为 `switches-stdout.log`、`polish-stdout.log`、`leaves-stdout.log`。

## 结论

- 地图和机位巡检通过。未运行 CI 或 PT 对照，本次未测性能。M2 游戏内 Hybrid 与 RenderLab 的对齐检查仍受本机 M1c JAR 限制。
- 交付到独立实例 `saves/RadianteHybridBench`。本地备份为 `results/bench/RadianteHybridBench.zip`。回退时退出游戏后将此新目录移出 saves 即可。代码基线 `33fdb3f9`，原有地形世界不变。
- 下一步待 M2 构建后用 d01 核实相机和几何方向，再用 d02b 做镜头外遮挡复测。
