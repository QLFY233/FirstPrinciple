# Radiante Hybrid 文档导航（分层结构）

本目录将 90 KB 的基线手册拆分为 **4 层低维护文档**，每类信息只有一个单一事实源（Single Source of Truth），避免 AI 或开发者每次工作都要通读全文，也防止文档与代码漂移。

## 文档分层

| 层级 | 目录 / 文件 | 更新频率 | 职责 |
|---|---|---|---|
| **L0 入口** | [README.md](../../README.md)、[AGENTS.md](../../AGENTS.md)、本页 | 低 | 项目定位、快速上手、AI 启动守则与文档索引 |
| **L1 实时状态** | [STATUS.md](STATUS.md)、[upstream-lock.json](upstream-lock.json)、[interfaces.md](interfaces.md) | 每次里程碑 / 接口变更 | 当前阶段、锁定上游 SHA、已验证模块契约、阻塞项与下一步命令 |
| **L2 专题指南** | [guides/](guides/) 下 5 篇主题文档 | 按架构决策变更 | 按领域拆分的执行手册，工作时按需只读对应一篇 |
| **L3 证据与归档** | [experiments/](experiments/)、[reference/](reference/)、[upstream/](upstream/) | 只追加 / 只读归档 | 实验日志、v1.0 完整原始手册、被隔离/替换的上游原文件 |

## 按任务选读（L2 专题指南）

| 我现在要做什么 | 读哪一篇 | 对应原手册章节 |
|---|---|---|
| 跑云端构建、取包校验、同步上游 | [guides/ci-and-workflow.md](guides/ci-and-workflow.md) | §03、§4.3、§11.1 |
| 了解架构边界、帧管线、数据契约、性能预算 | [guides/architecture-and-pipeline.md](guides/architecture-and-pipeline.md) | §02、§04、§05、§08 |
| 调光照、材质、CSM/RT、DDGI、水体、DLSS、DH/Voxy | [guides/rendering-and-lod.md](guides/rendering-and-lod.md) | §06、§07 |
| 进入 RadianteHybridBench、选机位、切换和还原场景、自动截图 | [光影测试地图使用指南](../../tests/hybrid/bench/README.md) | 本机 L2 实操 |
| 做 RenderLab 离屏回放、场景格式、自动回归、A/B 实验 | [guides/renderlab-and-testing.md](guides/renderlab-and-testing.md) | §09、§10、§11 |
| 看 M0–M8 路线图、T01–T08 首轮任务、开源复用与许可 | [guides/roadmap-and-compliance.md](guides/roadmap-and-compliance.md) | §12、§13、§14 |

## 归档与原件

- 原始基线手册（只读）：[reference/Radiante-Hybrid-Windows-v1.md](reference/Radiante-Hybrid-Windows-v1.md)
- 已隔离的上游 CI（防止误触发发布）：[upstream/workflows/build.yml](upstream/workflows/build.yml)
- 上游原始说明与 AI 守则：[upstream/README.upstream.md](upstream/README.upstream.md)、[upstream/AGENTS.upstream.md](upstream/AGENTS.upstream.md)

## 维护原则

1. **状态只改 L1**：阶段、SHA、构建链接、已知问题只写进 `STATUS.md` 和 `upstream-lock.json`，不要散落在 L2 指南中。
2. **实验只追加 L3**：每次参数或算法实验在 `experiments/` 新建记录，遵循 [experiments/README.md](experiments/README.md) 模板。
3. **代码优先于文档**：与实际源码或构建脚本冲突时，以代码和实测为准，随后同步修正 `interfaces.md` 或对应 L2 指南。
4. **不要编辑 `reference/`**：`reference/Radiante-Hybrid-Windows-v1.md` 作为决策基线快照保持原样。
