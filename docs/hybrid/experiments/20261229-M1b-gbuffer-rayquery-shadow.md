# M1b 实验记录：共享几何 G-buffer、BLAS/TLAS Ray Query 太阳阴影与自动回归对比

- **日期**：`2026-12-29`
- **对应里程碑 / 任务**：`M1b`（`T05` 程序化单方块与解析深度校验 + `T06` 同源几何 BLAS/TLAS 硬件 Ray Query 太阳阴影 + `T07` `--config`/`--set` 与 `compare` 自动回归工具）
- **开发分支 / 提交**：
  - 功能实现：`af291d04bf997a1c3c284d8be4b6b6ab44ae089c`（Run [`52521597177`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52521597177)，`1m 52s`）
  - 绕序修复：`6c14302c1057d3b7ae645d87b235974bcc1945be`（Run [`52522259893`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52522259893)，`1m 49s`，命中 Vulkan SDK 与 CMake 缓存）
- **可回退基线**：`623cb267fb6a3d060753cf1de7f1901ca6250f8b`（M1a 通过）

## 1. 改动文件清单

- 共享内核与场景：`native/src/hybrid_core/procedural_scene.{hpp,cpp}`、`native/src/hybrid_core/m1b_renderer.{hpp,cpp}`、`native/src/hybrid_core/compare.{hpp,cpp}`、`native/src/hybrid_core/image_io.{hpp,cpp}`、`native/src/hybrid_core/CMakeLists.txt`
- Hybrid 着色器：`native/src/shader/world/hybrid/m1b_gbuffer.{vert,frag}`、`native/src/shader/world/hybrid/m1b_sun_shadow.comp`
- CLI 与 CPU 单测：`native/src/tools/renderlab/main.cpp`、`native/src/tools/renderlab/hybrid_core_tests.cpp`
- 轻量 CI：`.github/workflows/renderlab-windows.yml`

## 2. CI 产物与本地校验（Run `52522259893`）

- 产物目录：`downloads/52522259893/renderlab-win64-6c14302c1057d3b7ae645d87b235974bcc1945be-1/`
- 静态运行库与 PE 导入：`/MT`，`pe_imports = ["KERNEL32.dll"]`（零第三方 DLL 依赖）
- 本地全量 SHA-256 校验通过（6/6）：
  - `renderlab.exe`: `aa1c1656268c386821726b4b9ccf18de1c301a9609944f23f0907344fcb94348`
  - `shaders/world/hybrid/m1b_gbuffer_vert.spv`: `33b3f965e8f6284e893499f6ae792bb744e9e39e1390f1a2201e406fc0bdef34`
  - `shaders/world/hybrid/m1b_gbuffer_frag.spv`: `55c1188146dadbcce068fd47d5a3bcdc135e8da517713d51ac5d53baa8574c29`
  - `shaders/world/hybrid/m1b_sun_shadow_comp.spv`: `2894825d2905c579c431d06e503bdf76a2c2cb0162fbc67ffefb8c5539917c3b`
  - `shaders/world/hybrid/m1a_triangle_vert.spv`: `fb6f6bd96d705967919e3a948fb5beb8444dc661d8271525896c28000708b105`
  - `shaders/world/hybrid/m1a_triangle_frag.spv`: `3d4ee44a634da65cbefae8e6ac0c7197825ef7e182a56bb385393ed8f9ee7c6c`
- L0 CPU 单元测试：全部通过（场景构建、解析深度/反投影往返、`--set` 类型与未知键校验、`compare` 回归拦截）。

## 3. 首轮实机发现与单变量修复

首轮下载 Run `52521597177`（`af291d04`）在 RTX 5060 上运行 `single-block` 时，**T05 解析深度检查立即捕获真实管线缺陷**：
- 实测中心深度 `0.9733754` vs 期望 `0.9619239`（误差 `0.01145`，退出码 `5`），画面呈方块内壁（背面），且 `room` 中 `occludedRays=0`。
- **根因**：`buildCameraMatrices()` 对 Vulkan 帧缓冲做了 `proj[1][1] *= -1.0f` 翻转后，右手系外向 CCW 面在 Vulkan 顶左帧缓冲中仍保持逆时针（signed area < 0），而 `m1b_renderer.cpp` 误配 `VK_FRONT_FACE_CLOCKWISE` 导致正面被剔除。
- **修复**：提交 `6c14302c` 改为 `VK_FRONT_FACE_COUNTER_CLOCKWISE` 并重跑 Run `52522259893`，全项一次通过。

## 4. 本机 RTX 5060 实测数据（`1280x720`，关 FG）

测试设备：`NVIDIA GeForce RTX 5060 Laptop GPU`（Vulkan API `1.4.351`, NVIDIA Driver `617.14`, `timestampPeriod = 1.0 ns`）。

### 4.1 T05：`single-block`（S00 解析参考深度校验）
- 共享缓冲：`48` 顶点 / `24` 三角形（Raster G-buffer 与 BLAS 共用同一 `VkBuffer`）
- 中心像素 `(640, 360)` 解析校验：
  - `expectedViewZ = 2.5`
  - `expectedDepthNdc = 0.9619238973`
  - `actualDepthNdc   = 0.9619237781`
  - **`absDepthError = 1.192e-7`**（1 ULP FP32，远优于 `< 1e-4` 阈值）
  - `actualMaterialId = 2 == expectedMaterialId = 2` -> **`passed = true`**
- 射线统计：`surfacePixels = 449,772`，`dispatchedRays = 449,772`，`occludedRays = 6,004 (1.33%)`，`litRays = 443,768`
- 输出校验：`final.png` SHA-256 `6ee2d0f6...`，`sun-visibility.png` SHA-256 `2b856d4e...`

### 4.2 T06：`room` 同源几何 + 镜头外遮挡柱 Ray Query 太阳阴影
- 基线 `room-A`（`10` 帧，`144` 顶点 / `72` 三角形，`wall.present=true, pillar.present=true, sun.mode=ray_query`）：
  - 射线统计：`surfacePixels = 633,424`，`dispatchedRays = 626,306`，`occludedRays = 153,624 (24.53%)`，`litRays = 472,682`
  - **GPU 分 Pass 耗时（P50 / Mean / P95，单位 ms，关 FG）**：
    - `as_build`: `0.1145` / `0.1153` / `0.1229`
    - `gbuffer_raster`: `0.0304` / `0.0308` / `0.0340`
    - `sun_shadow_ray_query`: `3.8063` / `3.9707` / `4.9163`（见第 5 节性能备注）
    - `readback_copy`: `0.0002` / `0.1967` / `1.9652`（仅末帧回读）
    - `gpu_total`: `3.9975` / `4.3136` / `5.7619`
    - `cpu_record_submit_wait`: `4.1772` / `4.6422` / `6.0078`
  - 输出校验：`final.png` SHA-256 `6cfcd7bc...`，`sun-visibility.png` SHA-256 `47a54ec9...`

### 4.3 T06 & T07：A/B 回归对比与负面用例矩阵

| 用例 | 命令 / 对比组 | 深度变化像素 | MaterialID 失配 | Sun Visibility 变化 | Final RGB 变化 | 退出码 | 结论 |
|---|---|---:|---:|---:|---:|---:|---|
| 确定性自比 | `room-A` vs `room-A` (`regression --expect-same-geometry`) | `0` | `0 (0.00%)` | `0 (0.00%)` | `0 (0.00%)` | `0` | PASS |
| 开关太阳光 | `room-A` vs `room-sun-off` (`--set sun.mode=off`) | `0` | `0 (0.00%)` | `472,682 (51.29%)` | `472,682 (51.29%)` | `0` | PASS（`dispatchedRays=0`） |
| **镜头外遮挡柱** | `room-A` vs `room-no-pillar` (`--set pillar.present=false`) | **`0`** | **`0 (0.00%)`** | **`138,996 (15.08%)`** | **`138,996 (15.08%)`** | **`0`** | **PASS（主几何 0 变化，镜头外遮挡精确投射阴影）** |
| 视锥内拆墙（inspect） | `room-A` vs `room-no-wall` (`--set wall.present=false`, `inspect`) | `21,658` (max `0.0069`) | `21,658 (2.35%)` | `20,941 (2.27%)` | `35,481 (3.85%)` | `0` | PASS |
| 视锥内拆墙（负面拦截） | `room-A` vs `room-no-wall` (`regression --expect-same-geometry`) | `21,658` | `21,658 (2.35%)` | `20,941 (2.27%)` | `35,481 (3.85%)` | **`5`** | PASS（精准拦截 6 项几何漂移） |
| JSON 配置 + `--set` 覆盖 | `--config` (`sun.mode=off`) + `--set sun.mode=ray_query` vs `room-A` | `0` | `0 (0.00%)` | `0 (0.00%)` | `0 (0.00%)` | `0` | PASS |
| 非法参数负面测试 | `--set nonexistent.key=1` | - | - | - | - | **`2`** | PASS |

视觉复核（`single-block/final.png`、`room-A/final.png`、`room-A/sun-visibility.png`、`room-no-pillar/final.png`、`cmp-no-pillar/sun-visibility-diff.png`）：方块、隔墙、红陶块及镜头外柱子投射阴影边缘锐利，无阴影痤疮（shadow acne）或自相交噪点。

## 5. 已知工程观察与下一步

- **原子计数热点观察（留待 M2/优化项）**：当前 `m1b_sun_shadow.comp` 为准确统计每像素射线数，在 62.6 万个存活线程上对同一全局 `RayStatsBuffer` 执行了多达 3 次无规约 `atomicAdd`，造成明显全局原子竞争（导致 720p 单太阳光追踪 Pass 达 `3.81 ms`）。后续在 M1c/M2 中改为 workgroup/subgroup 局部规约（`subgroupAdd` / `shared` 累加后每组仅 1 次全局原子加）并做成可开关诊断计数后，真实 RTX 5060 太阳阴影耗时预计可降至 `< 0.5 ms`。
- **下一步（M1c / T08）**：实现 `.rlscene` v1 场景加载与校验器、在 Radiante 中挂接最小侵入的真实区块/相机/太阳抓取导出器，并完成真实 MC 26.4.1 区块 180 帧离线回放验收；合并前触发一次全量 `hybrid-windows.yml`。
