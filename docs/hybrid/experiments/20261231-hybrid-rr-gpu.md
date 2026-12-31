# Hybrid RR 实机对照 · 2026-12-31

测试包来自 [Run 52946121025](https://github.com/QLFY233/FirstPrinciple/actions/runs/52946121025)，提交 `2bbcea46e57ac9af0ece4e2eb6e54a1317e975f2`。四次启动均在 `results/m4fix`。安装后 JAR 及各次退出后的实载 DLL 与 [CI 记录](20261231-hybrid-dlss-rr.md) 的 SHA-256 相符。设备为 RTX 5060 Laptop GPU，驱动 617.14，Minecraft 26.4.1，Fabric Loader 0.20.1，实例的 Fabric API 为 0.170.1+26.4.1。

## 复测

在已安装同包、两份锁定 NGX 组件及独立启动器的仓库根目录运行。

```powershell
$info = (Get-Item downloads/52946121025/*/build-info.json).FullName
./tests/hybrid/perf/Invoke-Perf.ps1 -BuildInfo $info -McRoot (Resolve-Path results/m4fix).Path -Mode RRMatrix -Scene coast,forest,nether -Seconds 17
```

同种子、同路线、晴天正午、旁观第一人称、FOV 70、有效 RD 12、1920×1080 输出，关 FG、VSync、Reflex、HDR。固定 Ray Query、透明太阳阴影、软影、洞穴亮度 1、水效果 1。每个机位传送后约 12 秒截图，再等 2 秒采样。各档独立启动，顺序为 DLAA RR、DLAA SR、Native、质量 RR。前三档内部 1920×1080，仅质量 RR 内部 1280×720。短测只用于判断此次开销和选择配置。

## 实测

平均 FPS 为帧数除以逐帧总时长，1% low 为最慢 1% 帧平均耗时的倒数。GPU、DLSS 及 Hybrid 阴影降噪均为毫秒，取日志内完整 60 帧窗口均值，排除首个跨界窗口。破折号表示没有该计时项。

| 档位 | 机位 | 平均 FPS | 1% low | GPU | DLSS | 阴影降噪 | 秒 | 真实帧 |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| DLAA RR | 海岸 | 74.11 | 61.70 | 12.93 | 9.54 | — | 16.9872 | 1259 |
| DLAA RR | 森林 | 69.20 | 54.24 | 13.86 | 9.95 | — | 16.9945 | 1176 |
| DLAA RR | 下界 | 68.97 | 53.71 | 13.93 | 10.03 | — | 16.9772 | 1171 |
| DLAA SR | 海岸 | 159.38 | 106.29 | 5.70 | 1.46 | 0.94 | 16.9910 | 2708 |
| DLAA SR | 森林 | 142.76 | 98.94 | 6.43 | 1.51 | 1.27 | 16.9933 | 2426 |
| DLAA SR | 下界 | 142.76 | 96.09 | 6.43 | 1.52 | 1.22 | 16.9862 | 2425 |
| Native | 海岸 | 201.58 | 120.50 | 4.39 | — | 1.02 | 16.9904 | 3425 |
| Native | 森林 | 180.51 | 105.88 | 4.99 | — | 1.34 | 16.9910 | 3067 |
| Native | 下界 | 187.42 | 118.02 | 4.70 | — | 1.24 | 16.9935 | 3185 |
| 质量 RR | 海岸 | 115.61 | 79.27 | 8.07 | 5.35 | — | 16.9881 | 1964 |
| 质量 RR | 森林 | 110.39 | 78.18 | 8.48 | 5.44 | — | 16.9945 | 1876 |
| 质量 RR | 下界 | 114.64 | 81.91 | 8.14 | 5.51 | — | 16.9920 | 1948 |

12 段合计 203.8789 秒，26,630 帧。各段实测投影 FOV 77°，首尾均无回退，无丢帧和截断。各段 GPU 平均温度 83.75–86.50 °C。单轮、顺序固定，功耗和频率会波动。围绕平均 100 FPS 目标，优先 DLAA SR，追求帧率选 Native，指定 RR 时选质量 RR。质量 RR 降低了内部尺寸，不能当成原生达标。DLAA RR 三机位均低于目标，森林和下界的 1% low 低于 60 FPS。

## 路径与配置

- 启动早期有 RR 与 SR 不可用警告。原生端会先探测驱动路径，失败后再尝试实例组件。进程模块中确认加载了实例 `radiante/dlss` 下面的两份 DLL。初次选择 RR 时有过 640×360 的过渡创建，采样前已重建至 DLAA，未将过渡帧计入。
- 第二次启动在切换预设前按保存值创建了 1920×1080 RR，随后切到同分辨率 SR。两份 YAML 的差异只有预设名与 RR 布尔值。两档保持软影开启。森林和下界换用 RR 后省下约 1.2 ms 自带降噪，但 DLSS 模块增加约 8.5 ms，GPU 总耗时增加约 7.5 ms。
- 四次进程均正常退出。stdout 和 stderr 未见 DLSS Error 或 NGX 求值错误。结合最终创建尺寸、首尾预设、Hybrid RR 标志、持续非零 DLSS GPU 耗时、RR 下自带降噪消失及截图，确认 NGX 路径生效。封装只记录失败，没有逐帧成功计数。离线实例的 Realms 鉴权失败与本地世界采样无关。
- 本地 `results/rr-52946121025-dlaa/` 中的 `pipeline.yaml` 和 `options.properties` 逐字节来自 DLAA RR。后者沿用默认关闭的 FG 和 Reflex，VSync 与视距属于游戏选项。测试脚本会在运行时另外明确设置并检查这些开关。

## 画质与限制

本地 `coast-detail.png` 和 `forest-detail.png` 按左上 Native、右上 DLAA SR、左下 DLAA RR、右下质量 RR 排列 1:1 裁剪。海岸的折射水面、水下植被和岸线可辨。Native 远树与树冠下缘锯齿明显，SR 和 RR 均能平滑轮廓。RR 的细藤和叶隙较软，静帧未显示足以抵消 DLAA RR 耗时的明显优势。四档海面均可见局部窄条纹。

下界远处出现大片蓝灰背景，同包 Native 和旧版 Native 也有，当前证据不能将其归因于 RR。下界局部光源达到 1024 上限，日志中的光源丢弃与簇溢出仍需单独跟进。这里的丢弃计数与帧采样丢帧是两件事。

各机位静帧包含不同时刻的实体和水波，不适宜直接以全图像素差判定优劣。**BLOCKED** 为运动稳定性的定量结论，单张截图不能排除转头、移动手持光源及半透明边缘拖影。下一步用固定运动轨迹录制连续帧，对比同分辨率 SR 与 RR。

## 本地证据

`Test-Perf.ps1` 与实测目录重算通过，`git diff --check` 通过。客户端已退出，测试前的三个设置文件按哈希确认恢复。新版 JAR 留在独立实例，旧包备份为 `results/m4fix/before-rr.jar`。

`results/perf/20261231_182750_041/` 保存逐帧 CSV、GPU 传感器、日志、运行指令、各档配置、原始 PNG、`plan.json`、`report.json`、`summary.csv` 与 `perf.html`。不上传实例、截图、日志或启动参数。工具变更位于 `tests/hybrid/perf/` 的 `Invoke-Perf.ps1`、`Measure-Perf.ps1`、`Test-Perf.ps1`、`Write-PerfChart.ps1` 与 `README.md`。
