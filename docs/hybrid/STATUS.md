# Radiante Hybrid 当前状态（L1 实时记录）

> 本文件是当前进度、已通过提交、阻塞项与下一步命令的唯一事实源。每次完成可验证步骤后更新。

## 总览

| 字段 | 当前值 |
|---|---|
| 当前里程碑 | `M1a` 已完成（可推进 `M1b / T05`）；`M0` 剩余 `T03b` 游戏实机加载待收口 |
| 当前任务 | `T01` ✅ · `T02` ✅ · `T03a` ✅ · `T03b` ⏳（待 MC 26.4.1 实机） · `T04 (M1a)` ✅ |
| 开发仓库 / 分支 | `QLFY233/FirstPrinciple`（公开，所有者于 2026-12-29 授权） / `hybrid/dev` |
| 上游锁定基线 | `Gabrieli2806/Radiante` @ `mc/26.4` (`8dfb2a7ed42e5d85160aebf2b907ea65d414aa47`) |
| 最后通过的轻量 RenderLab CI | Run [`52519660419`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52519660419) · SHA `623cb267fb6a3d060753cf1de7f1901ca6250f8b`（`1m 56s` 冷编，L0 + L1 全绿） |
| 最后通过的全量 Fabric CI | Run [`52511990287`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52511990287) · SHA `3e6923bbb7ee2c867b9aadb30fbed21330592acf`（`29m 15s` 冷编，L0 全绿） |
| 可回退基线 | `623cb267fb6a3d060753cf1de7f1901ca6250f8b`（M1a 通过） / `3e6923bbb7ee2c867b9aadb30fbed21330592acf`（M0 全量 CI） / `8dfb2a7ed42e5d85160aebf2b907ea65d414aa47`（纯净上游） |
| 本机测试硬件 | Win11 26300 · Ryzen 9 7845HX · 16 GB RAM · **RTX 5060 Laptop GPU**（API `1.4.351`, drv `617.14`, `7899 MiB` VRAM, budget `7131 MiB`, `timestampPeriod 1.0 ns`, RayQuery/AS/BDA 全支持）+ AMD Radeon 610M · Vulkan Loader `1.4.341.0` · Java `25.0.1 LTS` |
| 最后更新日期 | `2026-12-29` |

## 进度清单

### M0（云构建与上游基线）
- [x] **T01 基线初始化**：克隆 `mc/26.4`，建分支 `hybrid/dev`，隔离 `build.yml`，安装 `hybrid-windows.yml`，搭建 4 层文档与 `upstream-lock.json`。
- [x] **T02 首次云构建与产物校验**：Run `52511990287` 全部 11 步绿灯通过；下载 `radiante-fabric-1.4.0+26.4.1.jar` 并本地通过 SHA-256 校验（`b306909d...`，内嵌 `prismrt.dll` SHA-256 `03980e99...`）；详见 [M0 实验记录](experiments/20261229-M0-ci-and-baseline.md)。
- [x] **T03a 本机硬件与 Voxy 调查**：本机为 RTX 5060 Laptop 8 GB VRAM；Modrinth API 实查 Voxy 最新为 `0.2.21-beta`（仅 MC `26.3` Fabric，ARR 许可），尚无 MC `26.4.1` 版本，主线保留 DH `3.4.1-26.4` 与关闭远景路径。
- [ ] **T03b 本机独立 Fabric 26.4.1 实例实机加载**：将已校验 JAR 放入独立测试实例 `mods/`，进入测试存档，验证本次 `prismrt.dll` 生效并记录可用预设与 PT/Flux 基线（关 FG）。

### M1a（无 JVM `hybrid_core` 与 RenderLab 离屏宿主）
- [x] **T04 `hybrid_core` 骨架、`renderlab.exe` 与轻量 CI**：
  - 建立零 JVM/JNI/MC/窗口/交换链依赖的 `native/src/hybrid_core/`、`native/src/tools/renderlab/` 与 `native/src/shader/world/hybrid/`，支持 CMake 独立构建（`PRISM_BUILD_PRISM=OFF`，静态 `/MT` 运行库，PE 仅导入 `KERNEL32.dll`）。
  - 新增 `.github/workflows/renderlab-windows.yml`（含 Vulkan SDK 与 CMake 构建缓存），Run `52519660419` 冷编 **`1m 56s`** 全绿（同步为 `hybrid-windows.yml` 补充 Gradle/Loom 缓存）。
  - 本机 RTX 5060 实跑 `renderlab.exe doctor`（退出码 `0`，实测 `VK_EXT_memory_budget`、Ray Query/AS/BDA、64-bit GPU 时间戳）与 `1280x720 × 10` 帧离屏三角形渲染（GPU 总耗时 P50 `0.2654 ms`，像素与 PNG SHA-256 重复运行 100% 一致）；无 RT 环境的 runner 上正确返回退出码 `3` + `BLOCKED` JSON。详见 [M1a 实验记录](experiments/20261229-M1a-renderlab-and-ci.md)。

## 当前阻塞 / 未验证项（BLOCKED / NOT RUN）

- `local_game_test (L2 / T03b)`: `radiante-fabric-1.4.0+26.4.1.jar` 已下载校验在 `downloads/52511990287/hybrid-win64-3e6923bbb7ee2c867b9aadb30fbed21330592acf-1/`，待放入本机独立 MC 26.4.1 Fabric 实例加载验证。
- `hybrid_windows_full_ci_regression`: `hybrid-windows.yml` 已补充 Gradle/Loom 缓存，但本轮仅触发了轻量 `renderlab-windows.yml`；下次触碰 Java/Prism 或 M1b 合并前需触发一次全量 `hybrid-windows.yml` 确认 `INSTALL` 与 `native_tests`（含新接入的 `hybrid_core_tests`）全绿。
- `voxy_mc_26_4`: Voxy 尚无 MC 26.4.1 发布版本，M7 前复查。

## 下一步建议

1. **推进 M1b（T05 / T06）**：
   - `T05`：在 `hybrid_core` 中加入单方块/程序化房间几何、32 B/px 初始 G-buffer（含深度）、解析参考深度校验与无抖动相机（S00 数值验收）。
   - `T06`：由同一份顶点/索引构建 BLAS/TLAS，在着色器中用硬件 `rayQueryEXT` 计算单太阳阴影，加入拆墙前后差异/射线统计/GPU 耗时自动回归。
2. **完成 M0 闭环（T03b）**：将 `downloads/52511990287/hybrid-win64-3e6923bbb7ee2c867b9aadb30fbed21330592acf-1/radiante-fabric-1.4.0+26.4.1.jar` 复制到独立 Fabric 26.4.1 测试实例的 `mods/` 启动测试并记录 `logs/latest.log` 中的设备/模块信息。
