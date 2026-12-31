# M4 实机回归 · 半透明实体、局部光和方块接触面

2026-12-31。旧版 `99b02485`（Run [52764911125](https://github.com/QLFY233/FirstPrinciple/actions/runs/52764911125)）与候选 `5b7b53db`（Run [52906320201](https://github.com/QLFY233/FirstPrinciple/actions/runs/52906320201)）。RTX 5060 Laptop，617.14，MC 26.4.1，原生 1920×1080，RD 12，FG 关。两包分别校验 JAR 和实际加载的 DLL。隔离启动器、存档、截图与原始日志仅留本机。

## 复现方法

- [Invoke-LightingRegression.ps1](../../../tests/hybrid/bench/Invoke-LightingRegression.ps1) 以独立测试根目录和已验包的 `build-info.json` 为参数。每次建新平坦世界，固定天气和时刻，检查 Hybrid 严格模式、原生分辨率和 FG。三光源场景只增加手持灵魂火把，保留墙上的普通火把与地面灵魂火把。
- [Measure-LightingRegression.ps1](../../../tests/hybrid/bench/Measure-LightingRegression.ps1) 读取上述输出目录。海晶灯固定机位在游戏 tick 155、158、162、167、171 截图，统计墙面半影矩形 [510,720) × [280,420) 相邻截图绿色通道绝对差。三灯用 y=310、x=860…1080 的红色通道相邻像素最大跳变检测突变。单位均为 8 位显示码值，不推断线性辐照度。
- 画质比较的变量为整个构建版本。下列场景分别验证单一现象，整包性能差异不能归因于某一项改动。

## 改动范围

- 实体层由 `EntityManager.java`、`HybridEntityLayers.java`、`hybrid_module.{cpp,hpp}`、`hybrid_entity_transparent.frag` 和 `HybridEntityLayersTest.java` 覆盖。史莱姆内层写深度，外层只读深度并按 alpha 合成。粒子统一用 0x20 掩码，日月和局部阴影射线不包含它，前向片元也不发阴影射线。它们仍需提交几何和光栅化，透明层用天空光近似，尚未接入完整局部光、排序与独立运动矢量。
- `ChunkManager.java` 只在 Hybrid 处理原版铁栏杆贴完整实心方块的端面。完整实体方块取角点天空光，清除随平滑采样产生的原版 AO。天空光控制当前半球环境填充，仍存在 6 位量化，DDGI 尚未接入。
- `BedrockPointLights.java`、`PBRVertexWriter.java`、`local_light_contract.hpp`、`chunk_geometry.cpp` 传递末地烛轴向、按向内偏移后的面归属去重。着色时沿射线在杆身近表面截止，保留基座和外部遮挡。
- `hybrid_cluster_mark.comp` 解开手部深度分区并标记实际切片与相邻切片。`hybrid_lighting.comp` 在默认三条局部射线覆盖范围内逐灯求交，超预算时剔除手持优先级对缓存亮度阈值的放大。
- `hybrid_local_light.glsl` 用像素坐标和光源稳定 ID 生成分层样本。`hybrid_material.glsl`、`hybrid_lighting.comp` 与 `hybrid_shadow_atrous.comp` 在降噪前后去除、恢复漫反射纹理调制，保留金属表面的原始辐亮度。两轮空间滤波各取 3×3 样本。静态噪声、运动中的屏幕空间图案和超预算缓存仍需分别评估。

## 实测结果

新包 JAR SHA256 为 `e0de3fe56d409a820a64a778af4f22b847e08ad5fdb08393ef1df13111882fea`，DLL 为 `88e943d69d1e39c337837ef37ba43e49e10d7e10858617289fded7fc64aa5232`。21 个 Hybrid 着色器通过 SPIR-V 校验，上游 PT 设置矩阵通过 41/41。主对照目录为 `results/bench/lighting_20261231_131230_946` 和 `results/bench/lighting_20261231_131705_677`。

| 检查 | 旧版 | 新版 |
|---|---|---|
| 三灯，末次统计的跳过数、墙面最大红色跳变 | 2,066,437、36 | 0、2 |
| 半影 117,600 次比较中有变化的次数、平均绝对差、最大差 | 32,234、0.29852、4 | 147、0.00125、1 |
| 末地烛 | 2 个代理，顶面黑环 | 1 个代理，基座顶面可辨，仍有接触影 |
| 史莱姆和火把粒子 | 外壳遮住内层 | 可见内层、火星和烟，阴影查询掩码排除粒子 |
| 白墙角 | 明显逐块台阶 | 渐变连续度提高 |
| 铁栏杆正面 | 主体 16,494 像素 | 主体轮廓 0 差异 |
| [铁栏杆斜视专项](20261231-Hybrid-iron-bars-contact.md) | 实心支撑处残留 320/320，悬空 40/40 | 实心支撑处残留 0/320，悬空 40/40 |

[手部脚本](../../../tests/hybrid/bench/Invoke-HandLighting.ps1) 用有手和隐藏手时法线色度差分去除界面暗角的影响。五个机位每个识别 72,294 个手部像素。旧版 `results/bench/hand_20261231_131936_625` 的无光源候选像素依次为 70,364、70,274、72,294、69,643、70,222。旧包采集的启动器输出中断，已从实例恢复日志并核实 32 张截图及 DLL。新版 `results/bench/hand_20261231_131809_822` 同口径全部为 0，暗室对照均为黑。此项验证分区失活，不等同于全场景抗锯齿。

草地 `grass.png` 的 [600,1080) × [600,860) 区域，8 位 Rec.709 平均亮度 44.52 → 44.46。水平、垂直两方向的纹素边界单像素亮度跳变中位数分别从 4.14 提升到 13.05、12.62。两图共同满足 14 像素剖面两端各 3 像素极差 ≤2、端间均值差 ≥8、中心同向跨半高，分别 1,196 和 1,707 对。平坦区相邻差 RMS 均低于 0.18。固定机位仍可见半影颗粒，禁止据此推断运动镜头或所有光源均无闪动。

## 整包性能对照

同机 `Invoke-Perf.ps1 -Mode Native -Seconds 15 -Scene forest,nether`，各一轮。两组均确认 `fg_active=false`、`renderer=hybrid`、`fallback=none`。旧、新证据分别在 `results/perf/20261231_131335_171` 与 `results/perf/20261231_132525_036`。

| 场景 | 平均 FPS | 1% Low | GPU 总耗时 ms | 阴影降噪 ms | 局部及主光照 ms |
|---|---:|---:|---:|---:|---:|
| 森林 | 197.18 → 188.74 | 119.90 → 126.06 | 4.490 → 4.756 | 0.978 → 1.218 | 0.485 → 0.491 |
| 下界 | 201.99 → 197.39 | 114.50 → 123.76 | 4.241 → 4.486 | 0.922 → 1.138 | 1.383 → 1.456 |

本轮平均帧率分别下降 4.3% 和 2.3%，主要新增 GPU 耗时出现在阴影降噪。短采样不支持判断长期帧率或粒子单项收益。保留本轮修复，下一次阴影优化以固定半影和运动镜头共同验收。铁栏杆专项已合入 [Invoke-IronBarsRegression.ps1](../../../tests/hybrid/bench/Invoke-IronBarsRegression.ps1)，顶部接触和自定义模型未覆盖。

## NVIDIA RR 能力核验

旧包独立目录未配置 NGX 时查询失败。核验本机 NVIDIA 签名的 `nvngx_dlss.dll` 和 `nvngx_dlssd.dll`（310.9.16）并复制到隔离实例后，能力记录为 `ray_reconstruction super_resolution`。PT 创建 RR、出图、切回 Hybrid 后正常退出，见 `results/m4fix/ngx/rr-stdout.log`。该次 PT 使用预设默认的 640×360 → 1920×1080，只验证运行能力，不纳入画质或性能比较。Hybrid 依旧只接 SR，RR 还需要漫反射和镜面反射引导图、镜面命中距离以及绕过现有降噪的专用合成流程。
