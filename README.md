# FirstPrinciple — Radiante Hybrid (Windows)

基于 [Radiante](https://github.com/Gabrieli2806/Radiante)（`mc/26.4` / Minecraft Java 26.4.1 / Fabric）开发的 **Windows Vulkan Hybrid 生存光影渲染路径**与离线验证工具链。

## 项目目标

在保留上游 Radiante Path Tracing（PT）与 Flux 的前提下，新增独立可选的 **Hybrid 世界渲染模块**：

- **光栅主可见性 + 硬件光追光照**：光栅绘制相机第一层可见性与 G-buffer，硬件 Ray Query 与探针缓存（CSM / 分簇局部灯 / DDGI / 选择性反射）负责昂贵的离屏光照查询，每份光只计算一次。
- **一份权威几何，两个宿主**：游戏内的 `HybridModule` 与独立无头验证器 `RenderLab` 共用同一份 `hybrid_core` 与着色器，支持脱离 Minecraft 离线回放真实区块与自动 A/B 回归。
- **云端编译、本机运行**：编译、打包与 CPU 单测全部交给 GitHub Actions（[hybrid-windows.yml](.github/workflows/hybrid-windows.yml)），Windows 本机默认无需安装 Visual Studio / CMake / Vulkan SDK，只用显卡驱动与下载产物跑 GPU 验证。

> **首发目标**：Windows 10/11 x64 · Minecraft Java 26.4.1 · Fabric · NVIDIA RTX。当前处于 **M0（云构建与上游基线）**，尚未包含 Hybrid 渲染实现或实机帧率数据。

## 快速开始

1. 查看当前进度与下一步命令：[docs/hybrid/STATUS.md](docs/hybrid/STATUS.md)
2. 确认锁定的上游提交与依赖版本：[docs/hybrid/upstream-lock.json](docs/hybrid/upstream-lock.json)
3. 在 GitHub Actions 手动运行 **Hybrid Windows development build**（分支 `hybrid/dev`），下载 `hybrid-win64-<SHA>-<attempt>`，校验 `build-info.json` 与 JAR SHA-256 后放入独立测试实例。详细流程见 [docs/hybrid/guides/ci-and-workflow.md](docs/hybrid/guides/ci-and-workflow.md)。

## 光影测试地图

在独立测试实例的单人游戏中打开 `RadianteHybridBench`，输入 `/function bench:menu` 选择机位。详见[地图使用指南](tests/hybrid/bench/README.md)，包含场景开关、拆柱对照、自动截图和存档恢复。

## 分层文档导航

本项目采用 4 层轻量文档结构，按需阅读，详见 [docs/hybrid/README.md](docs/hybrid/README.md)：

- **L0 入口**：`README.md`、[AGENTS.md](AGENTS.md)（AI 协作快速入口）、[docs/hybrid/README.md](docs/hybrid/README.md)
- **L1 实时状态**：[STATUS.md](docs/hybrid/STATUS.md) · [upstream-lock.json](docs/hybrid/upstream-lock.json) · [interfaces.md](docs/hybrid/interfaces.md)
- **L2 专题指南**：[CI 与上游同步](docs/hybrid/guides/ci-and-workflow.md) · [架构与帧管线](docs/hybrid/guides/architecture-and-pipeline.md) · [算法材质与远景](docs/hybrid/guides/rendering-and-lod.md) · [RenderLab 与测试](docs/hybrid/guides/renderlab-and-testing.md) · [路线图与合规](docs/hybrid/guides/roadmap-and-compliance.md)
- **L3 证据与归档**：[实验记录](docs/hybrid/experiments/README.md) · [原始设计手册 v1.0](docs/hybrid/reference/Radiante-Hybrid-Windows-v1.md) · [上游原文档](docs/hybrid/upstream/README.upstream.md)

## 许可证

沿用上游 Radiante 的 [GPL-3.0](LICENSE) 与 [第 7 条例外说明](LICENSE-EXCEPTION.md)。修改原生世界模块受 GPL-3.0 约束；厂商 SDK 与第三方资源许可分别单独审核，详见 [docs/hybrid/guides/roadmap-and-compliance.md](docs/hybrid/guides/roadmap-and-compliance.md)。
