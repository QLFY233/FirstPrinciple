# Radiante Hybrid 当前状态（L1 实时记录）

> 本文件是当前进度、已通过提交、阻塞项与下一步命令的唯一事实源。每次完成可验证步骤后更新。

## 总览

| 字段 | 当前值 |
|---|---|
| 当前里程碑 | M0–M4 已通过 · **M5 游戏双室、彩墙反弹、独立天空光辅助与多次反弹彩窗通过，实机 DDGI 预算未通过** |
| 当前任务 | [M5 采光和间接光](experiments/20261231-M5-ddgi-renderlab.md)，双室、洞口、真实区块已离屏回放。游戏画质基线仍为 [M4](experiments/20261231-M4-lighting-regression.md)，[Hybrid RR 四档对照](experiments/20261231-hybrid-rr-gpu.md)已完成。 |
| 成品目标 | Hybrid 默认最高画质，可调性能与风格 · RTX 5060 Laptop · 原生 1080p · RD=12 · 关 FG 真实平均 **≥ 100 FPS**（完整画面待验收，见[预算](guides/architecture-and-pipeline.md)与[采样规则](guides/renderlab-and-testing.md)） |
| 开发仓库 / 分支 | `QLFY233/FirstPrinciple`（公开，所有者于 2026-12-29 授权） / `hybrid/dev` |
| 上游锁定基线 | `Gabrieli2806/Radiante` @ `mc/26.4` (`8dfb2a7ed42e5d85160aebf2b907ea65d414aa47`) |
| 最近采用的 RenderLab CI | Run [53070884492](https://github.com/QLFY233/FirstPrinciple/actions/runs/53070884492) · SHA `9336d37c36a651fcc162c7d25eee97256ff64610`（14 文件校验、连续移灯、硬影与软影缓存回归通过） |
| 最后通过的全量 Fabric CI | Run [53100284251](https://github.com/QLFY233/FirstPrinciple/actions/runs/53100284251) · SHA `d204ccc109833f51f11c481ac27a29e976b8533c`（打包、验包和性能模式六机位采集通过，关 FG 平均 127.98–221.44 FPS，主世界 DDGI 2.008–2.236 ms） |
| 可回退基线 | `99b024859cd89d732a60068bc3d3777fe82123f2`（M4b 活跃簇裁剪、可见性缓存、RT 软影与降噪通过） / `18d4d43ae359bb70aa694713972c37ab5a608535`（M4a 局部直接光与 RT 硬影通过） / `cae1cf6d26d2086947b309aa7d819f038b0e1da1`（固定双层树冠通过） / `0750471f6e70355e1a7943d647e29948437ecd39`（M3 全部通过 + 7 项实机体验修复） / `e1aacb557dfe902ff8887bc990da9e315e87d209`（M3c T17 通过） / `92912ae30d4bc5cc6b5db893a03ff766009f3482`（M3c T16 通过） / `11860d47918eb02e05a9eb70f563b0a6550309e4`（M3b 全部通过） / `7b27dc74eda9d22fdcdd66d4eb633834ad9e7052`（M3a 全部通过） / `837f0d75f5280d00febf17b52b90f7bc2e658647`（M2 验收通过） / `8dfb2a7ed42e5d85160aebf2b907ea65d414aa47`（纯净上游） |
| 本机测试硬件 | Win11 26300 · Ryzen 9 7845HX · 16 GB RAM · **RTX 5060 Laptop GPU**（API `1.4.351`, drv `617.14`, `7899 MiB` VRAM, budget `7131 MiB`, `timestampPeriod 1.0 ns`, RayQuery/AS/BDA 全支持）+ AMD Radeon 610M · Vulkan Loader `1.4.341.0` · Java `25.0.1 LTS` |
| 最后更新日期 | `2027-01-01` |

日常客户端 `E:\FirstPrinciple_MC` 已同步 Fabric `53100284251`（`d204ccc1`）。[更新脚本](../../tests/hybrid/Update-Client.ps1) 核对 JAR 和 DLL 后再次执行确认跳过重复安装。旧版 `2bbcea46` 留在该实例的 `artifacts/client-53100284251-20270101-232441-969/`。本次未启动日常实例，游戏实测见[隔离副本记录](experiments/20270101-M5-route.md)。

## 进度清单

### M0（云构建与上游基线）
- [x] **T01–T03b**：仓库与 4 层文档初始化、Run `52511990287` 首编校验、Voxy 26.4.1 调研、独立实例 `E:\FirstPrinciple_MC` 采集 1080p 关 FG 的 PT（Native `20.5 fps`）与 Flux（Native `113.9 fps`）基线；详见 [M0](experiments/20261229-M0-ci-and-baseline.md) 与 [T03b](experiments/20261229-M0-T03b-local-mc-baseline.md)。

### M1a / M1b / M1c（无 JVM `hybrid_core`、RenderLab 与真实 MC `.rlscene` 回放）
- [x] **T04 (M1a)**：`hybrid_core` + `renderlab.exe`（`/MT` 仅导入 `KERNEL32.dll`）+ 轻量 CI（`~1m 50s`）；详见 [M1a](experiments/20261229-M1a-renderlab-and-ci.md)。
- [x] **T05–T07 (M1b)**：同源几何 G-buffer + BLAS/TLAS Ray Query 太阳阴影 + `compare` 自动回归（解析深度误差 `1.192e-7`，镜头外柱拆补深度 0 变化、阴影变化 `15.08%`）；详见 [M1b](experiments/20261229-M1b-gbuffer-rayquery-shadow.md)。
- [x] **T08 (M1c)**：`.rlscene` v1 契约 + Radiante 抓取导出器 + 脱离 MC 180 帧真实区块回放（165 区块段 / 336,500 三角形，RTX 5060 `720p` GPU P50 `1.99 ms`）；详见 [M1c](experiments/20261229-M1c-rlscene-and-real-chunk-replay.md)。
- [x] **独立光影测试世界**：[RadianteHybridBench](../../tests/hybrid/bench/README.md)（8 区 15 机位 + 自动脚本），已定位 Flux `d03b` 暗室墙角细亮线精确根因（`sun.comp:25` 背光哨兵误为 `0.0` + `sun_settle.comp:58` 半分辨率引导串扰）；详见 [建图实验](experiments/20261229-hybrid-bench.md)。

### M2（游戏内 `HybridModule` 最小闭环与检查点 #2）
- [x] **T09–T11 游戏内 Hybrid 渲染路径**：
  - `prismrt` 正式链接 `hybrid_core`；新增独立 `HybridModule`（`0` 输入 / `5` 输出）、零拷贝 BDA G-buffer、共享 `hybrid_lighting.glsl` + 距离自适应法线/视向回拉阴影偏置、`hybrid.yaml`、`PresetAssembly` / `Pipeline` / UI `Tracer` / 三语 `lang/*.json`（1,106 键零差异）及 `PresetAssemblyTest`。
  - 全量 CI Run `52661474558`（`14m 41s`）全绿通过原生测试与上游四大单测；修复游戏内 Y 轴底部原点对齐与离线 `HybridCapture` 1:1 视角对齐。
  - **`RadianteHybridBench` 实机验收**：`d01` 正向与 RenderLab 离线回放 1:1 一致，`d02b` 镜头外拆/补柱通过，**`d03b` 暗室 `sun_vis` 100% 纯黑（0 像素漏光）**，`d04`/`d05c`/`d06` 与 Hybrid + FSR3、Flux、PT 切换全绿。
  - **检查点 #2（`RadianteM0Terrain` `1920×1080` `RD=12` 关 FG）**：Hybrid Native（开 Ray Query 阴影）实测 **`310.6 FPS`（GPU `2.44 ms`，VRAM `905 MB`）**，对比同局 Flux Native `113.8 FPS`（GPU `7.96 ms`）与 M0 PT Native `20.5 FPS`（GPU `48.57 ms`）；开关阴影时光照阶段 GPU 摘要相差 **`0.13 ms`**，两档均准备 AS。详见 [M2 实验记录](experiments/20261230-M2-hybrid-module-and-checkpoint2.md)。

### M2 后设计复盘（文档决策）

保留 RT 太阳阴影为开发基线。当前只验证基础区块光栅与二值遮挡，d03b 零漏光仅指太阳可见性。尚未比较 CSM、验证纹理级透射或完成全效果性能测试。见[决策记录](experiments/20261230-M2-design-review.md)。

### M3a（深度与运动）
- [x] **T12 (Reverse-Z)**：内部 `D32_SFLOAT` 深度全面切换至 Reverse-Z（近 `1.0`、远 `0.0`、清 `0.0`、`VK_COMPARE_OP_GREATER_OR_EQUAL`），新增 `normalizeVulkanReverseZProj()` 兼容 `.rlscene` v1 正向投影与 MC 26.4 `glToVulkan` 投影（含有限/无限远平面），同步天空判定（`depth <= 0.0`）与 `1.0 → 0.5` 天空光线反投影，保持上游 5 输出与 `.rlscene` v1 格式不变。RenderLab CI Run `52670377340`（`2m 34s`）与 Fabric CI Run `52670381868`（`11m 39s`）全绿；S00 解析深度误差 `0.0000000`，`m2_d01_align` 离线回放与 M2 逐字节一致，游戏内 `d01` `sun_vis` 掩码 0 失配、`d02b` 拆补柱通过、`d03b` `sun_vis` 0 像素漏光、`d06` 横移视差运动与 FSR3 全绿。详见 [M3a T12 实验记录](experiments/20261230-M3a-T12-reverse-z.md)。
- [x] **T13（实体、方块实体、掉落物、第一人称手持物与动态运动矢量）**：零拷贝复用 `WorldPrepareContext` 实体快照与跨帧 BDA 匹配，新增 `hybrid_entity_gbuffer.{vert,frag}`、Reverse-Z `[0, 0.5]`/`[0.5, 1.0]` 手持物深度分区、`applyHandFovScale()`、手持物贴墙清障与内部 `dynamicMotion` 附件（静态区块 `colorWriteMask = 0` 零额外带宽）。RenderLab CI Run `52673976796`（`2m 10s`）与 Fabric CI Run `52673981102`（`13m 50s`）全绿；游戏内村民/猪/箱子/掉落物/告示牌文字、`FOV=70/110` 手持物、动态运动矢量、FSR3 及 `d01`/`d03b` 回归全部通过。详见 [M3a T13 实验记录](experiments/20261230-M3a-T13-entities-hands-motion.md)。

### M3b（纹素材质与植被风动）
- [x] **T14（共享材质解码与分像素自发光）**：新增无绑定 `world/hybrid/common/hybrid_material.glsl`，接入 `Buffers::textureMappingBuffer()`（附默认 `-1` 回退缓冲），强制 LOD 0 采样 `specular`/`rawMer` 及发光纹素 albedo，采用平方根编码与 `emissionBrightness / 0.12` 标定，支持原版 `EmissionTiles` 分像素遮罩、LabPBR 1.3 / Bedrock MER 与保守材质回退。Fabric CI Run `52678170646`（`14m 26s`）全绿；游戏内点燃熔炉火苗/暗框、火把火焰/木棍、灯笼灯芯/铁框、海晶灯与红石矿斑点逐纹素分离精准（`material_id` 仅发光纹素为 `5u`），`d03b` 暗室 0 像素漏光，1280×720 关 FG 实测 `852 fps`。详见 [M3b T14 实验记录](experiments/20261230-M3b-T14-material-emission.md)。
- [x] **T15（光栅/RT 镂空对齐与双面植被风动/历史拒绝）**：拆分 `ChunkGeometryMeta` 实时风动与静态快照位置偏移，向 `hybrid_lighting.comp` 接入 `WorldPrepareContext` 几何 BDA 地址表与 bindless 纹理实现光栅/RT 镂空 1:1 对齐，新增风动专用 `windyGBufferPipeline_`、交叉植被法线抬升、两步 `util/wind.glsl` 动态运动矢量与离群历史拒绝，并修复 `PipelineSettings.isWindEnabled()` 在 Hybrid 下启用风动编码与 `windStrength = 1.0`。Fabric CI Run `52701375561`（`11m 39s`）全绿；实机验证 `d05c` 树叶与草花镂空投影 1:1 吻合、静止镜头风动位移 `147,006 px`、动态风动运动矢量 `190,108 px`、FSR3 锐利无拖影、`d01` 0 失配、`d03b` 0 漏光（1280×720 关 FG `669 fps`）。详见 [M3b T15 实验记录](experiments/20261230-M3b-T15-cutout-foliage-wind.md)。

### M3c（前向透明与按纹理 RGB 透射）
- [x] **T16（前向水与玻璃、水深吸收与折射）**：新增 `hybrid_transparent.{vert,frag}` 与 `hybrid_transparent_composite.comp` 顺序无关前向透明管线（`transAccum` / `transModulate` / `transRefract`），支持解析水波法线（`common/fft_water.glsl`）、水深 Beer-Lambert 吸收、深度保护屏幕空间折射、水下体积吸收与斯涅尔窗、以及透明/染色/遮光玻璃与冰/史莱姆/蜂蜜前向透射。Fabric CI Run `52703800804`（`18m 06s`）全绿；实机验证 `d05` 1/2/4/8 格水池单调深度吸收与水下斯涅尔窗、`d05b` 三组玻璃后水平灰条笔直贯通与 FSR3 稳定、`d01` 0 失配、`d03b` 0 漏光（1280×720 关 FG `470 fps`）。详见 [M3c T16 实验记录](experiments/20261230-M3c-T16-water-glass-refraction.md)。
- [x] **T17（按纹理累积 RGB 透射与花窗彩色太阳阴影）**：升级 `hybrid_lighting.{glsl,comp}` 为 `vec3` RGB 太阳透射，基于 `uPositionAddrs` 实现双面不透明边框与遮光玻璃（`tinted_glass`）全阻挡、入口面单次计数 RGB 花窗透射阴影（单层与异色叠层无双倍过滤）及最近水平水面 Beer-Lambert 光照衰减。Fabric CI Run `52707408356`（`18m 36s`）全绿；实机验证 `d05b` 蓝/橙花窗光斑与窗框细影、移动太阳投影位移、红+蓝叠层深紫透射与遮光玻璃全黑阻挡、`d05` 水底蓝绿衰减、`d01` 0 失配与 `d03b` 0 像素漏光（1280×720 关 FG `299 fps`）。详见 [M3c T17 实验记录](experiments/20261230-M3c-T17-rgb-transmission-shadows.md)。
- [x] **M3 实机体验反馈修复（7 项视觉打磨）**：开启区块 G-buffer 背面剔除消除草/花/紫水晶/冰刺共面 Z-fighting；Hybrid 模式按邻接剔除树叶↔树叶、玻璃块↔玻璃块及玻璃板水平/垂直相邻内面；恢复染色玻璃原版像素边框/斜纹与白/浅灰/灰/黑递进半透软影（显式区分 `tinted_glass` 全阻挡）；顶点打包 6-bit `skyLight` 修复密封暗室过亮（`d03b` 均值亮度 `0.0078`、`sun_vis` 0 漏光）；前向水体叠加原版动态水像素纹理。Fabric CI Run `52718575508`（`17m 37s`）全绿，1280×720 关 FG `1025 fps`（GPU `0.64 ms`），`d01` 0 失配。详见 [M3 实机反馈修复记录](experiments/20261230-M3-polish-fixes.md)。

- [x] **M3d 设置和采集** 默认画面回归、重启持久化、三维度六段原生测试通过。见[实验记录](experiments/20261230-M3d.md)和[运行说明](../../tests/hybrid/perf/README.md)。
- [x] **Hybrid 固定双层树冠**（`cae1cf6d` / Run `52746720345`）：抽取 `HybridLeafCulling` 与完整单测，两格厚树冠共用唯一正轴向中间面并走 `"cutout_double_sided"` 双面管线。`forest` 1080p RD=12 Native 关 FG 实测 `273.4 FPS`（GPU `3.13 ms`，相对单层 `+0.25 ms`），厚树冠透天消除且 `d01`/`d03b`/`d05c` 全绿。详见[双层树冠实测](experiments/20261230-two-layer-leaves.md)。

### M4a（局部直接光、3D 分簇、手持/实体/掉落物灯与 RT 硬影 + CI 提速）
- [x] **M4a 局部直接光与硬影**（`5588bad5` + `18d4d43a` / Fabric Run `52754059400` / RenderLab Run `52749269571`）：
  - CI 切换 `Ninja Multi-Config` + `sccache` + SDK 缓存并关闭 NRD DXIL/DXBC，全量 Fabric 构建从 `17m 09s` 压至 **`6m 14s`**（Native `3m 51s`）。
  - 唤醒 Hybrid `castsBedrockGlow()`，落地 `DroppedLightAggregator`（同格同色归组、抗 bobbing、封顶不乘堆叠、Top-32 限额）、他方玩家持灯/自发光实体与零 JNI `hybridSourceTag`；`Chunk1::hybridLights` 独立归约点光/发光面/岩浆 4×4 合并；共享 `hybrid_light_cluster.comp`（`16×16×24` Reverse-Z Top-8）与 `hybrid_lighting.comp` Top 1–2 硬件 Ray Query 局部硬影（复用镂空/RGB 透射、无证据不加直射）。
  - **L1 RenderLab 无标签 8 阶段 GPU 验收**：单墙双室暗室 `0.0000`（`0/255` 漏光）、开/移/拆/补/关灯首有效帧响应、背后灯入簇与 16+1 灯海溢出全绿，分簇 P50 `0.0184 ms`。
  - **L2 实机验收（1080p RD=12 Native 关 FG）**：`d03b` 单墙暗室 `0.00/0` 漏光、`d03` 海晶灯/火把无自遮挡且亮度层级自然、双手持灯与掉落火把即时开关归零；`forest` 实测 **`234.1 FPS`**（GPU `3.71 ms`），下界熔岩海满载（`active=1024`, `2.13M` 局部射线）实测 **`211.0 FPS`**（GPU `4.19 ms`）。详见 [M4a 实验记录](experiments/20261230-M4a-local-direct-lights.md)。

### M4b（活跃簇深度裁剪、局部可见性缓存、日月/局部 RT 软影与时空降噪）
- [x] **M4b 活跃簇优化、可见性缓存、RT 软影与降噪**（`2ebe3263` + `913c8b96` + `99b02485` / RenderLab Run `52759166018` / Fabric Run `52764911125`）：
  - 落地共享 `hybrid_cluster_mark.comp` + `hybrid_light_cluster.comp` 活跃深度切片裁剪与整组早退，跳过 **95–96%** 空簇；下界满载 `hybrid:light_cluster` 从 `1.834 ms` 压至 **`0.347 ms`**（+`0.048 ms` mark），森林从 `0.500 ms` 压至 **`0.143 ms`**。
  - 落地 1 MiB 世界空间半格+6轴法线局部可见性缓存（含 10-bit 校验和防撕裂、`Chunks::geometryVersion()` / `lightChanges` / 移动灯 `epochLo` 动态失效、流式探查消除 VGPR 溢出），未命中严格保持 0 直射铁律。
  - 落地太阳/月亮（夜间 `sunDir.y < -0.04`）与局部灯 1 spp RT 软影（整格立方体面光源投影至朝向面外侧消除自遮挡），新增轻量时空降噪器（`hybrid_shadow_temporal.comp` + 5-tap 十字/对角 `hybrid_shadow_atrous.comp`，`~0.90–1.00 ms`），新增 `soft_shadows` 运行时开关（关即零开销直通硬影参照；中英文文案同步）。
  - **L1 RenderLab 无标签 60 帧验收**：活跃簇裁剪 0/921,600 差异（MAE `0.000000`），4 灯超额缓存命中率 **`99.97%`**，单墙暗室全程 `0.0000` 漏光，拆/补墙首有效帧响应通过。
  - **L2 实机验收（1080p RD=12 Native 关 FG）**：`d01` 日月软影、`d03` 海晶灯零自遮挡软影、`d03b` 暗室 0 漏光（`lit=0 / 1,619,071`）、`d05b` 花窗与 `d05c` 双层树冠软影全绿；`forest` 实测 **`201.7 FPS`**（GPU `4.426 ms`），`nether` 满载实测 **`210.5 FPS`**（GPU **`4.110 ms`**，低于 M4a 硬影基线 `4.160 ms`）。详见 [M4b 实验记录](experiments/20261230-M4b-soft-shadows-and-cache.md)。

### M4 实机回归

见[实验记录](experiments/20261231-M4-lighting-regression.md)。五个手部机位漏灯像素归零，三灯漏算归零，史莱姆透明、末地烛基座和草地纹理通过实机对照。[铁栏杆斜视](experiments/20261231-Hybrid-iron-bars-contact.md)八帧接触面残留从 320 降到 0，悬空端盖保留。静止半影帧间变化明显减少，固定颗粒仍可见。

关 FG 原生 1080p、RD 12 的 15 秒单轮对照中，森林平均 197.18 → 188.74 FPS，下界 201.99 → 197.39 FPS。阴影降噪分别增加 0.240 和 0.216 ms。保留旧包作为性能对照，后续优化需复测静止颗粒与移动稳定性。

### M4 可见性缓存复查

[按帧发布与备用槽](experiments/20270101-M4-visibility-cache.md)消除了夹具的同帧读写竞争。硬影和软影各三次回放逐帧计数及抽查图像一致。备用槽使硬影第 14 帧缺样由 24,536 降至 0，与全候选逐像素一致。实机超预算灯光与 GPU 收益待验收。

### M5 DDGI 离屏与游戏验收

[游戏接入与移动灯实验](experiments/20270101-M5-ddgi-game.md)中，`259b7b0a` 通过 d03 灯光开关与封顶、d03b 隔墙、d04 双墙和单墙反弹。独立天空光辅助在远处有顶区域无增亮，露天有效。游戏和回放共用探针更新及查询，DDGI、反馈、天空光辅助默认关闭。

[固定曝光回归](../../tests/hybrid/ddgi/README.md)在 256 帧双室和 128 帧洞口序列中通过，封窗、隔墙和熄灯检查均为零残光。180 帧真实区块回放仍有树冠缺样。1080p 关 FG 三轮探针更新与查询合计 P50 为 1.115–1.150 ms，最差一轮 P99 为 4.893 ms。运行时有其他 GPU 负载，预算尚未验收。[实验、哈希和已知问题](experiments/20261231-M5-ddgi-renderlab.md)。

[六机位和探针历史](experiments/20270101-M5-route.md)已完成同构建关闭、单跳与多次反弹对照。性能模式下复测 `97a66158` 多次反弹，六段平均 127.87–224.28 FPS。海岸完整窗口 4,200 帧中重置 647 次，几何更新 216 次、灯光通知 431 次。持续移灯时已为最老探针预留四分之一预算。单次遍历实验使真实区块缺样增加，已撤回。

## 当前阻塞 / 未验证项（BLOCKED）

- M5 仅在隔离实例运行。多次反弹彩窗换色和封窗检查通过，单跳彩窗未测。主世界四个机位多次反弹超过 1.50 ms，动态场景历史复用、树冠缺样和成品预算仍待解决。
- M3d 已完成[原生与 DLSS SR Quality 十二段对照](experiments/20270101-M3d-native-quality.md)，关闭 DDGI 和 FG。PT 的 RR 已在隔离实例出图，Hybrid RR 已实测，运动拖影待连续帧验证，XeSS 未验证。
- `voxy_mc_26_4`: Voxy 尚无 MC 26.4.1 发布版本，M7 前复查。

## 下一步 · M5（采光与间接光 DDGI）

先区分几何变化和仅灯光变化的通知，验证能否安全保留环境历史，复查熄灯与封窗残光。继续按[渲染指南](guides/rendering-and-lod.md)检查树冠缺样和控件切换。


[通用渲染与天气设计决策](experiments/20261230-weather-rendering-principles.md)已将无场景标签的 RenderLab 验收纳入计划。[天气与体积云](guides/weather-and-clouds.md)覆盖原版天气约束、立体积雨云和分阶段优化。云与云影零硬件光追，雾仅近景精细光束可追加限额查询。均待实现，末地天空风格待定，云雾、晴雨和灯海增量尚未实测。
