# Radiante Hybrid 当前状态（L1 实时记录）

> 本文件是当前进度、已通过提交、阻塞项与下一步命令的唯一事实源。每次完成可验证步骤后更新。

## 总览

| 字段 | 当前值 |
|---|---|
| 当前里程碑 | `M0` ✅ · `M1a` ✅ · `M1b` ✅ · `M1c` ✅ · **`M2` ✅（检查点 #2 通过，下一步推进 `M3`）** |
| 当前任务 | `T01–T03b (M0)` ✅ · `T04 (M1a)` ✅ · `T05–T07 (M1b)` ✅ · `T08 (M1c)` ✅ · `T09–T11 (M2)` ✅ |
| 开发仓库 / 分支 | `QLFY233/FirstPrinciple`（公开，所有者于 2026-12-29 授权） / `hybrid/dev` |
| 上游锁定基线 | `Gabrieli2806/Radiante` @ `mc/26.4` (`8dfb2a7ed42e5d85160aebf2b907ea65d414aa47`) |
| 最后通过的轻量 RenderLab CI | Run [`52658509291`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52658509291) · SHA `183817883fff69e353bad02118cf9b75ae1d9cbe`（`1m 55s`，L0 + L1 全绿） |
| 最后通过的全量 Fabric CI | Run [`52661474558`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52661474558) · SHA `837f0d75f5280d00febf17b52b90f7bc2e658647`（`14m 41s`，L0 + L2 全绿） |
| 可回退基线 | `837f0d75f5280d00febf17b52b90f7bc2e658647`（M2 验收通过） / `7d0170f8b6cf7371d3a7c97f2bde7a42d646c6eb`（M1c 通过） / `3e6923bbb7ee2c867b9aadb30fbed21330592acf`（M0） / `8dfb2a7ed42e5d85160aebf2b907ea65d414aa47`（纯净上游） |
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

## 当前阻塞 / 未验证项（BLOCKED / NOT RUN）

- `dlss_xess_presets (L2)`: JAR 默认不含可选 `dlss` / `libxess.dll` 二进制，离线实测仅覆盖 `rt_nrd_fsr` 与 `rt_nrd`；如需 DLSS RR/SR 实机对照，需先按需下载官方组件。
- `voxy_mc_26_4`: Voxy 尚无 MC 26.4.1 发布版本，M7 前复查。

## 下一步建议

1. **推进 M3（实体、植被/双面镂空、玻璃与水体透明层 + Reverse-Z 深度）**：
   - 在 `HybridModule` 中补齐实体（生物/玩家/掉落物/方块实体）与手持物品 BDA 光栅化；
   - 实现独立半透明前向/水体 Pass（覆盖 `RadianteHybridBench` 的 `d05` 1/2/4/8 格水深吸收折射、`d05b` 单层/叠层染色玻璃着色、透射阴影与 `d06` 细杆平滑横移 `motion_vector` 稳定性）；
   - 将 G-buffer 深度升级为 Reverse-Z `D32_SFLOAT`（`near=1.0, far=0.0`, `GREATER_OR_EQUAL`）提升远景精度。
