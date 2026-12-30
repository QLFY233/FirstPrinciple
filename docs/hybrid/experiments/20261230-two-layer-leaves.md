# 2026-12-30 · Hybrid 固定双层树冠单变量实测

## 背景与实现
- 基线 A：`ed7f5c82`（Run `52739705486`，JAR `e372fb7e...`，DLL `36606ecb...`）——剔除全部相邻树叶共享面。
- 候选 B：`cae1cf6d`（Run [`52746720345`](https://github.com/QLFY233/FirstPrinciple/actions/runs/52746720345)，JAR `fbbd2046...`，DLL `70a24a94...`）——实现[固定双层树冠](../guides/rendering-and-lod.md#hybrid-固定双层树冠)：
  - 抽取零分配纯逻辑 [HybridLeafCulling.java](../../../common/src/main/java/com/g2806/radiante/client/render/HybridLeafCulling.java) 及完整单测 [HybridLeafCullingTest.java](../../../common/src/test/java/com/g2806/radiante/client/render/HybridLeafCullingTest.java)（覆盖 1/2/3/≥4 格厚、混合非树叶邻格与跨区块段边界）。
  - 在 [ChunkManager.java](../../../common/src/main/java/com/g2806/radiante/client/render/ChunkManager.java) 仅对 Hybrid 模式按 6 方向保留外表面及外表面向内 1 格的第二层；2 格厚时仅保留正轴向唯一共享面并分流至 `"cutout_double_sided"` 组。
  - 在 [hybrid_module.cpp](../../../native/src/prism/render/modules/world/hybrid/hybrid_module.cpp) 为 `"cutout_double_sided"` 增设静态与风动两条 `VK_CULL_MODE_NONE` 管线，保证开/关风动均双面可见且 RT 阴影仅命中一次，不改变其余方块背剔及 PT/Flux/玻璃规则。

## 实机单变量 A/B 结果（RTX 5060 Laptop · 1920×1080 · RD=12 · Native · 关 FG）

测试世界 `RadianteM3dTerrainV1` `forest` 固定机位（同种子 `-463696892`、同曝光/天气/风动），本地证据：基线 `results/perf/20261230_202244_106`、候选 `results/perf/20261230_202422_927`。

| 指标 | 基线 A (`ed7f5c82`) | 候选 B (`cae1cf6d`) | 增量 |
|---|---:|---:|---:|
| 平均 FPS | `291.3` | `273.4` | `-6.1%` |
| 1% Low FPS | `165.9` | `160.7` | `-3.1%` |
| P99 帧时 | `5.51 ms` | `5.78 ms` | `+0.27 ms` |
| GPU 总耗时 | `2.88 ms` | `3.13 ms` | `+0.25 ms` |
| `hybrid:gbuffer` | `1.51 ms` | `1.68 ms` | `+0.17 ms` |
| `rt:wind` | `0.09 ms` | `0.11 ms` | `+0.02 ms` |
| `hybrid:lighting` | `0.31 ms` | `0.28 ms` | `-0.03 ms` |

## 画面与回归验收
- **画质对照（`forest`）**：厚树冠空壳透天/透水现象显著消除，透过第一层孔洞可见第二层叶面层次，单格薄叶边缘仍通透，地面斑驳投影更自然，无共面闪烁或接缝。
- **`RadianteHybridBench` 回归（`results/bench/bench_20261230_202558_584`）**：`d01` 正向对齐、`d03b` 密封暗室纯黑 0 漏光、`d05c` 三种 2 格厚持久树叶柱双层结构清晰、无 Z-fighting 与接缝。
- **结论**：**PASS**。
