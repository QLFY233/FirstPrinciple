# 实验记录：M4b 活跃簇深度裁剪、世界空间可见性缓存、日月/局部 RT 软影与时空降噪

- **日期**：`2026-12-30`
- **里程碑**：`M4b`（M4 完结）
- **提交链（`QLFY233/FirstPrinciple` `hybrid/dev`）**：
  - `2ebe3263`：M4b 主体落地（共享契约 + `hybrid_cluster_mark.comp` + `hybrid_light_cluster.comp` 活跃簇裁剪 + 世界空间可见性缓存 + 日月/局部 RT 软影 + `hybrid_shadow_temporal.comp` / `hybrid_shadow_atrous.comp` + RenderLab `m4b-soft-shadow-cache` + `soft_shadows` 选项与中英本地化）
  - `913c8b96`：3 项 GLSL 精修（整格立方体面光源朝向面外投影消除 `d03` 自遮挡、5-tap 稀疏交叉/对角 À-Trous 与 1-tap 静止重投影把降噪耗时砍 ~34%）
  - `99b02485`：`hybrid_lighting.comp` 流式探查瘦身（删除 8 组 8 元素缓存数组消除 VGPR 溢出，`nether` `hybrid:lighting` 从 `2.639 ms` 降至 `1.315 ms`、`forest` 降至 `0.483 ms`）
- **CI 证据**：
  - RenderLab 轻量构建：Run [`52759166018`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52759166018)（`2m 50s`，L0 CPU 单测 + 着色器 + PE 静态可移植检查全绿）
  - Fabric 全量构建（最终通过）：Run [`52764911125`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52764911125)（SHA `99b02485`，JAR `4db8c5bf...`，DLL `febab852...`，Native + C++ 单测 + `ModuleLayoutTest` / `PresetAssemblyTest` / `LangFilesTest` / `MixinTargetsTest` 全绿）
  - 中间对照构建：Run [`52759172007`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52759172007)（`2ebe3263`）、Run [`52762839597`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52762839597)（`913c8b96`）

## 1. 核心实现摘要

1. **G-buffer 活跃簇深度裁剪（游戏内与 RenderLab 共用）**：
   - 新增 [hybrid_cluster_mark.comp](../../../native/src/shader/world/hybrid/hybrid_cluster_mark.comp)（`16×16×1` 按屏幕 tile 统计深度切片 24-bit 位掩码，兼容游戏内分区 Reverse-Z 与 RenderLab 非分区 Reverse-Z，第一人称手持物保守标记近处切片 `0..5`）。
   - 升级 [hybrid_light_cluster.comp](../../../native/src/shader/world/hybrid/hybrid_light_cluster.comp)：读取 `tileActiveSliceMask`，跳过非活跃簇并在 `4×4×4` workgroup 全空时整组早退，记录 `activeClusterCount`。
2. **世界空间局部灯可见性缓存与动态失效**：
   - 在 [local_light_contract.hpp](../../../native/src/hybrid_core/local_light_contract.hpp) 与 [hybrid_local_light.glsl](../../../native/src/shader/world/hybrid/common/hybrid_local_light.glsl) 定义 `HybridVisCacheEntry`（16B × 65,536 槽 = 1 MiB L2 驻留，内嵌 10-bit `(tag ^ verEpoch)` 校验和防并发撕裂漏光）、192B `HybridClusterUBO`、`splitCameraHalfCell`（双精度半格拆分防止大坐标漂移）与 48B `HybridLocalLightStats`。
   - 缓存键绑定 `(lightStableId64, worldHalfCell, normalAxis6, sceneVersion, lightEpochLo)`；CPU 追踪每盏活跃灯世界位置与亮度以实时递增 `epochLo`，几何/光源变更（`Chunks::geometryVersion()` / `generation()` / `WorldUBO.lightChanges[4]` / 传送）递增 `sceneVersion` 全量失效；每像素 Top-1 保底实测，其余射线优先供给未命中缓存的显著候选灯，**未命中依然严格 0 直射**。
   - 在 [hybrid_lighting.comp](../../../native/src/shader/world/hybrid/hybrid_lighting.comp) 采用流式缓存探查与刷新 `1/4` 写降采样，避免 8 元素数组导致的 VGPR local-memory spill。
3. **日月与局部灯 RT 软影 + 时空边缘保持降噪 + 硬影参照**：
   - 主光源在主世界白天追踪太阳（半角 `0.019 rad`）、夜晚（`sunDir.y < -0.04`）追踪月亮（半角 `0.017 rad`），1 spp IGN+R2 锥面抖动采样，复用镂空与花窗 RGB 透射并输出接触距离 `hitDistNorm`。
   - 局部灯按发射半径切向盘面抖动；整格方块光源（海晶灯/萤石等 `r >= 0.5`）投影至朝向受光点的方块表面外侧 `+0.52` 格做 `±0.38` 格面内采样，根除自身棱角自遮挡且守住单墙 0 漏光。
   - 新增 [hybrid_shadow_temporal.comp](../../../native/src/shader/world/hybrid/hybrid_shadow_temporal.comp)（1-tap 静止快路径 + 2×2 双边世界平面距离拒绝 + 5-tap 深度感知方差裁剪 + 场景/光源变化首帧重置）与 [hybrid_shadow_atrous.comp](../../../native/src/shader/world/hybrid/hybrid_shadow_atrous.comp)（Step 0 5-tap 十字 `stride=1` + Step 1 5-tap 对角 `stride=2` 合并最终着色输出）。
   - 新增运行时布尔属性 `render_pipeline.module.hybrid.attribute.soft_shadows`（默认开；关闭即零开销直通硬影参照），中英文文案已接入（`es_es.json` 按所有者要求复用英文键占位以满足 `LangFilesTest`）。

## 2. L1 RenderLab 无标签 GPU 验收（RTX 5060, `1280×720`）

本地证据目录：`results/renderlab/m4b_verify/`（基于 `m4b-soft-shadow-cache` 60 帧无场景标签合成样例）：

| 验证项 | 实测结果 | 判定 |
|---|---|---|
| 活跃簇裁剪比例与加速 | `86,400 → 3,318` 簇（跳过 **96.16%**）；`lightClusterMs` P50 `0.089 → 0.009 ms`（近 10×，`clusterMarkMs = 0.014 ms`） | PASS |
| 裁剪一致性（关缓存 A/B） | `0 / 921,600` 像素差异（`MAE = 0.000000`, `MaxDiff = 0.000000`） | PASS |
| 4 灯超额（`maxLocalRays=2`）缓存预热 | 亮室均值 `f=0: 110.03 → f=14: 112.25`，第 2 帧起缓存命中率 **`99.97%`**（`1,240,278 / 1,240,704`） | PASS |
| 单墙暗室 0 漏光（含灯移动） | `f=0, 14, 15, 24` 右侧暗室均值 **`0.0000`（max `0/255`）** | PASS |
| 拆/补墙首有效帧失效响应 | `f=25` 拆墙首帧即亮（`50.80`, max `85`）；`f=35` 补墙首帧即归零（`0.0000`, max `0`） | PASS |
| 软影 vs 硬影参照（Phase 4 `f=55`） | 几何深度 `maxAbsDiff = 0.000000`、材质 0 失配，半影区 `1,123` 像素平滑柔化 | PASS |

## 3. L2 游戏内实机验收（RTX 5060 Laptop, `1920×1080`, `RD=12`, Native 关 FG）

### 3.1 画质与功能验证（`RadianteHybridBench`）
- `results/bench/bench_20261230_213135_152`（`2ebe3263`）与 `results/bench/m4b_opt_20261230`（`913c8b96`）：
  - **`d01` 日间与夜晚月亮（`time set 16500`）**：石柱/方块/台阶均投射平滑无噪的接触硬化太阳与月光 RT 软影。
  - **`d03` 海晶灯**：修复整格光源朝向面外投影后，右墙/后墙淡十字自遮挡完全消失（虚假自遮挡从 `754,122` 降至真实底座遮挡 `25,155`），地面底座软影平滑干净。
  - **`d03b` 单墙暗室**：`lit = 0 / occluded = 1,619,071`（**0 漏光**），活跃簇 `8,896 / 195,840`（跳过 **95.46%** 空簇）。
  - **`d05b` 花窗与 `d05c` 双层树冠**：蓝/橙花窗彩色透射投影清晰无糊，窗框与树叶镂空软影边缘锐利自然。

### 3.2 性能迭代实测（`RadianteM3dTerrainV1`，关 FG 真实帧）

| 版本 / 本地证据 | `forest` FPS (1% Low) | `forest` GPU (`cluster_mark` / `light_cluster` / `lighting` / `denoise`) | `nether` FPS (1% Low) | `nether` GPU (`cluster_mark` / `light_cluster` / `lighting` / `denoise`) |
|---|---:|---|---:|---|
| M4a 基线（硬影无缓存）`20261230_210227_256` | `234.1` (`144.5`) | `3.739 ms` (`—` / `0.500` / `0.500` / `—`) | `211.0` (`122.4`) | `4.160 ms` (`—` / `1.834` / `0.806` / `—`) |
| M4b 首版 `20261230_213722_542` (`2ebe3263`) | `180.7` (`115.8`) | `4.985 ms` (`0.047` / `0.121` / `0.647` / `1.405`) | `177.1` (`110.2`) | `5.102 ms` (`0.046` / `0.320` / `1.915` / `1.290`) |
| M4b 降噪精修 `20261230_215436_939` (`913c8b96`) | `190.4` (`118.1`) | `4.713 ms` (`0.047` / `0.133` / `0.839` / `0.927`) | `164.8` (`100.3`) | `5.504 ms` (`0.049` / `0.341` / `2.639` / `0.872`) |
| **M4b 最终版 `20261230_220604_791` (`99b02485`)** | **`201.7`** (`118.0`) | **`4.426 ms`** (`0.050` / **`0.143`** / **`0.483`** / **`0.996`**) | **`210.5`** (`124.6`) | **`4.110 ms`** (`0.048` / **`0.347`** / **`1.315`** / **`0.900`**) |

- 下界满载（`active=1024 / 13,990` 候选，`activeClusters=7,983` 跳过 **95.92%** 空簇，`visHits=1,265,923`）在开启 RT 软影、时空降噪与世界空间可见性缓存后，总 GPU 耗时反而较 M4a 硬影下降至 **`4.110 ms`（`210.5 FPS`）**；主世界森林 **`201.7 FPS`（`4.426 ms`）**，远超 100 FPS 成品目标。

## 4. 已知限制与下一步

- **M4 全部收官**，下一里程碑进入 **M5（采光与间接光 DDGI）**：先落地近/中层滚动探针网格、实心内探针重定位、单跳窗光与彩色反弹、探针可视化与单墙防漏/封窗失效验证，独立验证后再扩展多跳反馈。
- 遗留 `BLOCKED` 项不变：M3d DLSS SR Quality `-Mode Both` 对照待补跑；`voxy_mc_26_4` 待 M7 前复查。
