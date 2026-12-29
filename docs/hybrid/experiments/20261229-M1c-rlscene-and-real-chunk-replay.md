# M1c 实验记录：`.rlscene` v1 契约、真实 MC 26.4.1 区块抓取与 RenderLab 180 帧离线回放

- **日期**：`2026-12-29`
- **对应里程碑 / 任务**：`M1c`（`T08`：`.rlscene` v1 校验/回放引擎 + Radiante 最小侵入区块抓取导出器 + 脱离 MC 的 180 帧真实区块离屏回放）
- **开发分支 / 提交**：`7d0170f8b6cf7371d3a7c97f2bde7a42d646c6eb`（`origin/hybrid/dev`）
- **CI 验证**：
  - 轻量 `renderlab-windows.yml`：Run [`52525269852`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52525269852)（`~1m 50s`，8 个 `.spv` 校验、静态 `/MT` 仅导入 `KERNEL32.dll`、L0 CPU 单测 + runner `generate-fixture`/`validate` 冒烟全绿）
  - 全量 `hybrid-windows.yml`：Run [`52525277922`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52525277922)（**`17m 22s`**，较 M0 冷编 `29m 15s` 大幅提速；原生编译、JNI 同步、`native_tests`、`ModuleLayoutTest` / `PresetAssemblyTest` / `MixinTargetsTest` / `LangFilesTest` 及 Fabric JAR 全部一次绿灯）
- **可回退基线**：`6c14302c1057d3b7ae645d87b235974bcc1945be`（M1b 通过）

## 1. 改动文件清单（23 文件）

- **共享契约与 RenderLab（Part A）**：
  - `native/src/hybrid_core/rlscene_format.hpp`（纯头文件零依赖契约：64 B `RlSceneVertex`、256 B `RlFrameRecord`、显式 LE 编解码、内联 SHA-256、`sanitizeSceneId`）
  - `native/src/hybrid_core/rlscene.{hpp,cpp}`（严格 `.rlscene` v1 校验/加载器 + 180 帧程序化 fixture 生成器）
  - `native/src/hybrid_core/replay_renderer.{hpp,cpp}`（多帧相机相对 TLAS 离屏回放渲染器）
  - `native/src/shader/world/hybrid/m1c_gbuffer.{vert,frag}`、`m1c_sun_shadow.comp`（支持 64 槽位纹理、alpha cutout、自发光、workgroup 局部规约原子统计）
  - `native/src/hybrid_core/CMakeLists.txt`、`native/src/tools/renderlab/main.cpp`、`hybrid_core_tests.cpp`、`.github/workflows/renderlab-windows.yml`
- **Radiante 抓取导出器（Part B）**：
  - `native/src/prism/render/hybrid_capture.{hpp,cpp}`（帧 0 半径过滤 GPU 回读 `Chunk1::geometryBuffer` + 引用纹理 mip0 + 实时 `swapIn` CPU `PBRVertex` 增量补丁 + 原子目录落盘 + 无 PII/绝对路径）
  - `native/src/prism/render/chunks.{hpp,cpp}`、`chunks_internal.hpp`、`render_framework.cpp`（只读 `ChunkGeometryMeta` 与零开销 `HybridCapture::isActive()` 钩子）
  - `native/include/com_g2806_radiante_client_proxy_vulkan_HybridCaptureProxy.h`、`native/src/prism/middleware/com_g2806_radiante_client_proxy_vulkan_HybridCaptureProxy.cpp`
  - `common/src/main/java/com/g2806/radiante/client/proxy/vulkan/HybridCaptureProxy.java`、`DevAutomation.java`、`command/RadianteCommands.java`

## 2. CI 产物与 SHA-256 校验

- **RenderLab 产物**（Run `52525269852`）：`renderlab.exe` + 8 个 `.spv`（含 `m1c_gbuffer_{vert,frag}.spv`、`m1c_sun_shadow_comp.spv`）全量 SHA-256 本地校验通过，`pe_imports = ["KERNEL32.dll"]`。
- **Fabric JAR 产物**（Run `52525277922`）：`radiante-fabric-1.4.0+26.4.1.jar` SHA-256 `e6f745e9a7d0890af0bd958a7b5db309f8446862e273a2ca0d58ea2930586a90` 本地核验一致，部署至独立测试实例 `E:\FirstPrinciple_MC\versions\26.4.1-Fabric_0.20.1\mods\`。

## 3. 本机 RTX 5060 实测数据（`1280x720`，关 FG）

测试设备：`NVIDIA GeForce RTX 5060 Laptop GPU`（API `1.4.351`, Driver `617.14`, `timestampPeriod = 1.0 ns`）。

### 3.1 程序化 180 帧 `.rlscene` Fixture（大坐标 `[10000, 64, -10000]`）
- `generate-fixture --frames 180` + `validate`：`OK (exitCode=0)`，9 buffers、2 纹理、2 初始区块段、2 事件、`92,288` 字节。
- **GPU 耗时（P50 / P95，ms）**：
  - `as_build`: `0.0217` / `0.0230`
  - `gbuffer_raster`: `0.0583` / `0.0589`
  - **`sun_shadow_ray_query`: `1.8244` / `2.1435`**（改为 workgroup 共享内存规约后，较 M1b `3.8063 ms` 直接提速 **2.09×**）
  - **`gpu_total`: `1.9587` / `2.3261`**
- 动态事件：第 60 帧 `section.remove` 移除镜头外柱子（`sun-visibility` 变化 `134,725` 像素 / `14.62%`）；第 120 帧 `section.patch` 增量重建 BLAS 补回柱子（`sun-visibility` 变化 `152,103` 像素 / `16.50%`）。
- 确定性复跑（`det-1` vs `det-2`）：`0` 像素差异（`MAE = 0.0`，退出码 `0`）。

### 3.2 真实 MC 26.4.1 区块抓取与脱离 MC 的 180 帧离线回放（T08 核心验收）
- **自动化实机抓取**（`E:\FirstPrinciple_MC`，`RadianteM0Terrain` 雪地针叶林，`ExitCode = 0`，耗时 `27.7s`）：
  - 抓取目录：`E:\FirstPrinciple_MC\versions\26.4.1-Fabric_0.20.1\radiante\captures\mc26_real_chunk.rlscene`
  - 抓取规模：**`165` 个真实 MC 26.4.1 区块段（`673,000` 顶点 / `336,500` 三角形）**、`1` 张 `2048×2048` 材质图集、`368` 个 SHA-256 校验缓冲（`72,422,896` 字节）、**`18` 条实时 `section.patch` 动态事件**（帧 `25..27` 拆毁深板岩柱与帧 `98` 恢复深板岩柱均由 `Chunks::swapIn` CPU 侧直接捕获）。
- **关闭 Minecraft 后独立离线校验与 180 帧回放**：
  - `renderlab.exe validate`：**`OK (exitCode=0)`**，368/368 缓冲 SHA-256、索引边界与 `(frame, seq)` 单调性全过。
  - `renderlab.exe replay --frames 0:179 --dump-frames 0,45,90,135,179`：**180 帧零报错跑通**，应用 18 条 `section.patch`（累计 183 次 BLAS 构建），总计发射 **`50,719,964` 条硬件 Ray Query 阴影射线**（平均遮挡率 `61.78%`）。
  - **真实 MC 33.65 万三角形 GPU 耗时（`1280x720`，关 FG，P50 / Mean / P95，ms）**：
    - `as_build (TLAS)`: **`0.0723`** / `0.2583` / `0.1838`
    - `gbuffer_raster`: **`0.5234`** / `0.5218` / `0.5277`
    - `sun_shadow_ray_query`: **`1.3471`** / `1.3584` / `1.4519`
    - **`gpu_total`: `1.9938` / `2.2505` / `2.2802`**（稳态 **~501 FPS** 原始 GPU 帧率）
- **视觉复核**（`results/m1c_real_replay/frame_{0000,0045,0135}/final.png` & `sun-visibility.png`）：真实针叶林树叶 alpha cutout、雪地草方块、鹅卵石、原木及动态拆/建深板岩柱的硬件阴影边缘清晰无噪点。

## 4. 视觉对比捕获的关键发现（带入 M2 同步修复）

- 对比游戏内参考截图 `m1c_ingame_ref.png` 与离线回放 `frame_0000/final.png` 时，发现离线回放镜头朝向与游戏内正好相差 **180°（绕 Y 轴反向）**。
- **已查明根因**：[RadianteRenderer.java:765](../../common/src/main/java/com/g2806/radiante/client/render/RadianteRenderer.java) 中 `toRendererView()` 为配合上游光追着色器的 `+Z` 射线约定，对 MC 视图矩阵左乘了 `diag(-1, 1, -1)`；而 `Buffers::setAndUploadWorldUniformBuffer` 中的 `cameraProjMat` 仍是 `glToVulkan * mcProj`（期望标准 `-Z` 视空间）。因此导出给标准光栅的 `RlFrameRecord.cameraViewMat`（以及 M2 `HybridModule` 的光栅视矩阵）必须先左乘 `diag(-1, 1, -1)` 还原回标准 MC `-Z` 视空间。
- **处置方案**：将在紧接着的 **M2** 提交中同步修复 `hybrid_capture.cpp` 的 3 行矩阵还原（并在 M2 `T11` 游戏内 vs RenderLab 固定机位对齐验收中验证像素级视角 1:1 一致）。
