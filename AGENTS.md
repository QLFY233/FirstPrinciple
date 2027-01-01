# AGENTS.md

面向在本仓库工作的 AI Agent 与开发者的精简启动说明。

## 这个项目在做什么

我们在上游 [Radiante](https://github.com/Gabrieli2806/Radiante)（`mc/26.4` 分支，MC 26.4.1 + Fabric）上实现一套 **Windows Vulkan Hybrid 生存渲染路径**：

- 保留上游 PT 与 Flux，新增独立可选的 Hybrid 模块（光栅主可见性 + 硬件 Ray Query 光照/阴影/DDGI/选择性反射）。
- 建设共享渲染内核 `hybrid_core` 与独立离线验证器 `RenderLab`，做到脱离游戏也能回放真实区块并跑自动化画质/耗时 A/B。
- **分工模式**：编译、打包和 CPU 测试放进 GitHub Actions（`.github/workflows/hybrid-windows.yml`）；Windows 本机默认只有编辑工具、PowerShell、游戏运行环境和 RTX 驱动，不安装大型本地编译链，只跑下载产物的 GPU 验证。

## 怎么开始工作

1. **先看现状**：读取 [docs/hybrid/STATUS.md](docs/hybrid/STATUS.md) 与 [docs/hybrid/upstream-lock.json](docs/hybrid/upstream-lock.json)，确认当前里程碑、最新通过 SHA、阻塞项和下一条任务。
2. **按需读专题**：从 [docs/hybrid/README.md](docs/hybrid/README.md) 找到当前任务对应的 L2 专题文档，涉及模块/图像对接时同步查看 [docs/hybrid/interfaces.md](docs/hybrid/interfaces.md)（不要每次通读 `reference/` 下 90 KB 原文）。
3. **改上游代码先看上游守则**：触碰 Radiante 原有 Java / C++ / Shader 文件时，同时遵守 [docs/hybrid/upstream/AGENTS.upstream.md](docs/hybrid/upstream/AGENTS.upstream.md)（特别是 JNI 头文件同步、`ModuleLayoutTest` / `PresetAssemblyTest` / `MixinTargetsTest` 与上游编码约定）。
4. **单变量推进与验证**：按 `M0 → M1a → M1b → M1c → M2+` 顺序推进，每轮只验证一个假设。所有者于 2026-12-30 长期授权向已公开的 `origin`（`QLFY233/FirstPrinciple`）的 `hybrid/dev` 推送开发代码并手动触发 `hybrid-windows.yml`，无需逐轮确认。下载校验产物后再在本机运行测试。
5. **收尾留痕**：将实验摘要写入 `docs/hybrid/experiments/`，更新 `docs/hybrid/STATUS.md`。每轮交付写明：改动文件清单、构建 Run ID / 本地证据、实测数据、已知问题与 `BLOCKED` 项、可回退 SHA 与下一条任务。

## 硬性边界

- **禁止**默认在本机安装 Visual Studio / CMake / Vulkan SDK / Python / WSL 等大型编译工具链。
- **禁止**自动公开仓库、创建 Release、修改上游 `mod_version`、向上游 `upstream` 推送、覆盖玩家个人游戏实例，或上传个人存档、第三方材质包与凭据。
- **禁止**把上游 `build.yml` 的发布逻辑恢复进 `.github/workflows/`。推送或触发云构建前核对上述授权仓库、分支与工作流，存档、截图、原始日志和凭据仅留本机。
- **禁止**通过关闭测试、替换参考图、静默回退渲染路径、调亮曝光或降分辨率来让验收过关；无法执行的检查明确标记 `BLOCKED` 并说明缺什么。
- **所有性能与帧率判断必须基于关闭 Frame Generation（FG）后的真实帧数据**；提交信息不加 `Co-Authored-By` 或任何 AI 署名行。

## 日常客户端同步

所有者于 2027-01-01 指定每轮交付都更新 `E:\FirstPrinciple_MC\versions\26.4.1-Fabric_0.20.1`。每次选定已通过云构建、验包与隔离实测的新版 Fabric 后，执行 `./tests/hybrid/Update-Client.ps1 -RunId <Run ID>`（若实测目录不同，传入 `-TestGame` 指向含 mods 和 radiante 的版本目录）。仅同步该实例的 Radiante JAR 和 prismrt.dll，等游戏正常退出、备份并核对哈希，汇报结果。禁止同步已撤回的实验版本或改动存档、设置及其他实例。仅文档、脚本或离线构建无新客户端时无需重装。
