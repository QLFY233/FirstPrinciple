# 模块与渲染接口契约（L1 实时记录）

> 基线提交：`8dfb2a7ed42e5d85160aebf2b907ea65d414aa47`（`mc/26.4`）。
> 区分 **已核实（上游现状）** 与 **拟建（Hybrid 目标）**；代码变更时同步更新本表。

## 1. 上游世界模块清单（已核实）

注册位置：`native/src/prism/render/pipeline.cpp`（`registerWorldModule<T>()`）；YAML 目录：`common/src/main/resources/modules/`；Java 装配：`common/src/main/java/com/g2806/radiante/client/pipeline/PresetAssembly.java`。

| C++ 模块类 | 模块名（YAML / `NAME`） | 输入图像数 | 输出图像数 | 备注 |
|---|---|---:|---:|---|
| `RayTracingModule` | `render_pipeline.module.ray_tracing.name` | 0 | 16 | 属性 `tracer` 区分 `pt` / `flux` |
| `NrdModule` | `render_pipeline.module.nrd.name` | 15 | 1 | PT 降噪器；Flux 不经过 NRD |
| `TemporalAccumulationModule` | `render_pipeline.module.temporal_accumulation.name` | 3 | 1 | `RT_NRD` 原生分辨率路径使用 |
| `DLSSModule` | `render_pipeline.module.dlss.name` | 8 | 4 | `ray_reconstruction=true` 为 RR，否则 SR |
| `FSRUpscalerModule` | `render_pipeline.module.fsr_upscaler.name` | 5 | 4 | 内置 FSR 上采样 + 3 个引导图放大 |
| `XessSrModule` | `render_pipeline.module.xess_sr.name` | 5 | 4 | XeSS SR + 3 个引导图放大 |
| `ToneMappingModule` | `render_pipeline.module.tone_mapping.name` | 1 | 1 | 自动曝光、色调映射、Bloom |
| `PostRenderModule` | `render_pipeline.module.post_render.name` | 5 | 1 | 最终输出 `post_rendered`（含星空/后处理） |

## 2. 上游核心图像输出与下游消费者（已核实）

以下基于 `ray_tracing.yaml`、`dlss.yaml`、`fsr_upscaler.yaml`、`xess_sr.yaml`、`tone_mapping.yaml`、`post_render.yaml` 与 `PresetAssembly.java` 核对；**语义与单位细节待 M2 进入着色器逐行核实（标 `TBD-M2`）**。

| 图像名（`ray_tracing.yaml`） | 格式 | 下游消费者 | 单位与语义说明 |
|---|---|---|---|
| `radiance` | `R16G16B16A16_SFLOAT` | `DLSS.radiance` / `FSR.color` / `XeSS.color` / `ToneMapping.denoised_radiance` / `PostRender.hdr_input` | 线性 HDR 辐亮度；预曝光状态 `TBD-M2` |
| `linear_depth` | `R16_SFLOAT` | `DLSS.linear_depth` / `FSR.depth` / `XeSS.depth` / `NRD.linear_depth` | 视空间线性深度或射线距离 `TBD-M2`（严禁与 `first_hit_depth` 混用） |
| `first_hit_depth` | `R16_SFLOAT` | `DLSS/FSR/XeSS/PostRender.first_hit_depth`、`NRD.diffuseHitDepthImage` | 主交点深度，单位与背景哨兵值 `TBD-M2` |
| `motion_vector` | `R16G16_SFLOAT` | `DLSS/FSR/XeSS/NRD/PostRender.motion_vector`、`TA.motion` | 方向、像素/UV 单位及抖动剥离约定 `TBD-M2` |
| `normal_roughness` | `R16G16B16A16_SFLOAT` | `DLSS/FSR/XeSS/NRD/PostRender/TA.normal_roughness` | 法线空间（世界/视图）与粗糙度编码（`r` 或 `alpha`）`TBD-M2` |
| `diffuse_albedo_metallic` | `R8G8B8A8_UNORM` | `DLSS`（RR）/ `NRD.diffuse_albedo` | 漫反射反照率 + 金属度通道 `TBD-M2` |
| `specular_albedo` | `R8G8B8A8_UNORM` | `DLSS`（RR）/ `NRD.specular_albedo` | 镜面反照率 / F0 `TBD-M2` |
| `specular_hit_depth` | `R16_SFLOAT` | `DLSS`（RR）/ `NRD.specularHitDepthImage` | 反射命中距离 `TBD-M2` |
| `first_hit_*` / `fog_*`（8 张） | `R16G16B16A16_SFLOAT` | 仅 `NRD` 路径消费 | Flux 路径不连接这组 NRD 分量图 |

> **关键观察**：`PresetAssembly.assembleFluxInternal()` 已经展示了无 NRD 的最小下游接法：主世界模块只需产出 `radiance`、`linear_depth`、`first_hit_depth`、`motion_vector`、`normal_roughness`，即可接入 `ToneMapping` + `PostRender`（原生）或 `DLSS SR` / `FSR` / `XeSS`。这是 Hybrid M2 接入上游最干净的对照样板。

## 3. Hybrid 拟建契约（M1–M2 目标，尚未实现）

| 拟建模块 / 位置 | 职责 | 约束 |
|---|---|---|
| `native/src/hybrid_core/` | 共享渲染核心（场景视图、帧规划、光栅/计算管线、历史管理、计时） | 不依赖 JVM、Minecraft、窗口、交换链 |
| `native/src/shader/world/hybrid/` | 光栅、光照、DDGI、反射、调试输出着色器 | 游戏与 RenderLab 共用同一套着色器与材质解码 |
| `native/src/tools/renderlab/` | Windows 独立离屏 CLI 宿主（`doctor`/`validate`/`render`/`replay`/`compare`/`bench`） | 链接 `hybrid_core`，不依赖开发工具链 |
| `native/src/prism/render/modules/world/hybrid/` | `HybridModule`（薄宿主适配器） | 借用上游设备、队列、区块/实体几何与 AS，不另建设备 |
| `common/src/main/resources/modules/hybrid.yaml` | Java/YAML 模块声明 | 只声明实际产出的图像与运行时参数 |

### Hybrid 内部统一约定（拟建）

- **世界尺度**：`1 unit = 1 block`（光学距离初始 `1 block = 1 m`），GPU 使用相机相对坐标，CPU 保留双精度/整数原点。
- **坐标与纹理**：纹理原点左上（`top-left`）；内部 `velocity = prevUnjitteredUV - currUnjitteredUV`（进入下游前按消费方要求显式转换）。
- **G-buffer 起步格式（32 B/px）**：`depth (D32_SFLOAT)`、`baseColor (RGBA8_UNORM)`、`normal (RG16_SNORM, octahedral)`、`surface (RGBA8_UNORM)`、`materialId (R32_UINT)`、`velocity (RG16_SFLOAT)`、`emission (RGBA16_SFLOAT)`。
- **预设与测试约束**：新增世界模块后必须同步通过上游 Java 单测 `ModuleLayoutTest`、`PresetAssemblyTest`、`MixinTargetsTest`。
