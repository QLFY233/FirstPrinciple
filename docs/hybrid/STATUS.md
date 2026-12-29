# Radiante Hybrid 当前状态（L1 实时记录）

> 本文件是当前进度、已通过提交、阻塞项与下一步命令的唯一事实源。每次完成可验证步骤后更新。

## 总览

| 字段 | 当前值 |
|---|---|
| 当前里程碑 | `M0`（云构建已通过，待本机独立游戏实例 T03 实跑；同时可并行启动 `M1a`） |
| 当前任务 | `T01` ✅ · `T02` ✅ · `T03`（硬件与 Voxy 调查 ✅，待本机 MC 26.4.1 实机加载） |
| 开发仓库 / 分支 | `QLFY233/FirstPrinciple`（公开，所有者于 2026-12-29 授权） / `hybrid/dev` |
| 上游锁定基线 | `Gabrieli2806/Radiante` @ `mc/26.4` (`8dfb2a7ed42e5d85160aebf2b907ea65d414aa47`) |
| 最后通过的云构建 | Run [`52511990287`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52511990287) · SHA `3e6923bbb7ee2c867b9aadb30fbed21330592acf`（29m15s，L0 全绿） |
| 可回退基线 | `3e6923bbb7ee2c867b9aadb30fbed21330592acf`（M0 CI 通过） / `8dfb2a7ed42e5d85160aebf2b907ea65d414aa47`（纯净上游） |
| 本机测试硬件 | Win11 26300 · Ryzen 9 7845HX · 16 GB RAM · **RTX 5060 Laptop GPU (8151 MiB VRAM, drv 617.14)** · Vulkan Loader `1.4.341.0` · Java `25.0.1 LTS` |
| 最后更新日期 | `2026-12-29` |

## M0 进度清单

- [x] **T01 基线初始化**：克隆 `mc/26.4`，建分支 `hybrid/dev`，隔离 `build.yml`，安装 `hybrid-windows.yml`，搭建 4 层文档与 `upstream-lock.json`。
- [x] **T02 首次云构建与产物校验**：Run `52511990287` 全部 11 步绿灯通过；下载 `radiante-fabric-1.4.0+26.4.1.jar` 并本地通过 SHA-256 校验（`b306909d...`，内嵌 `prismrt.dll` SHA-256 `03980e99...`）；已回填 `upstream-lock.json` 与 [实验记录](experiments/20261229-M0-ci-and-baseline.md)。
- [x] **T03a 本机硬件与 Voxy 调查**：本机为 RTX 5060 Laptop 8 GB VRAM；Modrinth API 实查 Voxy 最新为 `0.2.21-beta`（仅 MC `26.3` Fabric，ARR 许可），尚无 MC `26.4.1` 版本，主线保留 DH `3.4.1-26.4` 与关闭远景路径。
- [ ] **T03b 本机独立 Fabric 26.4.1 实例实机加载**：将已校验 JAR 放入独立测试实例 `mods/`，进入测试存档，验证本次 `prismrt.dll` 生效并记录可用预设与 PT/Flux 基线（关 FG）。

## 当前阻塞 / 未验证项（BLOCKED / NOT RUN）

- `local_game_test (L2)`: `radiante-fabric-1.4.0+26.4.1.jar` 已下载校验在 `downloads/52511990287/hybrid-win64-3e6923bbb7ee2c867b9aadb30fbed21330592acf-1/`，待放入本机独立 MC 26.4.1 Fabric 实例加载验证。
- `renderlab_offline (L1)`: 尚未实现（属于下一阶段 **M1a / T04**）。
- `voxy_mc_26_4`: Voxy 尚无 MC 26.4.1 发布版本，M7 前复查。

## 下一步建议

1. **完成 M0 闭环（T03b）**：将 `downloads/52511990287/hybrid-win64-3e6923bbb7ee2c867b9aadb30fbed21330592acf-1/radiante-fabric-1.4.0+26.4.1.jar` 复制到独立 Fabric 26.4.1 测试实例的 `mods/` 启动测试并记录 `logs/latest.log` 中的设备/模块信息。
2. **并行启动 M1a（T04）与 CI 提速**：
   - 在 `native/src/hybrid_core/` 与 `native/src/tools/renderlab/` 建立无 JVM 依赖的最小 `hybrid_core` 骨架与 `renderlab.exe doctor` + 离屏三角形出图。
   - 新增独立轻量 CI 作业（含 `sccache` / Gradle 缓存），把日常迭代的云构建时间从冷编 29 分钟压低到数分钟内。
