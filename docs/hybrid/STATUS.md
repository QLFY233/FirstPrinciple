# Radiante Hybrid 当前状态（L1 实时记录）

> 本文件是当前进度、已通过提交、阻塞项与下一步命令的唯一事实源。每次完成可验证步骤后更新。

## 总览

| 字段 | 当前值 |
|---|---|
| 当前里程碑 | `M0` ✅ · `M1a` ✅ · `M1b` ✅（下一步推进 `M1c / T08`） |
| 当前任务 | `T01` ✅ · `T02` ✅ · `T03a` ✅ · `T03b` ✅ · `T04 (M1a)` ✅ · `T05/T06/T07 (M1b)` ✅ |
| 开发仓库 / 分支 | `QLFY233/FirstPrinciple`（公开，所有者于 2026-12-29 授权） / `hybrid/dev` |
| 上游锁定基线 | `Gabrieli2806/Radiante` @ `mc/26.4` (`8dfb2a7ed42e5d85160aebf2b907ea65d414aa47`) |
| 最后通过的轻量 RenderLab CI | Run [`52522259893`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52522259893) · SHA `6c14302c1057d3b7ae645d87b235974bcc1945be`（`1m 49s` 缓存命中，L0 + L1 全绿） |
| 最后通过的全量 Fabric CI | Run [`52511990287`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52511990287) · SHA `3e6923bbb7ee2c867b9aadb30fbed21330592acf`（`29m 15s` 冷编，L0 全绿） |
| 可回退基线 | `6c14302c1057d3b7ae645d87b235974bcc1945be`（M1b 通过） / `623cb267fb6a3d060753cf1de7f1901ca6250f8b`（M1a 通过） / `3e6923bbb7ee2c867b9aadb30fbed21330592acf`（M0 全量 CI） / `8dfb2a7ed42e5d85160aebf2b907ea65d414aa47`（纯净上游） |
| 本机测试硬件 | Win11 26300 · Ryzen 9 7845HX · 16 GB RAM · **RTX 5060 Laptop GPU**（API `1.4.351`, drv `617.14`, `7899 MiB` VRAM, budget `7131 MiB`, `timestampPeriod 1.0 ns`, RayQuery/AS/BDA 全支持）+ AMD Radeon 610M · Vulkan Loader `1.4.341.0` · Java `25.0.1 LTS` |
| 最后更新日期 | `2026-12-29` |

## 进度清单

### M0（云构建与上游基线）
- [x] **T01 基线初始化**：克隆 `mc/26.4`，建分支 `hybrid/dev`，隔离 `build.yml`，安装 `hybrid-windows.yml`，搭建 4 层文档与 `upstream-lock.json`。
- [x] **T02 首次云构建与产物校验**：Run `52511990287` 全部 11 步绿灯通过；下载 `radiante-fabric-1.4.0+26.4.1.jar` 并本地通过 SHA-256 校验（`b306909d...`，内嵌 `prismrt.dll` SHA-256 `03980e99...`）；详见 [M0 实验记录](experiments/20261229-M0-ci-and-baseline.md)。
- [x] **T03a 本机硬件与 Voxy 调查**：本机为 RTX 5060 Laptop 8 GB VRAM；Modrinth API 实查 Voxy 最新为 `0.2.21-beta`（仅 MC `26.3` Fabric，ARR 许可），尚无 MC `26.4.1` 版本，主线保留 DH `3.4.1-26.4` 与关闭远景路径。
- [x] **T03b 本机独立 Fabric 26.4.1 实例实机加载**：通过无启动器脚本在 `E:\FirstPrinciple_MC` 独立实例完成冷启与热缓存两轮实机自动验证（退出码 `0`）；解包 `prismrt.dll` SHA-256（`03980e99...`）与 Run `52511990287` 完全一致，Vulkan 正确选中 RTX 5060 独显（驱动 `1.4.351 NVIDIA 617.14`），零着色器编译错误；在 `1920x1080`、RD=12、**关 FG** 下测得 PT（FSR3 Ultra Perf `100.2 fps` / Quality `40.5 fps` / Native `20.5 fps`）与 Flux（Ultra Perf `280.6 fps` / Quality `186.3 fps` / Native `113.9 fps`）基线；DLSS/XeSS 预设因未下载可选 DLL 标 `BLOCKED`。详见 [T03b 实机基线记录](experiments/20261229-M0-T03b-local-mc-baseline.md)。

### M1a（无 JVM `hybrid_core` 与 RenderLab 离屏宿主）
- [x] **T04 `hybrid_core` 骨架、`renderlab.exe` 与轻量 CI**：
  - 建立零 JVM/JNI/MC/窗口/交换链依赖的 `native/src/hybrid_core/`、`native/src/tools/renderlab/` 与 `native/src/shader/world/hybrid/`，支持 CMake 独立构建（`PRISM_BUILD_PRISM=OFF`，静态 `/MT` 运行库，PE 仅导入 `KERNEL32.dll`）。
  - 新增 `.github/workflows/renderlab-windows.yml`（含 Vulkan SDK 与 CMake 构建缓存），Run `52519660419` 冷编 **`1m 56s`** 全绿（同步为 `hybrid-windows.yml` 补充 Gradle/Loom 缓存）。
  - 本机 RTX 5060 实跑 `renderlab.exe doctor` 与 `1280x720 × 10` 帧离屏三角形渲染（GPU P50 `0.2654 ms`，100% 确定性）。详见 [M1a 实验记录](experiments/20261229-M1a-renderlab-and-ci.md)。

### M1b（共享几何 G-buffer、BLAS/TLAS Ray Query 太阳阴影与对比工具）
- [x] **T05 / T06 / T07 同源几何 G-buffer + 硬件 Ray Query 阴影 + `compare` CLI**：
  - Run `52522259893`（`6c14302c`）在 **`1m 49s`** 内编译并全绿通过 L0 CPU 单测、PE 导入校验（仅 `KERNEL32.dll`）与 6/6 SHA-256 校验；期间首轮实测通过 T05 解析深度立即定位并修复了 Y 翻转投影下的 `frontFace` 绕序问题。
  - **T05 (`single-block`)**：中心像素解析深度误差 **`1.192e-7`**（1 ULP FP32，`matId=2` 精确匹配）。
  - **T06 (`room`)**：Raster G-buffer 与 BLAS/TLAS 共享同一 `VkBuffer`；镜头外遮挡柱移除对比（`pillar.present=false`）实现 **深度变化 `0` 像素、MaterialID 失配 `0` 像素、太阳阴影变化 `138,996` 像素（`15.08%`）**；视锥内拆墙（`wall.present=false`）同时改变几何与阴影，并在 `--profile regression --expect-same-geometry` 下返回退出码 `5` 精准拦截。
  - **T07 (`compare` / `--config` / `--set`)**：自比与 `--config` + `--set` 覆盖均 `0` 像素差异，未知键返回退出码 `2`。详见 [M1b 实验记录](experiments/20261229-M1b-gbuffer-rayquery-shadow.md)。

## 当前阻塞 / 未验证项（BLOCKED / NOT RUN）

- `dlss_xess_presets (L2)`: JAR 默认不含可选 `dlss` / `libxess.dll` 二进制，离线实测仅覆盖 `rt_nrd_fsr` 与 `rt_nrd`；如需 DLSS RR/SR 对照基线，需先按需下载官方组件。
- `hybrid_windows_full_ci_regression`: M1a 与 M1b 均通过轻量 `renderlab-windows.yml` 快速迭代；在 M1c 接入 Radiante 抓取导出器（触碰 Prism/Java 代码）时同步触发全量 `hybrid-windows.yml` 验证全量构建、Gradle/Loom 缓存、`ModuleLayoutTest`/`PresetAssemblyTest`/`MixinTargetsTest` 与 `native_tests`。
- `voxy_mc_26_4`: Voxy 尚无 MC 26.4.1 发布版本，M7 前复查。

## 下一步建议

1. **推进 M1c（T08 真实区块抓取与 `.rlscene` v1 离线回放）**：
   - 在 `hybrid_core` / `renderlab` 实现 `.rlscene` v1 读取、校验、共享几何加载与 180 帧相机轨迹离线回放（顺带将 `m1b_sun_shadow.comp` 全局原子计数改为 subgroup/workgroup 规约以消除 3.8 ms 原子竞争）。
   - 在 Radiante 中挂接最小侵入的 `.rlscene` v1 抓取命令 / `DevAutomation` 钩子，触发一次全量 `hybrid-windows.yml`，在 `E:\FirstPrinciple_MC` 上自动抓取真实 MC 26.4.1 区块并在 RenderLab 中完成离线回放验收。
