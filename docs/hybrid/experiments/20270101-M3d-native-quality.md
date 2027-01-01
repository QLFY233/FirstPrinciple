# M3d 原生与 DLSS SR Quality 实机补测

使用 [Fabric 53030634024](https://github.com/QLFY233/FirstPrinciple/actions/runs/53030634024) 的同一份 `1e81ccca0f085d2fa804b7a997fe84a45a9014db`。JAR 和 DLL 的 SHA-256 分别为 `1cdb814753791f455bfb34f4afd9d135da249b5cc77fbc7365e6483c4dba31e7` 和 `ca6c03bf1733ccd634268c7ae475a676d6ec6d43b47746fe8ab090004ba368d2`。

隔离副本 `results/m5-perf`，RTX 5060 Laptop，驱动 617.14。使用 [Invoke-Perf](../../../tests/hybrid/perf/README.md) 的 `-Mode Both -Ddgi Off`。先原生后 Quality，各一轮，每段目标 31 秒，输出 1920×1080，RD 12，FG 关闭。内部尺寸分别为 1920×1080、1280×720。两档均为 Hybrid，无回退。仅比较这一构建的两档设置，成品画质预算仍待验收。

| 机位 | 原生 FPS | 原生 1% low | Quality FPS | Quality 1% low | 原生最耗时 GPU 阶段，ms | Quality 最耗时 GPU 阶段，ms |
|---|---:|---:|---:|---:|---|---|
| 海岸 | 243.78 | 155.65 | 231.66 | 139.80 | G-buffer 1.030 | DLSS 1.231 |
| 林地 | 214.39 | 142.89 | 209.72 | 136.82 | G-buffer 1.447 | DLSS 1.264 |
| 雨天 | 206.56 | 119.54 | 202.23 | 117.69 | G-buffer 1.451 | DLSS 1.271 |
| 雷暴 | 200.25 | 104.79 | 198.66 | 103.55 | G-buffer 1.468 | DLSS 1.270 |
| 下界 | 219.25 | 131.16 | 222.56 | 133.68 | 光照 1.247 | DLSS 1.269 |
| 末地 | 377.23 | 240.06 | 315.73 | 210.85 | 阴影降噪 0.938 | DLSS 1.269 |

十二段采集校验通过。本轮 Quality 在下界快 3.31 FPS，其余机位慢 1.59 至 61.50 FPS。末地的平均帧时间由 2.651 增至 3.167 ms。单轮顺序采集不能排除频率与温度漂移，不据此改变默认档。

证据仅在本机 `results/perf/20270101_091101_891/`，包含 `report.json`、`summary.csv`、`modes.json`、每段帧记录和截图。早先中断的目录没有并入统计。文件改动仅为本报告和 [STATUS](../STATUS.md)。下一步单独比较相同构建下的 DDGI 开关和反弹设置。
