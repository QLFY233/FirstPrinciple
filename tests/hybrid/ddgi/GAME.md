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
./tests/hybrid/ddgi/Measure-GameDdgi.ps1 -Directory 'results/ddgi/<模式>_<时间>' -ColorReport | Format-Table
# 仅适用于已启用 DDGI 的录制，也可传入 perf 的单次结果目录
./tests/hybrid/ddgi/Measure-DdgiHistory.ps1 -Directory 'results/ddgi/<模式>_<时间>' | Format-Table
```

`ddgi-history.csv` 只累计每个采集窗口中相邻两次探针回读之间的帧数和重置次数。少于两次回读时重置率留空。复用率以快照中实际追踪的探针为分母，不包括禁用探针。旧版日志没有独立环境计数时，环境复用率留空。该统计不能覆盖窗口开始前的传送、加载和设置切换。

新版回读另列几何提交、区块代次、灯光变化通知、相机跳变、天空或天气变化和设置切换。多种原因可同时发生，不能相加当作重置总数。`localOnly` 只统计保留环境历史、单独清空局部灯的帧。旧版或不足两次回读时对应列留空。

两轮均使用原生 1920×1080、RD12、Hybrid 严格模式、光追软阴影、关闭 FG、固定曝光 1、偏置 0、旁观第一人称 FOV 70（实测有效视角 77°）。每次开关操作后等待至少 60 个客户端 tick 再开始取样。每个机位的第一张图作为同视图对照。

用同一构建先跑 `-Mode Ddgi`，再跑 `-Mode Feedback`。后者额外开启 `ddgi_feedback`。脚本逐张截图核对原生尺寸、探针是否启用和反馈状态。旧版没有反馈字段，仅可作为单跳或关闭对照。测量脚本还核对各段实际灯数、暗室、隔墙、开顶和探针覆盖。

`d04-color.csv` 的 `Shift` 为彩墙图的 100 × (R−G)/(R+G+B) 减去前后两张灰墙图的同一指标均值，`GraySpan` 为两张灰墙图之间的绝对差。仅解读 `ControlsOK=True` 的区域。白箱正面、边缘、相向侧面和墙脚地板分开测量。左侧红墙附近预期为正，右侧绿墙附近预期为负。相向侧面朝向对侧，须按实际朝向判断。偏移接近灰墙波动时不能宣称色溢通过。

`-WindowTest` 在单跳或多次反弹模式中追加 d03 正午开窗、上方遮阳、左右红蓝互换、纯红、纯蓝与封窗。光源室保持关灯。仅在这组测试的隔离副本中把局部色调映射设为 0，避免固定曝光下的局部增益影响截图比对。彩窗反照率和深度两张诊断图使用固定 Reinhard 曲线，随后恢复 Bedrock。最终图、间接光、探针和太阳可见性保持 Bedrock 曲线。脚本用固定的地板区域检查 `sun_vis` 投影，用无直射的后墙检查 `indirect` 与最终图换色。接收面的反照率和深度与开窗对照每通道最多相差 1 级。遮阳时要求直射可见性全黑且后墙仍有天空反弹，封窗后要求三层全黑。测量失败时保留 `measurements.csv` 供定位。

`-IsolateWalls` 保留双墙对照，接着拍摄仅右墙绿、灰墙、仅左墙红、灰墙。只在测试副本内改墙面材质。每个彩墙状态都与相邻两次灰墙测量作比较，另核对未切换墙面的反照率、白色接收点材质和深度。`d04-color.csv` 的 `Treatment` 分别为 `d04_color`、`d04_green` 和 `d04_red`。

`-Mode SkyAssist` 独立测试缺样区原版天空光辅助，关闭多次反弹。脚本在测试副本内另建距相机约 61 格的白墙，右半有顶，固定相机和材质，只切换辅助。分别核对有顶与露天区域的深度、反照率、无效探针标记、间接光、辅助和最终颜色。要求辅助只影响无遮挡的缺样区域，关闭后辅助层归零，d03 与 d03b 已覆盖表面不接受额外填充。该模式不验证方块光辅助。

| 机位 | 操作 | 重点观察 |
| --- | --- | --- |
| d03 | 关灯封顶 → 点灯 → 灭灯 → 开顶 → 封顶 | `frame` 全图、`floor_shadow` 灯座投影和 `rear_wall` 后墙，灭灯与封顶后有无残光 |
| d03b | 保持一格隔墙，隔壁关灯 → 点灯 → 灭灯 | 全图是否因隔墙灯光而变化，探针是否覆盖暗室 |
| d04 | 灰墙 → 左红右绿 → 灰墙 | 先用 `albedo` 确认侧墙变色、白箱和地板材质不变，结合 `depth` 排除构图变化，再比较白箱及地板的 `DeltaRedMinusGreen`，并核对回灰后的漂移 |

`measurements.csv` 为逐像素 RGB8 统计。亮度按 0.2126R + 0.7152G + 0.0722B 计算。差分均相对于同一轮的 `Control`。探针图可查看绿、蓝、红通道占优的像素数，分别提示近层、中层与未覆盖表面。调试图受色调映射及量化影响，不能据此证明线性辐亮度为零。这里测稳定后的画面，首帧失效另见[离屏回归](README.md)。帧记录覆盖截图和调试视图切换，不能直接用来判断游戏帧率。
