# M5 单跳间接光离屏回归

仅使用已经按仓库、提交、Run ID 和逐文件 SHA-256 校验过的 Windows RenderLab 包。脚本要求 PowerShell 7.2+、Windows 和支持 Ray Query 的 Vulkan 设备，不使用 Java、游戏进程或个人存档。

```powershell
$runId = '53066656837'
$exe = (Get-ChildItem -Path "downloads/$runId" -Filter renderlab.exe -Recurse).FullName
$out = "results/renderlab/m5-$(Get-Date -Format yyyyMMdd-HHmmss)"
./tests/hybrid/ddgi/Test-Ddgi.ps1 -RenderLab $exe -OutDir $out
./tests/hybrid/ddgi/Test-Cave.ps1 -RenderLab $exe -OutDir "$out/cave"
./tests/hybrid/ddgi/Test-MovingLight.ps1 -RenderLab $exe -OutDir "$out/mixed"
./tests/hybrid/ddgi/Measure-Coverage.ps1 -Directory "$out/ddgi" | Format-Table
./tests/hybrid/ddgi/Test-Ddgi.ps1 -RenderLab $exe -OutDir "$out/feedback" -Feedback
./tests/hybrid/ddgi/Test-Cave.ps1 -RenderLab $exe -OutDir "$out/feedback/cave" -Feedback
./tests/hybrid/ddgi/Test-MovingLight.ps1 -RenderLab $exe -OutDir "$out/feedback/mixed" -Feedback
./tests/hybrid/ddgi/Compare-Feedback.ps1 -Single $out -Feedback "$out/feedback" | Format-Table
```

脚本要求新的输出目录，先生成并严格校验 256 帧的 `m5-ddgi` 夹具，再回放 27 个事件。通过 `replay --ddgi` 启用单跳漫反射，关闭时保留原来的常量环境光。保存的 `effective-config.json` 可直接传给下次 `replay --config`。场景和事件沿用 `.rlscene` v1，未新增场景分类。

| 帧 | 唯一改变的输入 | 检查 |
|---|---|---|
| 0、16、32 | 隔墙红 → 蓝 → 白 | 同一白地板区域 RGB 线性反照率保持 0.8，反弹色随墙面改变 |
| 48、64、80 | 置入红玻璃、换蓝玻璃、移除 | 首帧与收敛帧的间接光色相 |
| 96、112 | 关闭直射太阳，再封窗 | 仍有天空漫射，封窗首帧归零 |
| 128、144、160、176 | 点灯、相机跨墙、移回、灭灯 | 暗室与灭灯首帧整张浮点图无非零分量，切换相机保留世界探针 |
| 192、208–223、224–239、240 | 持灯、移灯、只移相机、熄灯 | 左右反弹亮度次序反转、网格滚动和熄灯归零 |

固定 1280×720，曝光 1，关 FG。脚本对 30 个关键帧计算 `measurements.csv`。覆盖率门槛计入窗口可见的天空，要求全画面至少 85% 有有效探针。右侧地板取 x ∈ [760,920)、y ∈ [570,650)，左侧取 x ∈ [360,520)。固定相机白墙取 x ∈ [404,876)、y ∈ [203,516)，水平和垂直分别计算三个通道的二阶差分，最大绝对值超过 0.005 的数量须低于 0.1%。相机平移后墙边已进入该区域，因此只对固定构图检查此项。最后只改场景 ID，用保存的配置复跑前 16 帧，对照整帧间接光、最终图、反照率和深度的 SHA-256。

## 输出约定

- `ddgi/frame_XXXX/indirect.bin` 按行从左上角起，每像素为小端四个 float32。RGB 是已乘接收面反照率、曝光和色调映射之前的漫反射间接光。第四分量表示插值权重，正为近层，负为中层，0 为无覆盖或天空。不能据此把两层能量相加。
- `indirect.png` 是线性 RGB8 预览，超过 1 的值截断。漏光判据直接读浮点文件。
- `probes.png` 以绿色显示近层、蓝色显示中层、红色显示无有效探针的表面、黑色显示天空。亮度反映插值权重。
- `frames.csv` 和 `gpu-timings.json` 分开记录探针更新、查询与原有光照。冷启动和失效在 CSV 标为 `ddgiReset=1`。以首尾帧差或截图速度估算 GPU 开销会包含队列等待与磁盘写入。

CSV 的 `probesTraced` 和 `probesDisabled` 每帧合计 2,048。`probesRelocated` 统计成功重定位的探针，`probesReused` 统计复用完整历史的探针。局部灯发生变化时，`ddgiReset=1`，完整历史复用数必须为零。仅当几何、天空或全局历史也失效时，`ddgiEnvironmentReset=1`，此时天空光和距离矩的复用数 `environmentReused` 也必须为零。连续移动手持灯时，脚本逐帧要求没有旧局部光贡献且仍有有效的环境历史。每个导出帧的 `ray-counts.json` 另记 `ddgiPrimaryRays`，仅计入辐亮度采样，不含验遮挡、定位或穿透重启。

[游戏内固定曝光对照](GAME.md)使用独立客户端，记录稳定画面、调试图和换墙前后的像素差。

## 开窗与移动灯

`Test-MovingLight.ps1` 在开窗双室内保留一盏弱红灯，另一盏红灯移动后熄灭。对照组只把移动灯功率设为 0。逐像素核对两组的绿、蓝和置信度，要求移动期有红光增量，移除首帧及之后红色也完全一致。另一盏灯仍然活跃，可避免因所有灯都被关闭而掩盖旧样本。

`Measure-Coverage.ps1` 读取回放的相机、反向深度和浮点层，输出 `coverage.csv`。非天空像素中没有置信度的点分为近层范围内、仅中层范围内、两层之外和边界不确定四组。边界预留 0.016 格覆盖法线偏移与浮点误差。范围统计不能证明具体射线的遮挡原因。

## 多次漫反射

使用 `replay --ddgi --ddgi-feedback` 启用。默认关闭。每次探针更新只从上一批已完成的探针读取间接光，按命中面的传输率及漫反射率衰减。反馈反射率上限为 0.95。环境与局部灯的反馈保持分离。首帧、换墙、封窗或切换算法时没有旧样本，持灯移动时不延用旧局部光。

`Compare-Feedback.ps1` 检查同一构建的两次回放。两组须有相同的场景、事件和着色器哈希。逐帧比较抽样的深度、反照率和探针图，冷启动与环境重置帧还要比较完整浮点间接光。指定的稳定光照帧必须有额外的地板反弹，密闭无光与隔墙接收区不能出现残光。输出 `feedback-comparison.csv`。开关灯后的复用检查、换色和洞口测试仍然适用。

## S04 洞口

`Test-Cave.ps1` 独立生成 128 帧通道序列。它延长合成盒体，将相机朝向 +X 并从洞外移动到深处，全程关闭直射太阳。第 40 帧封口，第 48–79 帧持灯往返，第 80 帧灭灯，第 88 帧重新打开入口，第 96 帧起原路退回。脚本检查进出相同位置的深度哈希、天空梯度、持灯反弹和密闭时零残光。该测试不覆盖游戏内动态对象或原版亮度辅助。
