# M5 游戏内双室与彩墙对照

使用 PowerShell 7.2+、独立测试实例 `E:\FirstPrinciple_MC` 内的离线启动器、[测试地图](../bench/README.md)和已经下载校验的 Windows Fabric 包。一次运行一个客户端。脚本会在 `results/ddgi/<模式>_<时间>/instance` 复制运行依赖和 `RadianteHybridBench`，仅在副本中改名、改设置和操作开关。截图、日志、运行副本和测量结果仅留本机。

从仓库根目录运行旧版基线。启动前再次核对仓库、完整 SHA、Run ID 与 JAR 哈希，退出时核对实际载入的 DLL 和 JAR。

```powershell
$run = '52989183711'
$sha = 'ac8609574caa526d9ee23e8d62cdb98eae2189d0'
$info = (Get-ChildItem "downloads/$run" -Recurse -Filter build-info.json).FullName
./tests/hybrid/ddgi/Invoke-GameDdgi.ps1 -Mode Baseline -BuildInfo $info -ExpectedSha $sha -ExpectedRunId $run
```

候选版使用对应构建的 `$run` 和 `$sha`，重新取得 `$info`，将模式改为 `-Mode Ddgi`。基线不会写入新增属性。候选版启用 DDGI，检查运行时状态、探针追踪和两个 GPU 计时项，并额外保存 `indirect` 与 `probes`。每轮退出后对脚本输出的目录执行测量。

```powershell
./tests/hybrid/ddgi/Measure-GameDdgi.ps1 -Directory 'results/ddgi/<模式>_<时间>' | Format-Table
```

两轮均使用原生 1920×1080、RD12、Hybrid 严格模式、光追软阴影、关闭 FG、固定曝光 1、偏置 0、旁观第一人称 FOV 70（实测有效视角 77°）。每次开关操作后等待至少 60 个客户端 tick 再开始取样。每个机位的第一张图作为同视图对照。

| 机位 | 操作 | 重点观察 |
| --- | --- | --- |
| d03 | 关灯封顶 → 点灯 → 灭灯 → 开顶 → 封顶 | `frame` 全图、`floor_shadow` 灯座投影和 `rear_wall` 后墙，灭灯与封顶后有无残光 |
| d03b | 保持一格隔墙，隔壁关灯 → 点灯 → 灭灯 | 全图是否因隔墙灯光而变化，探针是否覆盖暗室 |
| d04 | 灰墙 → 左红右绿 → 灰墙 | 先用 `albedo` 确认侧墙变色、白箱和地板材质不变，结合 `depth` 排除构图变化，再比较白箱及地板的 `DeltaRedMinusGreen`，并核对回灰后的漂移 |

`measurements.csv` 为逐像素 RGB8 统计。亮度按 0.2126R + 0.7152G + 0.0722B 计算。差分均相对于同一轮的 `Control`。探针图可查看绿、蓝、红通道占优的像素数，分别提示近层、中层与未覆盖表面。调试图受色调映射及量化影响，不能据此证明线性辐亮度为零。这里测稳定后的画面，首帧失效另见[离屏回归](README.md)。帧记录覆盖截图和调试视图切换，不能直接用来判断游戏帧率。
