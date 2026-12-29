# 架构、帧管线与性能预算（L2 指南）

> 对应原手册：§02、§04、§05、§08 · 完整参考：[Radiante-Hybrid-Windows-v1.md](../reference/Radiante-Hybrid-Windows-v1.md)

## 1. 核心架构决策

### 已定方向（变更需正式决策记录）
- **基线与并存**：基于 Radiante `mc/26.4`（Windows x64 + Fabric 首发），保留上游 PT 与 Flux，新增独立可选的 `Hybrid` 世界渲染模块。运行时显式区分 `requestedRenderer`、`activeRenderer`、`fallbackReason`；测试强制 Hybrid 时不可静默回退。
- **职责切分**：光栅负责相机第一层主可见性，硬件 Ray Query / 缓存负责离屏光照查询；**每份光只有一个最终能量归属**。
- **单一事实源**：一套权威场景几何同时供光栅、BLAS/TLAS 与离线捕获使用；游戏与 RenderLab 共享 `hybrid_core` 与着色器，**禁止长期维护两套分叉实现**。
- **真实帧验收**：所有帧率与耗时结论一律在**关闭 Frame Generation（FG）**后得出；FG 仅单独评估延迟与插帧观感。

### 首选基线 vs 实验候选 vs 暂缓
- **首选基线**：延迟光栅 G-buffer、CSM、分簇局部灯 + 限额 Ray Query 阴影、DDGI 探针、选择性反射、前向透明、DLSS SR / 原生输出、上游后处理与显示链；远景先接已有 DH，同时尽早评估 Voxy。
- **实验候选（独立 A/B，不一起塞入默认）**：Visibility Buffer、纯 RT 太阳阴影、PCSS、ReSTIR DI、表面缓存 GI、体素 DDA、SSR、DLSS Ray Reconstruction。
- **暂缓**：全像素多跳 PT、自建整套体素 GI、全图远景 BLAS、通用 Iris 包翻译、跨平台齐发、自研帧生成。

## 2. 目录与依赖边界

| 路径 | 职责 | 禁止项 |
|---|---|---|
| `native/src/hybrid_core/` | 场景接口、帧规划、光栅/计算管线、预算器、历史管理、统计 | 不依赖 JVM、Minecraft、窗口、交换链 |
| `native/src/shader/world/hybrid/` | 材质、BSDF、可见性、光照、过滤、调试视图 | 不建 RenderLab 专用效果分叉 |
| `native/src/prism/render/modules/world/hybrid/` | `HybridModule` 薄适配（借用上游设备、队列、帧槽与资源） | 不另建 Vulkan 设备、不堆砌算法实现 |
| `native/src/tools/renderlab/` | 离线 CLI 宿主（`doctor`/回放/读回/比较/基准） | 不链接 JNI，不伪造 MC 进程 |
| `common/src/main/resources/modules/hybrid.yaml` | 模块输入输出与运行时参数声明 | 不冒充 PT 专有 NRD 输出 |
| `tests/hybrid/`、`dev/hybrid/` | 程序化场景、事件序列、回归阈值、脚本 | 不提交个人存档或受限材质包 |

## 3. 帧图执行顺序

| Pass | 阶段 | 读 → 写 | 说明 |
|---:|---|---|---|
| 0 | 世界准备 | 变更事件、历史 → 帧快照 | 区块/实体/材质/风/失效区与帧预算 |
| 1 | 几何就绪 | 上传与风变形顶点 → 绘制列表、BLAS、TLAS | 共享上游 AS；先串行验证，后测异步 |
| 2 | 主可见性 | 不透明与镂空几何 → Depth、G-buffer、Motion | 背面/视锥剔除；近远景共享深度规则 |
| 3 | 太阳与灯光准备 | 投影范围、灯表 → CSM、分簇索引、局部遮挡任务 | 阴影投射列表需包含镜头外遮挡物 |
| 4 | 直接光与探针 | 表面、阴影、TLAS、旧探针 → 直接光、新探针 | 探针只读上次已完成数据 |
| 5 | 漫反射间接光 | 已完成探针集、表面 → 间接漫反射 | 严禁半写半读 |
| 6 | 反射与不透明合成 | 表面、TLAS、天空 → 反射信号、无雾不透明 HDR | 自有时域 + 边缘感知过滤，保留分项调试 |
| 7 | 天空、介质、透明 | 不透明 HDR、深度、水/玻璃 → 合成 HDR、响应掩码 | 每段介质透射/散射只算一次 |
| 8 | 重建与显示 | 线性 HDR、Motion、Depth → 输出画面 | SR/原生 + 上游 ToneMapping / PostRender / UI |
| 9 | 统计与回收 | GPU 时间戳、分配统计 → 异步报告 | 日常帧严禁 `vkDeviceWaitIdle` 与整帧读回 |

## 4. 关键数据与同步规则

- **核心结构**：`DeviceContext`、`FrameInput`、`SceneView`、`FramePlan`、`FrameOutput`、`HistoryState`（详见 [interfaces.md](../interfaces.md)）。
- **几何共享**：优先复用上游区块/实体缓冲（通过顶点绑定或 SSBO / BDA 拉取），禁止每帧重建第二份全世界网格。每个 section 携带 `generation`，网格与 BLAS 同步发布；提前显示新网格时必须令对应 RT 区域失效并回退。
- **风与实体**：光栅、投影、RT 与 Motion 共用同一风变形顶点，禁止二次变形。
- **显式同步**：上传 → 顶点/AS 读；风计算 → 光栅 + BLAS 读；BLAS → TLAS → Ray Query 阶段读；G-buffer 附件写 → 着色采样；按帧槽与完成值延迟释放旧资源。
- **G-buffer 初始契约**：总计 32 B/px（`depth`、`baseColor`、`normal`、`surface`、`materialId`、`velocity`、`emission`），与上游 `ray_tracing.yaml` 下游接口严格分离，在适配层统一做空间/深度/运动单位转换。

## 5. 性能预算目标（设计门槛，非实测值）

对照基准：桌面 RTX 4070、2560×1440、16 区块视距、8 区块模拟距离、默认材质、DLSS Quality、**关 FG 与 VSync**。首要门槛：真实帧 ≥ 60 FPS（P95 ≤ 16.67 ms），目标 75 FPS（P50 ≤ 13.33 ms）。

| 单帧 GPU 工序 | 75 FPS 起始预算 (ms) | 超支优先排查 |
|---|---:|---|
| 几何整理、光栅、G-buffer | 2.00 | 过绘、镂空、带宽、绘制批次 |
| 太阳阴影与方向光 | 1.50 | 级联更新频率、投射者范围、过滤核 |
| AS 构建与更新 | 0.80 | 脏区、风/实体更新、远景实例 |
| DDGI 更新与查询 | 2.00 | 活跃探针数、射线长度、命中着色 |
| 局部灯与可见性 | 0.80 | 分簇溢出、弱灯阴影、重复灯 |
| 反射、水与透明合成 | 1.30 | 有效像素占比、半分辨率重建、透明层 |
| 天空、雾、云与天气 | 1.20 | 体积网格步数、云影缓存 |
| 时域重建与超分 | 2.00 | 内部尺寸、重复降噪/过滤 |
| 后处理、UI、同步与余量 | 1.73 | 队列等待、提交开销、临时分配 |
| **合计** | **13.33** | 首轮退出参考，允许有据调整 |

- **射线规模示例（1707×960）**：DDGI（2048×64 ≈ 13.1 万）+ 选择反射（约 4.1 万）+ 局部阴影（约 20 万）≈ **37.2 万条/帧**（不含可选全屏太阳 RT）。
- **显存与降级**：验收期间关闭动态降级与动态分辨率；按实际可用显存上报总峰值，不仅统计自建纹理。计时必须用真实帧数与 `timestampPeriod`，禁用读回/验证层后单测吞吐。
