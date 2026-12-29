# M1a 独立无 JVM `hybrid_core`、RenderLab 离屏宿主与轻量 Windows CI 验收

- **日期**：2026-12-29
- **里程碑 / 任务**：`M1a` / `T04`
- **假设**：在不引入任何本机编译工具链、不依赖 JVM/JNI/Minecraft/窗口/交换链的前提下，新增静态链接 `/MT` 的 `hybrid_core` + `renderlab.exe` 与独立轻量工作流 `.github/workflows/renderlab-windows.yml`，能够将日常原生/RenderLab 云构建耗时从冷编 `29m 15s` 降至数分钟内，并在本机 RTX 5060 Laptop GPU 上跑通 `doctor` 与首张离屏出图（含真实 Vulkan GPU 时间戳）。
- **唯一变量**：建立 `M1a` 最小无 JVM `hybrid_core` 骨架、`renderlab.exe` CLI（`doctor` + `render`）、`hybrid_core_tests` L0 单测与轻量 `renderlab-windows.yml` CI（未触碰上游渲染管线/Java/JNI 逻辑）。

## 构建与产物证据

- **仓库与分支**：`QLFY233/FirstPrinciple` @ `hybrid/dev`
- **上游基线 SHA**：`8dfb2a7ed42e5d85160aebf2b907ea65d414aa47`（`mc/26.4`）
- **上一 M0 可回退 SHA**：`3e6923bbb7ee2c867b9aadb30fbed21330592acf`（Full CI Run `52511990287`）
- **本次候选 SHA**：`623cb267fb6a3d060753cf1de7f1901ca6250f8b`
- **CI Run ID**：[`52519660419`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52519660419)（`renderlab-windows.yml`，attempt `1`，总耗时 **`1m 56s` 冷构建**，较 M0 全量冷构建 `29m 15s` 提速约 **15x**）
- **Runner 与工具链**：
  - `windows-2025` / `ImageVersion = 20261213.340.1` / `Windows-2025Server-10.0.26100-SP0`
  - Vulkan SDK `1.4.341.1`（Authenticode 有效 + 锁定安装包 SHA-256 `BCF2D75AA9556889AB974858666E20B3655B6055A0DB704CCB47279FF33B5BFE`，并已接入 `actions/cache@v4`）
  - MSVC 运行库：静态 `/MT`（`HYBRID_STATIC_MSVC_RUNTIME=ON`）
  - **PE 动态导入表审计**：`["KERNEL32.dll"]`（零 `VCRUNTIME140*.dll` / `MSVCP140*.dll` / `UCRTBASE.dll` / `vulkan-1.dll` 静态导入，`volk` 运行时按需加载 `vulkan-1.dll`）
- **产物与 SHA-256（本机复核全部一致）**：
  - 本地目录：`downloads/52519660419/renderlab-win64-623cb267fb6a3d060753cf1de7f1901ca6250f8b-1/`
  - `renderlab.exe`：`77fe5835c5a959b1f5cfb578cbd632fd6834ed911f60e8d8ca7ec0be55abbba4`
  - `shaders/world/hybrid/m1a_triangle_vert.spv`：`fb6f6bd96d705967919e3a948fb5beb8444dc661d8271525896c28000708b105`
  - `shaders/world/hybrid/m1a_triangle_frag.spv`：`3d4ee44a634da65cbefae8e6ac0c7197825ef7e182a56bb385393ed8f9ee7c6c`

## 轻量 CI 分步耗时（Run `52519660419`，首次冷缓存）

| 步骤 | 结果 | 耗时 |
|---|---|---:|
| Checkout (`actions/checkout@v7`) | PASS | 15s |
| Ensure Vulkan SDK `1.4.341.1` (cold install + SHA256 + Authenticode) | PASS | 30s |
| Configure & build `hybrid_core` + `hybrid_shaders` + `renderlab` + `hybrid_core_tests` (`/MT`) | PASS | 54s |
| Run L0 CPU tests (`ctest` / `hybrid_core_tests`) | PASS | 1s |
| Verify PE imports, runner `doctor` (`BLOCKED` exit 3) & package artifact | PASS | 1s |
| Upload artifact (`renderlab-win64-*`) & save caches | PASS | 9s |
| **合计** | **PASS** | **1m 56s** |

> 同步已为 `.github/workflows/hybrid-windows.yml` 补充 `setup-java` 的 `cache: 'gradle'` 与 Fabric Loom 缓存，后续全量 Fabric 构建亦将受益。

## 本机 RTX 5060 GPU 实测结果（L1，无窗口 / 无交换链 / 关 FG）

### 1. `renderlab.exe doctor --json results/m1a/doctor.json`（退出码 `0`）

- **Vulkan Loader**：可用，实例 API `1.4.341`
- **枚举设备**：2 台物理 GPU，自动选中独立 GPU `[0]`
  - **`[0]` NVIDIA GeForce RTX 5060 Laptop GPU**（`DISCRETE_GPU`，Vendor `0x10de`，Device `0x2d19`）
    - API `1.4.351` · 驱动 `NVIDIA (617.14)` · UUID `f42a4c3686911efff8f3e63b98c4e78a` · LUID `f2e8000000000000`
    - 显存：`7899.00 MiB` Device-Local；`VK_EXT_memory_budget` 支持（OS 预算 `7131.00 MiB`，当前占用 `0.00 MiB`）
    - 队列族 `0`：Graphics + Compute + Transfer，`queueCount = 16`，`timestampValidBits = 64`，`timestampPeriod = 1.00 ns`
    - 全部 8 项必需能力（`vulkan_1_2`、`graphics_compute_queue`、`gpu_timestamps`、`buffer_device_address`、`timeline_semaphore`、`deferred_host_operations`、`acceleration_structure`、`ray_query`）与 7 项扩展信息（含 `vulkan_1_4`、`dynamic_rendering`、`synchronization2`、`memory_budget`）均为 `true` → `hybridCapable = true`
  - **`[1]` AMD Radeon(TM) 610M**（`INTEGRATED_GPU`，Vendor `0x1002`，Device `0x164e`）
    - API `1.3.302` · 驱动 `24.30.34.07` · Device-Local `512.00 MiB`（预算 `486.40 MiB`）· `timestampPeriod = 10.00 ns` · `hybridCapable = true`
- **无 RT 设备阻断实证**：在无独立 RT GPU 的 GitHub `windows-2025` runner 上，`renderlab.exe doctor` 实测返回退出码 `3` 并写出 `status: "BLOCKED"` 的 `renderlab.doctor/1` JSON；L0 CPU 单测同步覆盖了缺失 `ray_query`、`acceleration_structure`、`buffer_device_address`、`gpu_timestamps` 及强制指定无 RT 设备时拒绝静默回退（退出码 `3`）的全部断言。

### 2. 首张离屏出图与真实 Vulkan GPU 计时（`render --scene triangle --width 1280 --height 720 --frames 10`）

- **逻辑设备启用的 Hybrid 特性**：`bufferDeviceAddress` + `timelineSemaphore` + `VK_KHR_acceleration_structure` + `VK_KHR_ray_query` + `VK_KHR_deferred_host_operations`（实际通过 `vkCreateDevice` 验证）
- **输出证据路径（本地 `results/m1a/`，gitignored）**：
  - `results/m1a/doctor.json`
  - `results/m1a/triangle-1280x720/color.png`（SHA-256 `4f592cad578d52c4dd8bacf2aa5db0b55e8e8af0e954eb8e1c5d309fa498b0f0`）
  - `results/m1a/triangle-1280x720/run.json`
  - `results/m1a/triangle-1280x720/gpu-timings.json`
- **画面与确定性校验**：
  - 分辨率 `1280x720`，`nonZeroPixels = 921600 / 921600`，`nanOrInfCount = 0`，中心像素 RGBA `(191, 186, 180, 255)`，目视确认居中宽高比修正的 RGB 插值三角形与边界线清晰无伪影。
  - 重复运行（`triangle-1280x720-repeat`）像素缓冲区 SHA-256（`95b1a35d950968fd40afeb14395814523f011404ab868d5542cfee94709d035a`）与 PNG SHA-256 100% 字节一致。
- **真实 GPU 时间戳耗时（10 帧，RTX 5060，`timestampPeriod = 1.0 ns`）**：
  - `offscreen_raster_triangle`：`0.0039 ms – 0.0074 ms`（稳态约 `0.0040–0.0045 ms`）
  - `readback_copy`（1280×720 RGBA8 读回）：稳态约 `0.249–0.253 ms`（第 9 帧电源/总线抖动尖峰 `1.0807 ms`）
  - `frame_total`：**min `0.2635 ms` · P50 `0.2654 ms` · P95 `0.7228 ms` · max `1.0948 ms`**
  - CPU `record+submit+wait`：min `0.3181 ms` · P50 `0.3428 ms` · max `1.3588 ms`
- **负向退出码实测**：`doctor --device 99` → 退出码 `2`；`render --scene unknown` → 退出码 `2`；`render --shader-dir <missing>` → 退出码 `4`。

## 分层检查结果

- **L0（CI 编译 + `hybrid_core_tests` CTest + PE `/MT` 便携审计 + runner `doctor` 阻断检查）**：`PASS`
- **L1（本机 RTX 5060 RenderLab `doctor` + 离屏渲染 + GPU 时间戳 + 重复确定性）**：`PASS`
- **L2（本机独立 MC 26.4.1 实例加载 M0 JAR）**：`BLOCKED`（待完成 `T03b`，本轮未改动上游 JAR 逻辑）
- **L3（干净长跑）**：`NOT_RUN`

## 结论与下一步

- **判定**：`PASS`（**M1a / T04 验收通过**）
- **可回退基线**：`623cb267fb6a3d060753cf1de7f1901ca6250f8b`（M1a 通过） / `3e6923bbb7ee2c867b9aadb30fbed21330592acf`（M0 全量 CI 通过）
- **下一条任务**：
  1. 保留并完成 M0 收口项 `T03b`（独立 Fabric 26.4.1 实例加载 M0 JAR）。
  2. 进入 **M1b / T05–T06**：在 `hybrid_core` 中加入单方块/房间几何、G-buffer + 解析参考深度、共用顶点构建 BLAS/TLAS 与单太阳 Ray Query 阴影，以及拆墙自动回归对比。
