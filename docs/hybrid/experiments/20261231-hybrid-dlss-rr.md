# Hybrid 可选 DLSS Ray Reconstruction 离线接入

2026-12-31，工作区基线 `9a8b3885`。本轮只验证 Hybrid 能否复用现有 DLSS RR 输入契约。Run [52946121025](https://github.com/QLFY233/FirstPrinciple/actions/runs/52946121025) · SHA `2bbcea46e57ac9af0ece4e2eb6e54a1317e975f2`（Hybrid RR 原生构建、CPU 测试、Java 测试、Fabric 打包与本地验包通过）。GPU 验收待做。

## 接入与边界

- 沿用 `render_pipeline.preset.rt_dlss`（RR）和 `rt_nrd_dlss`（SR）。Hybrid 默认选择及自动推荐维持原策略。两项 NGX 能力独立检查，兼具时在 DLSS 高级选项切换，只支持 RR 时可显式选 DLSS。请求不可用的 DLSS 预设时，日志同时给出请求和实际选择。PT、Flux 以及共享 NGX 封装沿用原实现。
- 原五个输出索引不动。Hybrid 在 5–7 追加漫反射底色与金属度、方向镜面反射率、镜面命中距离，格式依次为 RGBA8 UNORM、RGBA8 UNORM、R16F。下游先分配图像，原生端按三张引导图是否全部接通识别 RR，部分连接拒绝构建。其他预设使用 1×1 占位，着色器不访问。Java 模块定义与 DLL 必须配套。
- RR 保留软影采样，跳过 Hybrid 阴影时域累积及两轮 À-Trous，直接着色后合成透明层。沿用不透明主表面的深度、运动、法线和粗糙度。方向反射率复用 PT 的 `reflectionAlbedoGuide`，F0 与 Hybrid 局部光一致。天空用归一化辐亮度，镜面为零。当前没有追踪镜面次级射线，按 PT 未采样约定写零距离，不能用主深度、遮挡距离或射线未命中哨兵替代。
- 折射偏移非零的透明像素在镜面 alpha 写 0.8，沿用 DLSS 偏置遮罩的优先当前帧语义。没有独立透明层运动矢量，水面、玻璃、遮挡边缘仍可能重影。RR 下原阴影降噪资源仍分配，未测显存净变化。

## 离线证据

- 按 `native/src/shader/CMakeLists.txt` 的包含目录，用 `glslangValidator -V --target-env vulkan1.4` 编译 Hybrid 目录全部 21 个阶段，逐个经 `spirv-val --target-env vulkan1.4` 验证，21/21 通过。光照 SPIR-V 147176 字节。反汇编核对绑定 28–30 与原生输出槽 5–7 一致。
- PowerShell 校验 Hybrid 输出与 DLSS 输入八组名称和格式、原生输出数量、三种语言 JSON 和提示键，全部通过。JDK 25 的 `JavacTask.parse()` 解析六个变更 Java 文件通过，仅覆盖语法。`git diff --check -- common native` 通过。
- 扩展 `PresetAssemblyTest`，覆盖输出顺序、实际图像 ID、无 NRD、SR → RR → SR → RR、仅 RR、缺 RR、无 DLSS 和 Flux / PT / Hybrid 往返。
- **BLOCKED**　GPU 画质、时序、性能及 NGX 实际创建和求值均未验收。

## 集成验证

- 代码提交 [2bbcea46](https://github.com/QLFY233/FirstPrinciple/commit/2bbcea46e57ac9af0ece4e2eb6e54a1317e975f2) 包含 15 个文件，覆盖 Java 设置与管线、模块定义、三种语言资源、原生模块、光照和透明合成着色器及预设测试。
- 从 `downloads/52946121025/` 核对构建仓库、提交和 Run ID，解压内嵌 DLL，校验两份 SHA-256，确认模块定义含三张引导图且 DLL 含 RR 模式日志。
- JAR SHA-256 `2b9c2c4f4f4feea238196c8218b1f76d7fa7df523c6fe9aedbff219a49d7b5f9`
- DLL SHA-256 `b85302f28c16ce0e94afa040f546a4a70cea8c97e4bd710cba2fa4b10fa9d982`

## 下一步

在相同输出、质量档、机位和关闭 FG 的条件下对照 SR 与 RR。核对 Hybrid 的 `ray_reconstruction=on/off`、DLSS 创建日志、NGX 错误和 `hybrid:shadow_denoise` 计时项。RR 下该项应消失，切回开启软影的 SR 后应恢复。检查切换、传送、手持光源移动、树叶及水面折射。记录实际内部分辨率和真实帧耗时，创建日志本身不足以证明求值成功。
