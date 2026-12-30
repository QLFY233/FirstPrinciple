# M2 实验记录：游戏内 `HybridModule` 最小闭环、暗室漏光定位与检查点 #2 性能对比

- **日期**：`2026-12-30`
- **对应里程碑 / 任务**：`M2`（`T09` 模块/预设/单测接入 + `T10` 游戏内实机可玩性与 PT/Flux 非回归 + `T11` 离线与游戏内 1:1 对齐及关 FG 性能检查点 #2）
- **开发分支 / 提交**：
  - M2 核心实现：`8060268d20d6623f24ec7b735c94720d6651a5ee`
  - 单测修正与阴影偏置加固：`183817883fff69e353bad02118cf9b75ae1d9cbe`（RenderLab 轻量 CI Run [`52658509291`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52658509291) `1m 55s` 全绿；全量 CI Run [`52658513329`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52658513329) `11m 17s` 全绿）
  - 游戏内帧缓冲 Y 轴方向对齐修复：`837f0d75f5280d00febf17b52b90f7bc2e658647`（全量 CI Run [`52661474558`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52661474558) `14m 41s` 全绿）
- **最终产物**：`radiante-fabric-1.4.0+26.4.1.jar`（SHA-256 `cc4b2fe72ea988aba977f4072c02fc519dba5d15124c79f7b1ef233641fea6e3`）
- **可回退基线**：`7d0170f8b6cf7371d3a7c97f2bde7a42d646c6eb`（M1c 通过）

## 1. 改动文件清单（32 文件）

- **Native & Shaders（`native/`）**：
  - 共享核心：`native/src/hybrid_core/frame_contract.hpp`（`HybridDebugView`、`HybridSunShadowMode`、`undoRadianteViewFlip`、`normalizeVulkanForwardZProj`、`flipProjectionY`、`applyVulkanPixelJitter`、`HybridFrustum`），`native/src/CMakeLists.txt`、`native/src/prism/CMakeLists.txt`（`prismrt` 正式链接 `hybrid_core`）、`native/src/hybrid_core/CMakeLists.txt`、`native/src/shader/CMakeLists.txt`、`native/src/tools/renderlab/hybrid_core_tests.cpp`
  - 共享与游戏内着色器：`native/src/shader/world/hybrid/common/hybrid_lighting.glsl`、`hybrid_gbuffer.{vert,frag}`（零拷贝 BDA 直接从 `Chunk1::geometryBuffer` 拉取压缩/宽顶点与材质，支持 bindless 纹理与 alpha cutout）、`hybrid_lighting.comp`（距离自适应法线+视向回拉阴影偏置，输出 5 张上游契约图与 6 种实时调试视图）
  - 薄模块适配与上游对接：`native/src/prism/render/modules/world/hybrid/hybrid_module.{hpp,cpp}`（`NAME = "render_pipeline.module.hybrid.name"`，`0` 输入 / `5` 输出，复用 `WorldPrepare` 与 `GpuProfiler`）、`pipeline.cpp`、`buffers.cpp`（`worldReaders` 增加 `VERTEX_SHADER_BIT`）、`modules/world/dlss/dlss_module.cpp`（放行 DLSS SR 1×1 占位检查）、`hybrid_capture.cpp`（修复 `undoRadianteViewFlip` + `normalizeVulkanForwardZProj` 使离线回放与游戏内 1:1 对齐）
- **Java Pipeline / UI / 三语 / 测试（`common/`）**：
  - `common/src/main/resources/modules/hybrid.yaml`
  - `common/src/main/java/com/g2806/radiante/client/pipeline/{Pipeline,PresetAssembly,PipelineBuild,PipelineStore,PipelineSettings}.java`
  - `common/src/main/java/com/g2806/radiante/client/gui/{SettingsChoices,SettingsUpscalerRows}.java`
  - `common/src/main/java/com/g2806/radiante/client/DevAutomation.java`（新增 `pipe=renderer:pt|flux|hybrid[:strict]`）
  - `common/src/main/resources/assets/radiante/lang/{en_us,es_es,zh_cn}.json`（三语同步 1,106 键零差异）
  - `common/src/test/java/com/g2806/radiante/client/pipeline/PresetAssemblyTest.java`（新增 4 组 Hybrid 装配与非回归单测）

## 2. 实机捕获的关键发现与闭环修复

### 2.1 `RadianteHybridBench` `d03b` 暗室墙角细亮线（漏光 Bug 根因定位）
- **上游 Flux 根因**：经对 `results/bench/preview/d03b.png` 逐像素分析与着色器审计，确认该现象**并非体素网格缝隙或半精度漏光**（反证：密室中央孤立底座方块顶面外凸棱边同样出现精确 8 像素周期、朝光侧 5 像素宽的阳光亮线），而是上游 Flux `sun.comp:25` 将背光面默认写成 `alpha=0.0`（被 `phoneSunShare` 解码为 `1.0` 无遮挡阳光），随后 `sun_settle.comp:58` 使用 `2×2` 半分辨率轮换法线引导全分辨率阴影历史，在“朝光面/背光面” 90° 棱边发生跨边串扰。
- **Hybrid 验证与加固**：在 `hybrid_lighting.comp` 中仅对 `dot(N, sunDir) > 0` 追踪阴影且采用**距离自适应法线+视向回拉偏置**（`camRelPos + N * epsN + V * epsV`, `tMin = 0.0001`，双面检测）；实测 `RadianteHybridBench` `d03b`（关灯、关天窗、单层墙）下 `m2_final_d03b_sunvis.png` 为 **100% 纯黑、零漏光像素**。

### 2.2 游戏内 `HybridModule` 帧缓冲 Y 轴方向约定
- 首轮实测（Run `52658513329`）中，RenderLab 离线 `d01`（`results/m2_bench/renderlab_d01/frame_0000/final.png`）与游戏内 Flux 均为正向，但游戏内 `HybridModule` 画面纯上下倒置。
- **根因**：上游 Radiante 游戏内 `image2D`（`world.rgen` / `phoneCameraRay` / `PostRender` / MC 帧缓冲）采用 `y = 0` 为屏幕底部的 OpenGL 方向约定，而 RenderLab 离屏 PNG 采用 `y = 0` 为顶部的 Vulkan 约定。
- **修复**：提交 `837f0d75` 在 `hybrid_module.cpp` 对游戏内投影调用 `flipProjectionY()`；复测 Run `52661474558` 后 `d01`、`d02b`、`d04`、`d05c`、`d06` 与自然地形全部 1:1 正向对齐。

## 3. 本机 RTX 5060 实机验收（Run `52661474558`）

### 3.1 `RadianteHybridBench` 视觉与功能验收（`1280×720`，关 FG，`ExitCode=0`）
- **`d01` 对齐**：`m2_final_d01_native.png`、`m2_final_d01_fsr.png` 与离线 `renderlab_d01/frame_0000/final.png` 几何方向 1:1 一致（左红右蓝、阶梯在右、硬件阴影边缘清晰）；运行时 `debug_view` 切换 `sun_vis`/`normal`/`depth`/`off` 均 `rebuilt false (runtime)`。
- **`d02b` 镜头外遮挡**：`pillar_on` 右侧出现清晰长影，`pillar_off` 长影完全消失且左侧参照块不变，`pillar_on` 复测完全恢复。
- **`d03b` 暗室零漏光**：`m2_final_d03b_sunvis.png` 全图 `sunVis == 0.0`（0 像素漏光）。
- **`d04` / `d05c` / `d06`**：康奈尔盒彩墙与天窗光斑、三组树叶生物群系着色与 Alpha Cutout 镂空透光、细杆/铁链均正常。
- **PT / Flux 非回归**：同局完成 `hybrid -> flux -> pt` 热切换（`fallback=none`），零着色器与 Vulkan 报错。

### 3.2 检查点 #2：`RadianteM0Terrain` `1920×1080` `RD=12` 关 FG 性能对比

同机位 `(-52.5, 71.0, 60.5)`、`yaw=0, pitch=10`、`time=6000`、`weather=clear`、`VSync=OFF`、`Reflex=OFF`、`Frame Generation=OFF`，每档连续采样 120 ticks（6 秒），场景约 `4,318` 个 TLAS 实例：

| 渲染模式 | 内部 -> 输出分辨率 | 采样帧数 | 平均 FPS | 平均帧时 | 1% Low FPS | P99 帧时 | GPU 总耗时 | 主要 GPU Pass 耗时 (ms) | Renderer VRAM |
|---|---|---:|---:|---:|---:|---:|---:|---|---:|
| **PT (`rt_nrd_fsr`, Native，M0 基线)** | `1920×1080` | 122 | `20.5` | `48.83 ms` | `17.7` | `53.99 ms` | `48.57 ms` | `world 34.11, Nrd 10.16, FSR3 1.33, sharc 1.17` | `3726 MB` |
| **Flux (`rt_nrd_fsr`, Native，本局同测)** | `1920×1080` | 682 | `113.8` | `8.79 ms` | `77.6` | `11.90 ms` | `7.96 ms` | `prepare 0.54, phone_* 5.44, FSR3 1.31, ToneMap 0.32` | `~2364 MB` |
| **Hybrid Native (`rt_nrd`, `ray_query`)** | **`1920×1080`** | **1862** | **`310.6`** | **`3.22 ms`** | **`124.1`** | **`6.60 ms`** | **`2.44 ms`** | `prepare 0.46, gbuffer 1.31, lighting 0.26, ToneMap 0.33, Post 0.08` | **`905 MB`** |
| **Hybrid Native (`rt_nrd`, `sun_shadow=off`)** | **`1920×1080`** | **2045** | **`341.1`** | **`2.93 ms`** | **`161.2`** | **`5.43 ms`** | **`2.35 ms`** | `prepare 0.45, gbuffer 1.33, lighting 0.13, ToneMap 0.35, Post 0.09` | **`905 MB`** |
| **Hybrid FSR3 Quality** | `1280×720 -> 1080p` | **1611** | **`268.9`** | **`3.72 ms`** | **`149.5`** | **`6.08 ms`** | **`3.20 ms`** | `prepare 0.46, gbuffer 1.27, lighting 0.11, FSR3 0.94, ToneMap 0.34` | `1638 MB` |
| **Hybrid FSR3 Native** | `1920×1080 -> 1080p` | **1425** | **`237.7`** | **`4.21 ms`** | **`132.3`** | **`6.52 ms`** | **`3.69 ms`** | `prepare 0.46, gbuffer 1.33, lighting 0.24, FSR3 1.23, ToneMap 0.34` | `~1766 MB` |

- **检查点 #2 结论（PASS）**：
  - 1080p 原生 Hybrid（开硬件 Ray Query 太阳阴影）实测 **`310.6 FPS`（GPU `2.44 ms`，显存 `905 MB`）**，GPU 耗时较 PT 原生快 **`19.9×`**、较 Flux 原生快 **`3.26×`**。
  - 全屏 1080p 硬件 Ray Query 太阳阴影净增量仅 **`0.13 ms`**（`0.26 - 0.13 ms`）。
  - 为后续 M3（透明/水体/实体）+ M4（软阴影降噪）+ M5（DDGI）+ M6（选择性反射）留出了极其充裕的帧时（~5–10 ms）与显存（>5 GB）预算。

## 4. 已知局限（按 M3 里程碑规划）与下一步

- **M2 范围边界（正常，留待 M3）**：当前 M2 最小闭环仅光栅化实体/镂空区块（`Chunk1`），尚未包含独立半透明水/玻璃层、生物/掉落物/玩家实体、手持物品与粒子；此外暗室当前仍含 M2 临时半球环境光底色（待 M5 DDGI 替换）。
- **下一步（M3：实体、树叶/草、玻璃与水体）**：接入实体 BDA 光栅化、独立半透明前向/水体着色（`d05` 1/2/4/8 格水深与 `d05b` 染色玻璃）、切回 Reverse-Z `D32_SFLOAT` 提升远景深度精度，并在 `d05`/`d05b`/`d05c`/`d06` 运镜上验收。
