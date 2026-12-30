# 模块与渲染接口契约（L1 实时记录）

> 基线提交：`8dfb2a7ed42e5d85160aebf2b907ea65d414aa47`（`mc/26.4`）；语义已于 `2026-12-29` 对齐上游着色器与 Java 管线逐行核实。

## 1. 上游世界模块清单（已核实）

注册位置：`native/src/prism/render/pipeline.cpp`（`registerWorldModule<T>()`）；YAML 目录：`common/src/main/resources/modules/`；Java 装配：`common/src/main/java/com/g2806/radiante/client/pipeline/PresetAssembly.java`。

| C++ 模块类 | 模块名（YAML / `NAME`） | 输入图像数 | 输出图像数 | 备注 |
|---|---|---:|---:|---|
| `RayTracingModule` | `render_pipeline.module.ray_tracing.name` | 0 | 16 | 属性 `tracer` 区分 `pt` / `flux`（Flux 非独立 C++ 模块） |
| `HybridModule`（M2 拟建） | `render_pipeline.module.hybrid.name` | 0 | 5 | 独立 `WorldModule`，借用 `WorldPrepare` / `Chunks` / `Textures` |
| `NrdModule` | `render_pipeline.module.nrd.name` | 15 | 1 | PT 降噪器；Flux / Hybrid 不经过 NRD |
| `TemporalAccumulationModule` | `render_pipeline.module.temporal_accumulation.name` | 3 | 1 | `RT_NRD` 原生分辨率路径使用（PT） |
| `DLSSModule` | `render_pipeline.module.dlss.name` | 8 | 4 | `ray_reconstruction=true` 为 RR，否则 SR（Hybrid 仅接 SR） |
| `FSRUpscalerModule` | `render_pipeline.module.fsr_upscaler.name` | 5 | 4 | 内置 FSR3 上采样 + 3 个引导图放大 |
| `XessSrModule` | `render_pipeline.module.xess_sr.name` | 5 | 4 | XeSS SR + 3 个引导图放大 |
| `ToneMappingModule` | `render_pipeline.module.tone_mapping.name` | 1 | 1 | 自动曝光、色调映射、Bloom（无 `shaderPack` 时安全退化） |
| `PostRenderModule` | `render_pipeline.module.post_render.name` | 5 | 1 | 最终输出 `post_rendered`（无 `shaderPack` 时安全执行复制与深度写出） |

## 2. 上游核心图像输出与下游消费者（已逐行核实）

以下语义已逐行核实自 `RadianteRenderer.java`、`buffers.cpp`、`motion.comp`、`linear_to_device_depth.comp`、`color_to_depth.frag`、`mc_depth.comp`、`dlss_wrapper.cpp` 与 `fsr_upscaler_module.cpp`：

| 图像名 | 格式 | 下游消费者 | 已核实单位与精确语义 |
|---|---|---|---|
| `radiance` | `R16G16B16A16_SFLOAT` | `DLSS.radiance` / `FSR.color` / `XeSS.color` / `ToneMapping.denoised_radiance` / `PostRender.hdr_input` | 线性 HDR 辐亮度（未色调映射，`preExposure = 1.0`，`alpha = 1.0`） |
| `linear_depth` | `R16_SFLOAT` | `DLSS.linear_depth` / `FSR.depth` / `XeSS.depth` / `NRD.linear_depth` | **正值 `+Z`** 视空间线性深度：`(worldUBO.cameraEffectedViewMat * vec4(camRelPos, 1.0)).z`（因 `toRendererView` 绕 Y 轴旋转 180° 使视空间朝向 `+Z`）；天空哨兵 = `INF_DISTANCE`（`65504.0`） |
| `first_hit_depth` | `R16_SFLOAT` | `DLSS/FSR/XeSS/PostRender.first_hit_depth`、`McDepthWriter`、`FG` | **正值 `+Z`** 首命中线性深度（不透明光栅主可见性与 `linear_depth` 一致）；天空哨兵 = `65504.0`；`PostRender` / `McDepthWriter` 用其写原版方块选框深度 |
| `motion_vector` | `R16G16_SFLOAT` | `DLSS/FSR/XeSS/NRD/PostRender.motion_vector`、`FG` | **渲染分辨率像素单位**，`prevPixel - currPixel`：`prevClip = (lastWorldUBO.cameraProjMat * lastWorldUBO.cameraEffectedViewMat) * vec4(prevCamRelPos, 1.0)`（需注意 `toRendererView` 符号），`motion = prevPx - currPixelCenter`；FSR (`scale=1`) 与 DLSS (`InMVScale=1`) 统一消费，且 `InJitterOffset = -worldUBO.cameraJitter` |
| `normal_roughness` | `R16G16B16A16_SFLOAT` | `DLSS/FSR/XeSS/NRD/PostRender.normal_roughness` | `xyz` = 单位世界/相机相对着色法线，`w` = 感知粗糙度 `[0..1]`；天空 = `vec4(0.0)` |
| `diffuse_albedo_metallic` / `specular_albedo` / `specular_hit_depth` | `RGBA8` / `RGBA8` / `R16F` | 仅 `DLSS`（RR）/ `NRD` | Hybrid 仅使用 DLSS SR（`ray_reconstruction=false`），需在 `PipelineBuild.mayStayOpen()` 与 `DLSSModule` 1×1 占位分支放行 |

### 上游相机矩阵与帧缓冲 Y 轴关键约定（M1c & M2 实测核实）

- `RadianteRenderer.toRendererView(mcView)` 对 MC 标准 `-Z` 前向视图矩阵左乘了 `diag(-1, 1, -1)` 存入 `WorldUBO.cameraViewMat` / `cameraEffectedViewMat`（使上游光追视空间沿 `+Z` 前向）。
- `Buffers::setAndUploadWorldUniformBuffer` 对 MC 26.4 的投影矩阵左乘 `glToVulkan`，需经 `normalizeVulkanForwardZProj()` 归整至 `[0, 1]` 深度。
- **游戏内 vs 离线 PNG 的 Y 轴方向差异（M2 实测核实）**：
  - **游戏内 `HybridModule`**：Radiante 内部 `image2D`（`world.rgen`、`phoneCameraRay`、FSR3、`PostRender` 及 MC 帧缓冲）均以 `pixel.y = 0` 为屏幕**底部**（OpenGL 原点），因此游戏内光栅化须额外调用 `flipProjectionY()` 翻转行 1。
  - **离线 `RenderLab`（`.rlscene`）**：离屏 PNG 以 `pixel.y = 0` 为图像**顶部**（Vulkan 原点），因此 `HybridCapture` 保持未翻转的顶左 Vulkan 投影，保证离线回放与游戏内 1:1 正向对齐。

## 3. Hybrid 模块布局与契约

| 模块 / 位置 | 职责 | 状态 |
|---|---|---|
| `native/src/hybrid_core/` | 共享无 JVM 渲染核心（`rlscene_format.hpp`、`rlscene`、`replay_renderer`、`frame_contract.hpp`、计时/对比） | M1a–M1c 已落地，M2 链接入 `prismrt` |
| `native/src/shader/world/hybrid/` | 光栅、光照、阴影、DDGI、反射与公共 GLSL（`common/hybrid_lighting.glsl`） | M1a–M1c 已落地，M2 接入游戏内与 RenderLab 共用 |
| `native/src/tools/renderlab/` | Windows 独立离屏 CLI（`doctor`/`validate`/`generate-fixture`/`render`/`replay`/`compare`） | M1a–M1c 已验收 |
| `native/src/prism/render/hybrid_capture.{hpp,cpp}` | 真实 MC 区块/纹理/相机 `.rlscene` v1 抓取导出器（`DevAutomation` + `/radiante hybrid capture`） | M1c 已验收（M2 同步修 `diag(-1,1,-1)` 视图矩阵） |
| `native/src/prism/render/modules/world/hybrid/` | `HybridModule`（薄宿主适配器，零拷贝 BDA 拉取 `Chunk1::geometryBuffer`，拥有 `WorldPrepare`） | M2 实现中 |
| `common/src/main/resources/modules/hybrid.yaml` | `HybridModule` 声明（0 输入，5 输出，3 运行时属性：`use_jitter`/`sun_shadow_mode`/`debug_view`） | M2 实现中 |
