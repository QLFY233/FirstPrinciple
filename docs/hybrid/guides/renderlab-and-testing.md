# RenderLab、自动验证与 AI 日常循环（L2 指南）

> 对应原手册：§09、§10、§11 · 完整参考：[Radiante-Hybrid-Windows-v1.md](../reference/Radiante-Hybrid-Windows-v1.md)

## 1. RenderLab 离线验证器（拟建，M1a–M1c）

- **定位**：独立的 Windows x64 CLI 程序（链接共用 `hybrid_core`），无需 JVM、Minecraft、窗口、交换链、联网或本机编译工具链。
- **核心组件**：`doctor`（设备/驱动/RT/Ray Query/BDA 能力诊断）、`SceneLoader`、`FrameRunner`、`Readback`、`Compare`、`Bench`、`Watcher`（限定开发目录的 shader/配置热重载，禁止任意 shell 执行）。
- **两类输入**：
  1. **程序化场景（随包分发）**：灰球、白炉、隔墙、火把、半砖、薄叶、水池等，用于所有机器和 CI 复现。
  2. **真实快照（仅留本地）**：由开发模组 `/hybrid capture <name> <radius> <frames>` 在统一 `generation` 边界导出，剔除账号、聊天与绝对路径。

### 场景目录 `*.rlscene`（schema `renderlab.scene/1`）
目录包含 `manifest.json`、`events.jsonl`（同帧按 `seq` 顺序应用）及相对路径下的 `meshes/`、`textures/`、`materials/`、`lights/`、`cameras/`、`lod/`。二进制固定小端并附偏移、stride、长度与 SHA-256，禁止直接序列化 C++ 含填充结构、裸指针或设备地址；BLAS/TLAS 回放时重建。

### 拟建 CLI 与退出码

```powershell
.\renderlab.exe doctor --json .\results\device.json
.\renderlab.exe validate --scene .\fixtures\wall-torch.rlscene
.\renderlab.exe render --scene .\fixtures\wall-torch.rlscene --preset debug-native --frame 60 --dump all --out .\results\A
.\renderlab.exe replay --scene .\captures\house.rlscene --frames 0:179 --dump-frames 30,90,120,179 --out .\results\house
.\renderlab.exe compare --reference .\results\A --candidate .\results\B --profile inspect --out .\results\diff
.\renderlab.exe bench --scene .\fixtures\forest-loop.rlscene --preset survival --warmup 120 --frames 600 --runs 3 --require-renderer hybrid --out .\results\bench
```

退出码约定：`0` 成功 · `2` 参数/场景非法 · `3` 缺设备能力/强制路径不可用（`BLOCKED`） · `4` 着色器/接口不匹配 · `5` 画质回归 · `6` 性能回归 · `7` 设备丢失/内部错误。

### 快速迭代矩阵（尽量不重打 JAR）
- **参数 / Uniform**：本地配置覆盖直接更新并重置相关历史。
- **GLSL 改动**：开发模式读取覆盖目录，后台校验 SPIR-V + 反射匹配后在帧边界原子替换，失败回退旧管线并输出生效哈希。
- **C++ / 帧图改动**：走 GitHub Actions 下新 RenderLab 包；触碰 Java / JNI / YAML / Mixin 时再打完整 Fabric JAR。

## 2. 分层测试（L0–L3）与标准场景（S00–S09）

| 层级 | 执行环境 | 覆盖内容 |
|---|---|---|
| **L0** | GitHub runner | 编译、布局/预设/Mixin 单测、数学/材质解码、场景校验、着色器矩阵、打包校验 |
| **L1** | 本机 RenderLab | 真实 Vulkan + GPU 离屏回放、分项图层、序列回归、耗时与显存 |
| **L2** | 本机独立 MC 实例 | 区块/实体生命周期、资源包、UI、远景、DLSS、输入响应 |
| **L3** | 干净实例 + 长跑 | 云端确切成品冷启动、升级/回退、30 分钟长途飞行与恢复 |

**标准场景集**：`S00` 灰阶/白炉/球列 · `S01` 木屋午后窗光 · `S02` 单墙双室火把开关 · `S03` 林地夕阳细叶与 180° 转身 · `S04` 洞口进出与手持灯 · `S05` 雨后村庄灯海与拆放方块 · `S06` 湖边倒影/玻璃/水下 · `S07` 鞘翅飞越山谷（冷热 LOD） · `S08` 大坐标/切维度/换包/改窗 · `S09` GUI/文字/粒子/FG 边界。

### 在游戏内复现单个问题

进入独立实例的 `RadianteHybridBench`，输入 `/function bench:menu`。先用 `d01` 核对朝向和构图，再按问题选机位。地图的 `d01–d08` 及其子机位用于定位问题，不能代替上面的 `S00–S09` 完整验收。

例如排查镜头外阴影时，按[地图使用指南](../../../tests/hybrid/bench/README.md)在 `d02b` 拍有柱、拆柱、补柱三张图。记录渲染路径、机位、开关状态和截图目录。先检查长影能否消失和恢复，再检查参照块有没有移动。仅凭最终图的差异面积无法判定阴影是否正确。

## 3. 首轮硬门槛（修改门槛必须留据，不可为过关而放宽）

| 指标 | 初始门槛 |
|---|---|
| 数值与资源安全 | NaN / Inf / 越界 / 设备丢失 / 验证层错误 = **0** |
| 静止与重投影 | 无抖动静态运动 max `< 0.05 px`；已知刚体重投影 P95 `< 0.5 px` |
| 光照重组误差 | 线性分项重组相对误差 P99 `< 1%`（固定曝光、关后处理） |
| 单墙漏光 | 暗室净增亮度 / 亮室净增亮度 `< 2%` |
| 火把响应 | 直接项首有效帧变化；熄灯 12 真实帧后残余间接 `< 10%` |
| 时域稳定 | 固定时间无风 120 帧，中亮平面亮度变异系数 `< 1%` |
| 近远景接缝 | 有效替代地形处过早隐藏空洞 = **0 帧** |
| 实机性能（关 FG） | 稳定路线真实平均 `≥ 60 FPS`，P95 `≤ 16.67 ms`，目标 P50 `≤ 13.33 ms` |
| 性能回归 | 同机三轮中位数变慢 `> 5%` 或 P99 恶化 `> 10%` 先复测定位 |
| 耐久 | 30 分钟无崩，重复进出清理后显存无持续爬升 |

## 4. 公平 A/B 与 AI 日常单变量循环

1. **A/B/A 原则**：冻结场景哈希、镜头、种子、分辨率、曝光与驱动；只变一个变量；至少三轮（120 帧热身 + 600 帧采样，快检 300 帧）。核心对比实验清单为 `E01`（G-buffer vs VisBuffer）至 `E08`（每帧 AS vs 分级异步代理）。
2. **AI 每轮步骤**：读 `STATUS.md` → 写假设与目标图层 → 用已过版复现 A → 仅改一处变量（必要时触发云构建）→ 复测 B 与回测 A → 记入 `docs/hybrid/experiments/` → 更新 `STATUS.md`。无法运行的检查标 `BLOCKED` 并写明缺项，绝不伪造通过。
3. **交接必备字段**：任务与假设 · 唯一变量 · 基线/候选 SHA + Run ID + 实际加载哈希 · 设备/驱动/尺寸/场景/帧范围 · L0–L3 执行情况 · 画质变化与证据路径 · 关 FG 性能（P50/P95/P99/显存）· 结论（`PASS`/`FAIL`/`BLOCKED`/`INCONCLUSIVE`）· 保留/回滚与下一条命令。
