# 2026-12-30 · M4a 局部直接光、3D 视锥分簇与 RT 局部硬影（含 CI 提速）

## 摘要与构建证据
- **RenderLab 轻量 CI**：Run [`52749269571`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52749269571) · SHA `1c3a9f17`（`2m 47s`，L0 全部 `hybrid_core_tests` 与共享 `hybrid_light_cluster_comp.spv` 全绿）。
- **全量 Fabric CI（已接入提速优化）**：
  - 首轮 M4a 构建 Run [`52750951725`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52750951725)（冷缓存 `12m 55s`，Native `8m 40s`）全绿。
  - 校准修复后暖缓存构建 Run [`52754059400`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52754059400) · SHA `18d4d43ae359bb70aa694713972c37ab5a608535`（**总计 `6m 14s`**，相比优化前 `17m 09s` 提速约 **64%**；Native 编译从 `13m 14s` 压至 **`3m 51s`**，`ctest` `2s`），JAR SHA-256 `2ae34a2f...`，DLL SHA-256 `5f68fe3f...`。
- **CI 提速改动**（`987c0d45` / `1c3a9f17` / `e0726380` / `f6b0c198`）：切至 `Ninja Multi-Config` + `ilammy/msvc-dev-cmd` + `sccache v0.23.0`（本地磁盘 `C:\sccache-cache` + `actions/cache@v4`）+ Vulkan SDK / NGX DLSS 缓存；在 `native/CMakeLists.txt` 清除 FidelityFX 对 `CMAKE_GENERATOR_PLATFORM` 的污染、禁用未用的 NRD DXIL/DXBC 着色器并为 NRD 7 个 `/Zi` 源文件绕过 `sccache`。

## M4a 核心架构落地（`5588bad5` + `18d4d43a`）
1. **共享无 JVM 契约**：新增 `local_light_contract.hpp`（`HybridLocalLight` 64B、`HybridCluster` 32B、`HybridClusterUBO` 176B、`HybridLocalLightStats` 32B）与 `hybrid_local_light.glsl`，保持 `WorldUBO` / `SkyUBO` / `PBRVertex` / `ChunkPackedData` / 外部 5 输出零破坏。
2. **Java 光源唤醒与实体/掉落物聚合**：
   - 修复 `PipelineSettings.castsBedrockGlow()` 在 Hybrid 下启用并在 `ChunkManager.update()` 监听触发重建，唤醒 6 条上游光源采集链路。
   - 新增 [DroppedLightAggregator.java](../../../common/src/main/java/com/g2806/radiante/client/render/DroppedLightAggregator.java) 与 6 项单测 [DroppedLightAggregatorTest.java](../../../common/src/test/java/com/g2806/radiante/client/render/DroppedLightAggregatorTest.java)：严格同方块格+同色桶归组（0 跨墙合并）、物理坐标抗 bobbing 抖动、亮度饱和封顶不乘堆叠数、Top-32 限额+`0.92×` 滞回与溢出计数。
   - 补齐他方玩家/生物手持灯、自发光实体代表点光与 `keepsLightOutOfView()` 镜头外保留；通过 `PBRVertexWriter` 未使用 `v0.norm.y` 零 JNI 变更传递 `LightInfo::hybridSourceTag`（保持 `normal.y == 0` 零影响 PT/Flux）。
3. **区块代理归约 + 3D 分簇 + 硬件 Ray Query 局部硬影**：
   - `chunk_geometry.cpp` 在 PT `kMaxCopies=64` 之前分支出 `reduceHybridChunkLights()` 存入独立 `Chunk1::hybridLights` 与 `Chunks::hybridLightSlots_`（点光 1:1、岩浆 4×4 合并、发光方块面按块/面归约）。
   - 新建共享 `hybrid_light_cluster.comp`（`16×16×24` Reverse-Z 对数分簇、`invUnjitteredProj` 自动兼容游戏 Y-flip 与 RenderLab Y-down、每簇 Top-8 固定槽 + 溢出统计）。
   - `HybridModule` 汇总双手持灯（`priorityBias = 1e4`）、区块代理（视锥球相交保留镜头外光源）与实体/掉落物代理（燃烧实体 4 侧合 1、滞回 `1.08×`、熄灭即退），异步无阻塞读回统计。
   - `hybrid_lighting.comp` 每像素从所在簇选 Top `maxLocalRaysPerPx`（默认 2）发起硬件 Ray Query 局部硬影（复用镂空与 RGB 透射；超出额度候选灯严格不加直射），新增 `local_light` 与 `cluster_density` 调试视图。

## L1 RenderLab 无标签 GPU 验收（RTX 5060 · `1280×720` · 80 帧）
本地证据：`results/renderlab/m4a_replay` 与 `results/renderlab/m4a_replay_debug`（Run `52749269571`）。
- `light_cluster` GPU P50 **`0.0184 ms`**（17 盏灯海满载 `0.0557 ms`）。
- **单墙双室隔离（`frame_0000`, `local_light` 视图）**：亮室均值 `58.41`，1 格实墙后暗室均值 **`0.0000`**（最大像素 **`0 / 255`**，0.00% 漏光）。
- **首有效帧响应**：`frame_0010` 开灯、`frame_0020` 移灯、`frame_0030` 拆墙开孔、`frame_0040` 补墙、`frame_0050` 关灯（全屏均值 **`0.0000`**）均在事件当帧立即响应。
- **镜头外灯 & 灯海溢出**：`frame_0060` 相机背后灯正确入簇并投射前景柱硬影；`frame_0070` 16+1 灯海 `active=17`、`maxCluster=8`、`clusterOverflows=361,334`、`skippedNoEvidence=3,702,840`，高优绿灯稳定胜出。

## L2 实机验收（RTX 5060 Laptop · `1920×1080` · Native · 关 FG）

### 1. `RadianteHybridBench` 画质与功能复测（`results/bench/m4a2_20261230_210025`）
首轮实测发现火把中心硬影射线截断过短导致墙面 3 处自遮挡黑三角，且海晶灯/火把增益偏暗、手持与放置比例不一；经 `18d4d43a` 调整 `hybridLocalShadowTMax`（`min(0.05 + 1.50 * r, 0.46)`）与亮度标定（`kHybridLocalLightGain = 7.5`，手持/放置 1:1）后复测结果：

| 机位 / 场景 | 最终图均值 | `local_light` 均值 / 最大值 | 验证结论 |
|---|---:|---:|---|
| `d03_on`（海晶灯块代理） | `28.34` | `25.24 / 124` | 亮度层级高于 14 级火把，底座硬影锐利 |
| `d03_torch`（放置火把） | `21.79` | `20.44 / 122` | 自遮挡黑三角 100% 消除，暖色照明均匀 |
| `d03b_lit_nb`（1 格实墙后暗室） | `2.00` | **`0.00 / 0`** | `1,619,071 / 1,619,071` 射线全遮挡，**0% 漏光** |
| `d03b_dual_held`（火把+灵魂灯笼） | `21.31` | `20.09 / 68` | 双手持灯双色阴影清晰，`/clear` 后立即归零 `0.00 / 0` |
| `d03b_dropped`（掉落火把代理） | `20.21` | `18.87 / 137` | 掉落物暖光与方柱硬影准确，`/kill` 后立即归零 `0.00 / 0` |
| `d08b`（矿道海晶灯） | `29.12` | `7.38 / 132` | 顺阶平滑照明，无拐角漏光 |

### 2. 真实地形性能实测（`RadianteM3dTerrainV1`，RD=12，1080p Native 关 FG，`results/perf/20261230_210227_256`）

| 场景 | 平均 FPS | 1% Low | P99 ms | GPU 总计 | `gbuffer` | `light_cluster` | `lighting` | 活跃灯 / 射线 |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| `forest` | **`234.1`** | `144.5` | `6.37` | `3.71 ms` | `1.62 ms` | `0.49 ms` | `0.50 ms` | 地下洞穴/熔岩口袋入簇 |
| `nether`（熔岩海满载） | **`211.0`** | `122.4` | `7.33` | `4.19 ms` | `0.68 ms` | `1.86 ms` | `0.82 ms` | `active=1024`（`13,990` 候选封顶），`2.13M` 局部射线 |

## 结论与下一步（M4b）
- **结论**：**PASS**。M4a 全部功能门槛、单墙 0% 漏光、首有效帧响应与真实帧率（满载下界仍 >210 FPS）均已通过。
- **M4b 明确方向**：
  1. **活跃簇标记（G-buffer 深度裁剪空簇）**：将 `hybrid:light_cluster` 在满载下界从 `1.86 ms` / 森林 `0.49 ms` 压至 `< 0.25 ms`；
  2. **太阳/月亮 RT 软影 + 局部灯可见性缓存 + 时空降噪**（含动态场景版本与 `lightChanges` 局部失效）。
