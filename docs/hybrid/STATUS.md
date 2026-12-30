# Radiante Hybrid 当前状态（L1 实时记录）

> 本文件是当前进度、已通过提交、阻塞项与下一步命令的唯一事实源。每次完成可验证步骤后更新。

## 总览

| 字段 | 当前值 |
|---|---|
| 当前里程碑 | `M0` ✅ · `M1a` ✅ · `M1b` ✅ · `M1c` ✅ · `M2` ✅ · **`M3a` ✅ · `M3b` ✅ · `M3c` ✅ · `M3d` 设置和原生实测通过，DLSS 对照待补** |
| 当前任务 | `T01–T17 (M0–M3)` ✅ · **下一步补齐 M3d DLSS 对照，再进入 `M4`（日月与室内直接光：RT 软影、发光面代理、分簇灯与手持灯）** |
| 成品目标 | Hybrid 默认最高画质，可调性能与风格 · RTX 5060 Laptop · 原生 1080p · RD=12 · 关 FG 真实平均 **≥ 100 FPS**（完整画面待验收，见[预算](guides/architecture-and-pipeline.md)与[采样规则](guides/renderlab-and-testing.md)） |
| 开发仓库 / 分支 | `QLFY233/FirstPrinciple`（公开，所有者于 2026-12-29 授权） / `hybrid/dev` |
| 上游锁定基线 | `Gabrieli2806/Radiante` @ `mc/26.4` (`8dfb2a7ed42e5d85160aebf2b907ea65d414aa47`) |
| 最后通过的轻量 RenderLab CI | Run [`52673976796`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52673976796) · SHA `7b27dc74eda9d22fdcdd66d4eb633834ad9e7052`（`2m 10s`，L0 全绿） |
| 最后通过的全量 Fabric CI | Run [`52723111239`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52723111239) · SHA `3f38bc6f0f4bd9f111a8e843fb0f0c6caa0dcaeb`（`11m 59s`，L0 + L2 全绿） |
| 可回退基线 | `0750471f6e70355e1a7943d647e29948437ecd39`（M3 全部通过 + 7 项实机体验修复） / `e1aacb557dfe902ff8887bc990da9e315e87d209`（M3c T17 通过） / `92912ae30d4bc5cc6b5db893a03ff766009f3482`（M3c T16 通过） / `11860d47918eb02e05a9eb70f563b0a6550309e4`（M3b 全部通过） / `7b27dc74eda9d22fdcdd66d4eb633834ad9e7052`（M3a 全部通过） / `837f0d75f5280d00febf17b52b90f7bc2e658647`（M2 验收通过） / `8dfb2a7ed42e5d85160aebf2b907ea65d414aa47`（纯净上游） |
| 本机测试硬件 | Win11 26300 · Ryzen 9 7845HX · 16 GB RAM · **RTX 5060 Laptop GPU**（API `1.4.351`, drv `617.14`, `7899 MiB` VRAM, budget `7131 MiB`, `timestampPeriod 1.0 ns`, RayQuery/AS/BDA 全支持）+ AMD Radeon 610M · Vulkan Loader `1.4.341.0` · Java `25.0.1 LTS` |
| 最后更新日期 | `2026-12-30` |

## 进度清单

### M0（云构建与上游基线）
- [x] **T01–T03b**：仓库与 4 层文档初始化、Run `52511990287` 首编校验、Voxy 26.4.1 调研、独立实例 `E:\FirstPrinciple_MC` 采集 1080p 关 FG 的 PT（Native `20.5 fps`）与 Flux（Native `113.9 fps`）基线；详见 [M0](experiments/20261229-M0-ci-and-baseline.md) 与 [T03b](experiments/20261229-M0-T03b-local-mc-baseline.md)。

### M1a / M1b / M1c（无 JVM `hybrid_core`、RenderLab 与真实 MC `.rlscene` 回放）
- [x] **T04 (M1a)**：`hybrid_core` + `renderlab.exe`（`/MT` 仅导入 `KERNEL32.dll`）+ 轻量 CI（`~1m 50s`）；详见 [M1a](experiments/20261229-M1a-renderlab-and-ci.md)。
- [x] **T05–T07 (M1b)**：同源几何 G-buffer + BLAS/TLAS Ray Query 太阳阴影 + `compare` 自动回归（解析深度误差 `1.192e-7`，镜头外柱拆补深度 0 变化、阴影变化 `15.08%`）；详见 [M1b](experiments/20261229-M1b-gbuffer-rayquery-shadow.md)。
- [x] **T08 (M1c)**：`.rlscene` v1 契约 + Radiante 抓取导出器 + 脱离 MC 180 帧真实区块回放（165 区块段 / 336,500 三角形，RTX 5060 `720p` GPU P50 `1.99 ms`）；详见 [M1c](experiments/20261229-M1c-rlscene-and-real-chunk-replay.md)。
- [x] **独立光影测试世界**：[RadianteHybridBench](../../tests/hybrid/bench/README.md)（8 区 15 机位 + 自动脚本），已定位 Flux `d03b` 暗室墙角细亮线精确根因（`sun.comp:25` 背光哨兵误为 `0.0` + `sun_settle.comp:58` 半分辨率引导串扰）；详见 [建图实验](experiments/20261229-hybrid-bench.md)。

### M2（游戏内 `HybridModule` 最小闭环与检查点 #2）
- [x] **T09–T11 游戏内 Hybrid 渲染路径**：
  - `prismrt` 正式链接 `hybrid_core`；新增独立 `HybridModule`（`0` 输入 / `5` 输出）、零拷贝 BDA G-buffer、共享 `hybrid_lighting.glsl` + 距离自适应法线/视向回拉阴影偏置、`hybrid.yaml`、`PresetAssembly` / `Pipeline` / UI `Tracer` / 三语 `lang/*.json`（1,106 键零差异）及 `PresetAssemblyTest`。
  - 全量 CI Run `52661474558`（`14m 41s`）全绿通过原生测试与上游四大单测；修复游戏内 Y 轴底部原点对齐与离线 `HybridCapture` 1:1 视角对齐。
  - **`RadianteHybridBench` 实机验收**：`d01` 正向与 RenderLab 离线回放 1:1 一致，`d02b` 镜头外拆/补柱通过，**`d03b` 暗室 `sun_vis` 100% 纯黑（0 像素漏光）**，`d04`/`d05c`/`d06` 与 Hybrid + FSR3、Flux、PT 切换全绿。
  - **检查点 #2（`RadianteM0Terrain` `1920×1080` `RD=12` 关 FG）**：Hybrid Native（开 Ray Query 阴影）实测 **`310.6 FPS`（GPU `2.44 ms`，VRAM `905 MB`）**，对比同局 Flux Native `113.8 FPS`（GPU `7.96 ms`）与 M0 PT Native `20.5 FPS`（GPU `48.57 ms`）；1080p 全屏阴影净增量仅 **`0.13 ms`**。详见 [M2 实验记录](experiments/20261230-M2-hybrid-module-and-checkpoint2.md)。

- [x] **M3d 设置和采集** 默认画面回归、重启持久化、三维度六段原生测试通过。见[实验记录](experiments/20261230-M3d.md)和[运行说明](../../tests/hybrid/perf/README.md)。

## 当前阻塞 / 未验证项（BLOCKED / NOT RUN）

- M3d DLSS SR Quality 已离线配置，采集中断，待允许启动游戏后补测。RR 和 XeSS 未验证。
- `voxy_mc_26_4`: Voxy 尚无 MC 26.4.1 发布版本，M7 前复查。

## 下一步 · M4（日月与室内直接光）

在 `3f38bc6f` 补齐 DLSS 对照后进入 **M4**（见[路线图](guides/roadmap-and-compliance.md)）：先用硬影验局部灯能量和遮挡（发光面代理、分簇灯、手持灯、RT 局部阴影与开灯/拆墙/移动灯首有效帧响应），再逐项加入缓存、RT 软影和降噪。
