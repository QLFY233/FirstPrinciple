# M0 首次 Windows 云构建、产物校验与本机环境基线

- **日期**：2026-12-29
- **里程碑 / 任务**：`M0` / `T01` + `T02` + `T03a`
- **假设**：基于上游 `mc/26.4`（无 Hybrid 代码变更）的独立工作流 `.github/workflows/hybrid-windows.yml` 能在 GitHub `windows-2025` runner 上完成冷编译、原生 CTest、Java 单测、Fabric 打包以及 JAR 内 `prismrt.dll` 字节一致性校验。
- **唯一变量**：首次运行 M0 独立 Windows 构建工作流（零源码算法变更）。

## 环境与构建证据

- **仓库与分支**：`QLFY233/FirstPrinciple` @ `hybrid/dev`（Run 完成后经所有者授权切换为 `public`）
- **上游基线 SHA**：`8dfb2a7ed42e5d85160aebf2b907ea65d414aa47`（`mc/26.4`）
- **候选构建 SHA**：`3e6923bbb7ee2c867b9aadb30fbed21330592acf`
- **CI Run ID**：[`52511990287`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52511990287)（attempt `1`，总耗时 `29m 15s`）
- **Runner 与工具链**：
  - `windows-2025` / `ImageVersion = 20261213.340.1` / `Windows-2025Server-10.0.26100-SP0`
  - Vulkan SDK `1.4.341.1`，Authenticode 有效，签名者 `CN="LunarG, Inc.", O="LunarG, Inc.", L=Fort Collins, S=Colorado, C=US`，安装包 SHA-256 `BCF2D75AA9556889AB974858666E20B3655B6055A0DB704CCB47279FF33B5BFE`
  - NVIDIA DLSS SDK tag `v310.9.16` → commit `9981c6350dc58c0ce21f024fd65e31e851c31689`
- **产物与哈希（本机复核一致）**：
  - 本地路径：`downloads/52511990287/hybrid-win64-3e6923bbb7ee2c867b9aadb30fbed21330592acf-1/radiante-fabric-1.4.0+26.4.1.jar`
  - `jar_sha256`：`b306909da84994f91b219fbeceb538d414fbaca97a8b3f71de7529ce1da85556`
  - `dll_sha256`（`prismrt.dll`）：`03980e99979ea3905ace708643517e313a7bdbcba77a5e956227bca0ad4a74fe`

## CI 分步耗时（冷构建基线）

| 步骤 | 结果 | 耗时 |
|---|---|---:|
| Install Vulkan SDK `1.4.341.1` + Authenticode | PASS | 0m 46s |
| Stage NGX link libraries (`v310.9.16`) | PASS | 0m 35s |
| Build & install Windows native resources (MSVC + NRD + SPIR-V bundle) | PASS | 15m 19s |
| Run native CPU tests (`native_tests` + CTest) | PASS | 0m 42s |
| Run `:common:test :fabric:build` (cold Gradle/Loom) | PASS | 11m 26s |
| Verify packaged `prismrt.dll` & emit `build-info.json` | PASS | 0m 02s |
| Upload artifact (`hybrid-win64-*`) | PASS | 0m 02s |

## 本机测试环境与远景调查（T03a）

- **OS / CPU / RAM**：Windows 11（Build 26300）· AMD Ryzen 9 7845HX (12C/24T) · 16 GB RAM（15.2 GB 可用）
- **GPU / Vulkan / Java**：NVIDIA GeForce RTX 5060 Laptop GPU（驱动 `617.14`，**8151 MiB VRAM**）+ AMD Radeon 610M 核显 · `vulkan-1.dll` `1.4.341.0` · Java `25.0.1 LTS`
- **Voxy 26.4.1 核查（Modrinth API）**：最新为 `0.2.21-beta`（2026-12-09，仅支持 MC `26.3` Fabric，许可 `LicenseRef-All-Rights-Reserved`），尚无 MC `26.4.1` 版本；主线先维持 Distant Horizons `3.4.1-26.4` 与关闭远景路径。

## 分层检查结果

- **L0（CI 编译 / CTest / Java 单测 / 包内 DLL 校验）**：`PASS`
- **L1（RenderLab 离线 GPU）**：`BLOCKED`（RenderLab 尚未构建，属 M1a/T04）
- **L2（本机独立 MC 26.4.1 实例加载）**：`BLOCKED`（待用户/本机放入独立 Fabric 26.4.1 实例启动验证，属 T03b）
- **L3（干净长跑）**：`NOT_RUN`

## 结论与下一步

- **判定**：`PASS`（针对 T02 云构建与 T03a 硬件/Voxy 调查）；M0 总闭环待 T03b 实机加载后收口。
- **决策**：保留提交 `3e6923bbb7ee2c867b9aadb30fbed21330592acf` 作为首个 L0 通过基线；下一步完成 T03b 实机加载，同时推进 **M1a / T04**（`hybrid_core` 骨架 + `renderlab.exe doctor` + 独立轻量 CI 缓存作业以压缩构建耗时）。
