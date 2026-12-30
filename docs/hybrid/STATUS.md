# Radiante Hybrid 当前状态（L1 实时记录）

> 本文件是当前进度、已通过提交、阻塞项与下一步命令的唯一事实源。每次完成可验证步骤后更新。

## 总览

| 字段 | 当前值 |
|---|---|
| 当前里程碑 | `M0` ✅ · `M1a` ✅ · `M1b` ✅ · `M1c` ✅（下一步推进 `M2 / T09–T11`） |
| 当前任务 | `T01` ✅ · `T02` ✅ · `T03a` ✅ · `T03b` ✅ · `T04 (M1a)` ✅ · `T05–T07 (M1b)` ✅ · `T08 (M1c)` ✅ |
| 开发仓库 / 分支 | `QLFY233/FirstPrinciple`（公开，所有者于 2026-12-29 授权） / `hybrid/dev` |
| 上游锁定基线 | `Gabrieli2806/Radiante` @ `mc/26.4` (`8dfb2a7ed42e5d85160aebf2b907ea65d414aa47`) |
| 最后通过的轻量 RenderLab CI | Run [`52525269852`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52525269852) · SHA `7d0170f8b6cf7371d3a7c97f2bde7a42d646c6eb`（`~1m 50s`，L0 + L1 180 帧全绿） |
| 最后通过的全量 Fabric CI | Run [`52525277922`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52525277922) · SHA `7d0170f8b6cf7371d3a7c97f2bde7a42d646c6eb`（`17m 22s`，L0 + L2 真实区块抓取全绿） |
| 可回退基线 | `7d0170f8b6cf7371d3a7c97f2bde7a42d646c6eb`（M1c 全量 CI + 实机抓取/回放通过） / `6c14302c1057d3b7ae645d87b235974bcc1945be`（M1b） / `3e6923bbb7ee2c867b9aadb30fbed21330592acf`（M0） / `8dfb2a7ed42e5d85160aebf2b907ea65d414aa47`（纯净上游） |
| 本机测试硬件 | Win11 26300 · Ryzen 9 7845HX · 16 GB RAM · **RTX 5060 Laptop GPU**（API `1.4.351`, drv `617.14`, `7899 MiB` VRAM, budget `7131 MiB`, `timestampPeriod 1.0 ns`, RayQuery/AS/BDA 全支持）+ AMD Radeon 610M · Vulkan Loader `1.4.341.0` · Java `25.0.1 LTS` |
| 最后更新日期 | `2026-12-29` |

## 进度清单

### M0（云构建与上游基线）
- [x] **T01 基线初始化**：克隆 `mc/26.4`，建分支 `hybrid/dev`，隔离 `build.yml`，安装 `hybrid-windows.yml`，搭建 4 层文档与 `upstream-lock.json`。
- [x] **T02 首次云构建与产物校验**：Run `52511990287` 全绿通过，本地核验 JAR 与 `prismrt.dll` SHA-256；详见 [M0 实验记录](experiments/20261229-M0-ci-and-baseline.md)。
- [x] **T03a 本机硬件与 Voxy 调查**：RTX 5060 8 GB VRAM；Voxy 尚无 MC 26.4.1 版本，主线保留 DH 与无远景路径。
- [x] **T03b 本机独立 Fabric 26.4.1 实例实机加载**：无启动器自动采集 1080p 关 FG 的 PT（Native `20.5 fps` / FSR3 Quality `40.5 fps`）与 Flux（Native `113.9 fps` / Quality `186.3 fps`）基线；详见 [T03b 实机基线记录](experiments/20261229-M0-T03b-local-mc-baseline.md)。

### M1a（无 JVM `hybrid_core` 与 RenderLab 离屏宿主）
- [x] **T04 `hybrid_core` 骨架、`renderlab.exe` 与轻量 CI**：Run `52519660419`（`1m 56s`），PE 仅导入 `KERNEL32.dll`，本机 RTX 5060 通过 `doctor` 与离屏三角形确定性验收；详见 [M1a 实验记录](experiments/20261229-M1a-renderlab-and-ci.md)。

### M1b（共享几何 G-buffer、BLAS/TLAS Ray Query 太阳阴影与对比工具）
- [x] **T05 / T06 / T07**：Run `52522259893`（`1m 49s`）；`single-block` 解析深度误差 `1.192e-7`；`room` 镜头外遮挡柱移除实现深度/材质 `0` 变化而阴影变化 `15.08%`，视锥内拆墙触发 `regression` 退出码 `5`；详见 [M1b 实验记录](experiments/20261229-M1b-gbuffer-rayquery-shadow.md)。

### M1c（`.rlscene` v1 契约、真实 MC 区块抓取与离线 180 帧回放）
- [x] **T08 `.rlscene` v1 + 真实 MC 26.4.1 区块抓取与脱离 MC 回放**：
  - 双 CI 全绿：轻量 Run `52525269852` + 全量 Run `52525277922`（`17m 22s`，原生测试与上游 Java 四大单测全绿）。
  - 本机独立 MC 26.4.1 自动抓取 `RadianteM0Terrain` **165 个真实区块段（336,500 三角形）**、`2048×2048` 材质图集、`368` 个 SHA-256 缓冲（`72.42 MB`）及 `18` 条实时 `/fill` 拆/补柱子 `section.patch` 事件。
  - 关闭 MC 后 `renderlab.exe validate` 与 `replay` 180 帧全绿跑通，RTX 5060（`1280x720`，关 FG）实测 **`gpu_total P50 = 1.9938 ms`（`as_build 0.0723` / `gbuffer 0.5234` / `sun_ray_query 1.3471` ms）**，累计追踪 5072 万条硬件阴影射线；workgroup 原子规约使阴影 Pass 较 M1b 提速 >2×。
  - 视觉对比捕获 `RadianteRenderer.toRendererView()` 的 `diag(-1, 1, -1)` 180° 约定差异，已纳入 M2 同步修复。详见 [M1c 实验记录](experiments/20261229-M1c-rlscene-and-real-chunk-replay.md)。

### 独立光影测试世界

- [RadianteHybridBench](../../tests/hybrid/bench/README.md) 已装入本机独立实例，进图输入 `/function bench:menu`。M1c Flux 关 FG 完成 8 区、15 机位巡检与拆补柱复测。暗室墙角有细亮线，墙面方块对照通过，原因待定位。M2 对齐先用 d01、d02b。详见[建图实验](experiments/20261229-hybrid-bench.md)。

## 当前阻塞 / 未验证项（BLOCKED / NOT RUN）

- `dlss_xess_presets (L2)`: JAR 默认不含可选 `dlss` / `libxess.dll` 二进制，离线实测仅覆盖 `rt_nrd_fsr` 与 `rt_nrd`；如需 DLSS RR/SR 实机对照，需先按需下载官方组件。
- `voxy_mc_26_4`: Voxy 尚无 MC 26.4.1 发布版本，M7 前复查。

## 下一步建议

1. **推进 M2（T09 / T10 / T11：游戏内 `HybridModule` 最小闭环）**：
   - 并行实现 Native/Shader（`hybrid_core` 链接至 `prismrt`、共享 `hybrid_lighting.glsl`、零拷贝 BDA 顶点拉取 `hybrid_gbuffer`、`hybrid_lighting.comp` 输出 5 张上游契约图、`HybridModule` 注册、`hybrid_capture.cpp` 修复 `diag(-1,1,-1)` 视图还原）与 Java 装配/UI/测试（`hybrid.yaml`、`PresetAssembly`、`PipelineBuild`、`SettingsUpscalerRows`、三语 `lang` 同步、`DevAutomation` `pipe=renderer:hybrid`、`PresetAssemblyTest`）。
   - 全量 `hybrid-windows.yml` 过检后，在 `E:\FirstPrinciple_MC` 上完成 PT / Flux / Hybrid 切换、固定机位与 RenderLab 1:1 对齐及关 FG 耗时对比（检查点 #2）。
