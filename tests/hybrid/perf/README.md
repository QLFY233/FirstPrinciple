# M3d · Hybrid 三维度性能实测

用独立的 Windows Fabric 26.4.1 实例自动创建普通地形，执行指令、预热、截图、采集真实帧和分项计时。原生与 DLSS SR 质量分别启动客户端，每个机位默认测一次。关闭帧生成、垂直同步和 Reflex，固定 1920×1080 输出、RD 12、FOV 70、正午、旁观第一人称和完整阴影。曝光沿用测试实例，保持跨轮一致。

## 运行

- 需要 PowerShell 7.2+、独立实例的离线测试启动器 `E:\FirstPrinciple_MC\launch-m0-test.ps1`（与 [Bench](../bench/README.md) 共用）、英文游戏日志、Java 25、Fabric API、已验包的单一 Radiante JAR 及同包 `build-info.json`。可用 `-McRoot` 指定同布局的独立实例。启动器和游戏资产留在本机。
- 选择 DLSS 时，先用 Radiante 菜单安装上游锁定的 DLSS 组件并重启。脚本核对 SR 文件哈希。无组件或不支持时显式选 `-Mode Native`。任何一档发生回退都不能算原档成绩。
- 退出其他客户端，接通电源，避免后台 GPU 负载，保持窗口正常显示。脚本只使用专用世界 `RadianteM3dTerrainV1`，已有同名存档须有脚本生成的种子标记。首次生成会多花时间，正式对比前先跑一次热身。缺席的个人地图不会影响流程。

```powershell
# 仓库根目录，选择已验包且与独立实例中 JAR 匹配的 Run。
$info = (Get-ChildItem "downloads/$runId" -Recurse -Filter build-info.json -File).FullName
./tests/hybrid/perf/Invoke-Perf.ps1 -BuildInfo $info
./tests/hybrid/perf/Invoke-Perf.ps1 -BuildInfo $info -Mode Native -Scene forest,rain -Rounds 3
# 同一构建、同一隔离实例，单独改变 DDGI
./tests/hybrid/perf/Invoke-Perf.ps1 -BuildInfo $info -Mode Native -Scene forest,rain -Ddgi Off
./tests/hybrid/perf/Invoke-Perf.ps1 -BuildInfo $info -Mode Native -Scene forest,rain -Ddgi On
./tests/hybrid/perf/Invoke-Perf.ps1 -BuildInfo $info -Mode Native -Scene forest,rain -Ddgi Feedback
# Hybrid RR 版本，另需锁定的 nvngx_dlssd.dll
./tests/hybrid/perf/Invoke-Perf.ps1 -BuildInfo $info -McRoot (Resolve-Path results/m4fix).Path -Mode RRMatrix -Scene coast,forest,nether -Seconds 17
./tests/hybrid/perf/Test-Perf.ps1
```

`-Mode Both` 默认每轮交替先后顺序，`-Mode Quality` 仅测 DLSS 质量 SR。默认每场景 31 秒，`-Seconds 5` 只用于快检。帧时缓冲上限 30,000 个间隔，超限拒收。设置在启动前备份，退出时还原。强制中断后可用结果目录的 `before-*` 文件核对。截图、存档、原始记录、启动参数均留在本机，禁止打包上传整个目录。

`RRMatrix` 首轮依次测 `DlaaRR`、`DlaaSR`、`Native`、`QualityRR`，偶数轮逆序。各档也可单独指定。检查最后一次 NGX 创建、配置、内部尺寸、抖动、GPU 模块耗时与软影降噪路径。RR 保留软影采样，跳过 Hybrid 自带降噪。用 `<run>.yaml` 与 `<run>.properties` 核对保存值，FG 和 VSync 以运行日志为准。短测仅供选档，回归判断仍需多轮。

`-Ddgi Default` 兼容旧构建，要求 DDGI 未运行。`Off`、`On`、`Feedback` 分别选择关闭、单跳、多次反弹。脚本从已校验的 JAR 识别可用设置并核对保存值。开启后还须核对内部尺寸、启用状态和探针回读，预热后的每个 GPU 窗口都要同时有正值的 `hybrid:ddgi_update` 和 `hybrid:ddgi_resolve`。关闭时出现任一计时均拒收。跨 DDGI 档位只比较同一 JAR 的结果，报告标记为 `ddgi_comparison`。

## 场景契约

[route.json](route.json) 记录坐标、方向、天气和维度。世界名含 `Terrain`，由 DevAutomation 走普通地形生成逻辑，名称的 Java 哈希确定种子。换名会换种子。M3d 机位版本 1 的种子为 `-463696892`。每次设置天气再跨维度传送，等待约 12 秒后截图，再等约 2 秒才计时。实际采样时长来自原始帧间隔。

| 机位 | 内容 | 用途 |
|---|---|---|
| coast | 海岸与丛林，晴 | 水体、透明合成与远处植被 |
| forest / rain / thunder | 同一林缘，晴、雨、雷暴 | 固定几何视角，比较天气状态带来的增量 |
| nether | 下界熔岩湖 | 大量发光表面、不同天空与区块几何 |
| end | 末地主岛 | 黑曜石柱、水晶和动态实体 |

主世界用 `/weather clear`、`rain`、`thunder`，锁定时间和天气推进。下界和末地没有主世界降水，记录维度和实际状态。FOV 设置值为 70，旁观飞行时投影矩阵实测为 77°，比较时核对 `effective_fov`。自然生物、末影龙和闪电不逐帧同步。固定机位用于纵向定位，完整生存路线仍按[最终实机规则](../../../docs/hybrid/guides/renderlab-and-testing.md)验收。

## 读报告与复算

结果位于 `results/perf/<时间戳>/`，可直接打开 `perf.html`，切换平均 FPS、1% Low、P95、P99 和 GPU 帧时。AI 分析首选 `report.json` 与 `modes.json`。原始 CSV 与日志用于复算。

```powershell
./tests/hybrid/perf/Measure-Perf.ps1 -Directory $after
./tests/hybrid/perf/Write-PerfChart.ps1 -Directory $after
./tests/hybrid/perf/Compare-Perf.ps1 -After $after
./tests/hybrid/perf/Compare-Perf.ps1 -Before $before -After $after
```

| 数据 | 口径 |
|---|---|
| `summary.csv`、`results[].frame` | 帧数除以总秒数，1% Low 取最慢 1% 帧时均值的倒数。分位数使用上游零基 `floor(n × p)`。保留超过 16.67 ms、超过两倍中位数的帧数与最慢 8 帧。 |
| `<label>.csv` | 原始帧序号、整帧纳秒、世界渲染纳秒。世界渲染含等待，不等于 CPU 独占时间。 |
| `profile.gpuMs` | Vulkan 时间戳，约每 60 个有结果的帧输出一窗。丢弃首个跨界窗。P50/P95/P99 是窗口均值的分位数，非逐帧 GPU 分位数。小于 0.005 ms 的项可能省略，检查各项 n。GPU 阶段可重叠，不能用总 GPU 时间推算 FPS。 |
| `profile.ddgiMs` | 每个完整 GPU 窗口中先相加探针更新与查询的平均耗时，再计算均值和分位数。关闭时为 null。该小计不参与单项排名。 |
| `profile.cpuMs`、`profile.entities` | 约 5 秒一窗，丢弃首窗。包括实体收集、区块、原生调用、提交和实体层数、顶点数。快检可能无完整窗。 |
| `sensors`、`vramEndpointsMB` | 可用时约每 2 秒用 nvidia-smi 采设备利用率、显存、时钟、功耗、温度，去掉起止不完整秒。缺失记 null。渲染器显存只取首尾两次，不能视为峰值。 |
| `modes.json` / `versions.json` | 前者比较同轮次集合的 Quality 与 Native，后者按场景、渲染模式比较两个版本，取各轮指标的中位数。耗时差值方向为后减前。每档至少三轮、每段至少 30 秒时，均帧变慢超过 5% 或 P99 变差超过 10% 标记复测。 |

诊断时先核对 SHA、实载文件哈希、设备、驱动、机位、画面和配置，再看整帧与 GPU 同向变化、分项增量、最慢帧的世界渲染比例和温度频率。CPU 与 GPU 可能并行，排名只提示下一项单变量复测。没有采集的加速结构更新次数、真实射线计数、全场景三角形总数等不得从顶点或耗时推断。
