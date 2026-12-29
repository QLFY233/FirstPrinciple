# M0（T03b）本机独立 MC 26.4.1 实机加载与 PT/Flux 基线验收

- **日期**：2026-12-29
- **里程碑 / 任务**：`M0` / `T03b`（L2 本机独立 Fabric 26.4.1 实机加载与基线采集）
- **假设**：CI Run `52511990287` 产出的 `radiante-fabric-1.4.0+26.4.1.jar` 可在独立 `E:\FirstPrinciple_MC` 实例中脱离图形启动器通过 Java 25 直接启动，真实解包并加载本次构建的 `prismrt.dll`，正确选中独立显卡 RTX 5060（不落回 AMD 610M 核显），并利用内建 `DevAutomation` 完成无 Frame Generation 的 PT / Flux 实机基线采样。
- **唯一变量**：使用已通过 L0 校验的 M0 上游基线 JAR（零源码修改），在独立本机测试实例完成首次冷启与热缓存基线实测。

## 产物部署与哈希校验

- **CI 来源**：Run [`52511990287`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52511990287) · SHA `3e6923bbb7ee2c867b9aadb30fbed21330592acf`
- **独立实例目录**：`E:\FirstPrinciple_MC\versions\26.4.1-Fabric_0.20.1\`（仅含 `fabric-api-0.170.1+26.4.1.jar` 与本次部署的 `radiante-fabric-1.4.0+26.4.1.jar`，未触碰任何个人实例）
- **无启动器启动脚本**：`E:\FirstPrinciple_MC\launch-m0-test.ps1`（直接解析 `26.4.1-Fabric_0.20.1.json`，解压 11 个 Windows x64 natives JAR，使用 `Java 25.0.1 LTS` + `@argfile` 启动 `net.fabricmc.loader.impl.launch.knot.KnotClient`）
- **二进制一致性核验**：

| 文件 | 预期 SHA-256（Run `52511990287`） | 本机实测 SHA-256 | 结论 |
|---|---|---|---|
| `mods/radiante-fabric-1.4.0+26.4.1.jar` | `B306909DA84994F91B219FBECEB538D414FBACA97A8B3F71DE7529CE1DA85556` | `B306909DA84994F91B219FBECEB538D414FBACA97A8B3F71DE7529CE1DA85556` | **MATCH** |
| 解包 `radiante/prismrt.dll`（28,583,936 B） | `03980E99979EA3905ACE708643517E313A7BDBCBA77A5E956227BCA0AD4A74FE` | `03980E99979EA3905ACE708643517E313A7BDBCBA77A5E956227BCA0AD4A74FE` | **MATCH** |

## 自动进图能力核查（只读调查）

- 核查 `common/src/main/java/com/g2806/radiante/client/DevAutomation.java`、`RadianteClient.java` 与打包 JAR 内字节码，确认正式 Fabric JAR **完整包含并无条件注册 `DevAutomation`**（无 `isDevelopmentEnvironment()` 门禁，无需额外 JVM 标志）。
- 仅通过环境变量 `RADIANTE_DEV_PRESCRIPT`（如 `140:testworld=RadianteM0Terrain`）与 `RADIANTE_DEV_SCRIPT` 即可全自动完成：离线创图/进图、编译期自动等待（`holdForRayTracing=true`）、关 FG（`framegen=0`）、关 VSync（`vsync=false`）、锁定视距/时间/天气/相机、`frames=start/stop` 逐帧统计、`fps=` 采样、`pipe=mattr:...` 实时切换 `pt`/`flux` 与 FSR3 档位、截屏（`shot=` / `f3`）与干净退出（`quit`）。

## 设备选择、Vulkan 能力与着色器编译证据

摘自本机实跑日志（`results/m0-t03b/m0-pt-flux-1080p-stdout.log` 与 `results/m0-t03b/m0-pt-flux-q-native-1080p-latest.log`）：

- **物理设备（双显卡核实）**：
  - `Using graphics backend Vulkan, using drivers: 1.4.351 NVIDIA 617.14`
  - `Using graphics device: NVIDIA GeForce RTX 5060 Laptop GPU (NVIDIA)`（F3 显示 `NVIDIA GeForce RTX 5060 Laptop GPU (dGPU)`，**确认选中 RTX 5060 独显，未落回 AMD Radeon 610M 核显**）
  - `[PhysicalDevice] using NVIDIA GeForce RTX 5060 Laptop GPU (main queue family 0, secondary queue family 2)`
- **能力与扩展**：
  - `[Instance] created shared instance (api 1.3, dlss=1, xess=0)`
  - `[Device] created shared device with 27 extensions (dlss=1, dlss frame generation=1, fsr frame generation=1, opacity micromaps=1, xess=0)`
  - `[Reflex] available (VK_NV_low_latency2)`（测试期间 `Reflex: off`）
  - `FSR3: Active provider = 3.1.4 (0xf5a5ca1e00c01004)`
  - `[Frame Generation] available: DLSS no, FSR 2x`（测试全程强制 `framegen=0` 关闭）
  - `[Micromaps] coverage of texture 20 (2048x2048, 5 levels) taken: 352833 opaque texels, 56 animated sprites left to the shaders`
- **可用预设与模块边界**：
  - 开箱立即可用：`render_pipeline.preset.rt_nrd_fsr`（PT 使用 NRD + FSR3 `3.1.4`；Flux 自动移除 NRD，保留 FSR3 `3.1.4`）与 `render_pipeline.preset.rt_nrd`（无超分）。
  - 不可用（需按需下载独立组件）：JAR 内 `radiante-native/dlss/` 为空目录且不含 `libxess.dll`，因此日志记录 `[Pipeline] dlss module skipped: NGX initialization/query failed.` 与 `[Pipeline] xess module skipped: incompatible instance/device extension requirements.`；对应预设 `rt_dlss` / `rt_nrd_dlss` / `rt_nrd_xess` 离线状态下不可用（标 `BLOCKED`）。
- **着色器编译与缓存耗时（零报错）**：
  - 首次冷启（PT `rt_nrd_fsr`）：`38 shaders to SPIR-V in 8957 ms`（14 来自内置 SPIR-V bundle + 24 编译），23 阶段 RT 管线在 23 线程上构建耗时 `45217 ms`，总构建 `61565 ms`，写出管线缓存 `5675 KiB`。
  - 首次切换 Flux：`52 shaders to SPIR-V in 1429 ms`，总构建 `2624 ms`，管线缓存更新至 `8016 KiB`。
  - 第二轮热缓存重编：PT `282–525 ms`（38/38 命中缓存，RT 管线 `29–81 ms`）；Flux `486–627 ms`（52/52 命中缓存）。
  - 全程 **0 着色器编译错误、0 渲染器错误、0 Device Lost**，两轮测试均正常退出（退出码 `0`）。

## PT / Flux 实测基线数据（关闭 Frame Generation）

- **测试场景**：自动创建正常地形世界 `RadianteM0Terrain`（雪地针叶林），固定机位 `(-52.5, 71.0, 60.5)`，朝向 `yaw=0.0, pitch=10.0`，`time=6000`，`weather=clear`，`renderDistance=12`（约 `4331–4348` 个 TLAS 实例），`window=1920x1080`，`VSync=OFF`，`Reflex=OFF`，**`Frame Generation=OFF (framegen=0)`**。
- **采集方式**：每档稳定后通过 `DevAutomation` 执行 `frames=start:<tag>` 连续采样 120 ticks（6 秒），记录真实平均 FPS、1% Low、P99、GPU 分 pass 时间戳及渲染器 VRAM 占用。

| 渲染模式 | 内部渲染 -> 输出分辨率 | 采样帧数 | 平均 FPS | 平均帧时 | 1% Low FPS | P99 帧时 | GPU 总耗时 | 主要 GPU Pass 耗时 (ms) | Renderer VRAM |
|---|---|---:|---:|---:|---:|---:|---:|---|---:|
| **PT (`rt_nrd_fsr`, FSR3 Ultra Perf，开箱默认)** | `640x360 -> 1920x1080` | 600 | **100.2** | 9.98 ms | 65.8 | 13.45 ms | **9.37 ms** | `world 5.59`, `Nrd 0.95`, `FSR3 0.70`, `sharc 0.78`, `ToneMap 0.31` | 1934 / 7131 MB |
| **PT (`rt_nrd_fsr`, FSR3 Quality)** | `1280x720 -> 1920x1080` | 242 | **40.5** | 24.69 ms | 30.9 | 30.93 ms | **23.59 ms** | `world 15.94`, `Nrd 4.17`, `FSR3 0.88`, `sharc 1.15`, `ToneMap 0.31` | 2702 / 7131 MB |
| **PT (`rt_nrd_fsr`, FSR3 Native)** | `1920x1080 -> 1920x1080` | 122 | **20.5** | 48.83 ms | 17.7 | 53.99 ms | **48.57 ms** | `world 34.11`, `Nrd 10.16`, `FSR3 1.33`, `sharc 1.17`, `ToneMap 0.34` | 3726 / 7131 MB |
| **Flux (`rt_nrd_fsr` + `flux`, FSR3 Ultra Perf)** | `640x360 -> 1920x1080` | 1682 | **280.6** | 3.56 ms | 156.3 | 5.91 ms | **3.02 ms** | `prepare 0.51`, `phone_* ~0.58`, `FSR3 0.81`, `ToneMap 0.33` | 1861 / 7131 MB |
| **Flux (`rt_nrd_fsr` + `flux`, FSR3 Quality)** | `1280x720 -> 1920x1080` | 1116 | **186.3** | 5.37 ms | 107.2 | 7.99 ms | **4.73 ms** | `prepare 0.45`, `phone_camera 0.34`, `phone_surface 0.30`, `FSR3 0.97` | 2045 / 7131 MB |
| **Flux (`rt_nrd_fsr` + `flux`, FSR3 Native)** | `1920x1080 -> 1920x1080` | 683 | **113.9** | 8.78 ms | 76.5 | 11.85 ms | **8.42 ms** | `prepare 0.42`, `phone_camera 0.85`, `phone_surface 0.67`, `phone_sun 0.38`, `FSR3 1.26` | 2364 / 7131 MB |

## 本地证据与截图清单（均未上传 GitHub）

- **运行日志（位于 gitignored 目录 `results/m0-t03b/`）**：
  - 首轮冷启（默认 FSR3 Ultra Perf，PT + Flux + F3）：`results/m0-t03b/m0-pt-flux-1080p-stdout.log`（退出码 `0`，总耗时 `122.7s`）
  - 第二轮热缓存（FSR3 Quality + Native，PT + Flux）：`results/m0-t03b/m0-pt-flux-q-native-1080p-latest.log`（退出码 `0`，总耗时 `76.3s`）
- **本机实机截图（均核验为 `1920x1080` 非黑屏正常光追成图，位于 `E:\FirstPrinciple_MC\versions\26.4.1-Fabric_0.20.1\screenshots\`）**：
  - `m0_pt_default.png`、`m0_pt_default_f3.png`
  - `m0_flux_default.png`、`m0_flux_default_f3.png`
  - `m0_pt_fsr_quality.png`、`m0_pt_fsr_native.png`
  - `m0_flux_fsr_quality.png`、`m0_flux_fsr_native.png`

## 分层检查结果与 `BLOCKED` 项

- **L0（CI 编译 / 单测 / DLL 哈希校验）**：`PASS`（Run `52511990287`）
- **L1（RenderLab 离线 GPU）**：`PASS`（已在 M1a / T04 完成，Run `52519660419`）
- **L2（本机独立 MC 26.4.1 实机加载）**：**`PASS`**（本轮完成：确认 `prismrt.dll` 哈希一致、RTX 5060 选中、零编译错误、PT/Flux 多档关 FG 基线完整采集）
- **L3（干净长跑）**：`NOT_RUN`
- **已知问题与 `BLOCKED` 项**：
  - `dlss_xess_presets`: `BLOCKED`（离线/未触发按需下载，缺少 `radiante/dlss/` 运行时 DLL 与 `libxess.dll`，当前仅测通 `rt_nrd_fsr` 与 `rt_nrd`；若后续需对比 DLSS RR / DLSS SR 基线，需单独下载官方可选组件后补测）。
  - `voxy_mc_26_4`: `BLOCKED`（Modrinth 尚无 MC `26.4.1` 版本，M7 前复查）。
  - **关键架构观察**：RTX 5060 8 GB 在 `1080p Native` 关 FG 下，全路径追踪 PT 仅 **`20.5 fps`（48.57 ms GPU，3726 MB VRAM）**，FSR3 Quality 也仅 `40.5 fps`（23.59 ms GPU）；而基于 Ray Query 的 Flux 在 `1080p Native` 下可达 `113.9 fps`（8.42 ms GPU，2364 MB VRAM）。该实测数据为后续 **Hybrid 生存渲染路径（光栅主可见性 + Ray Query 阴影/DDGI/反射）** 提供了明确的性能对照基线与目标区间。

## 结论、可回退基线与下一步

- **判定**：**`PASS`**（`M0 / T03b` 闭环完成，M0 全部任务 `T01` / `T02` / `T03a` / `T03b` 均已验收通过）。
- **可回退基线**：
  - M0 全量 CI 通过基线：`3e6923bbb7ee2c867b9aadb30fbed21330592acf`
  - M1a RenderLab 通过基线：`623cb267fb6a3d060753cf1de7f1901ca6250f8b`
  - 纯净上游基线：`8dfb2a7ed42e5d85160aebf2b907ea65d414aa47`
- **下一条任务**：全面聚焦 **M1b（T05 / T06）**——在 `hybrid_core` 中实现程序化几何 + 32 B/px G-buffer（含深度解析参考验收），并接入统一顶点/索引构建的 BLAS/TLAS 与 `rayQueryEXT` 单太阳阴影回归。
