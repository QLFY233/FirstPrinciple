# CI、开发环境与上游同步（L2 指南）

> 对应原手册：§03、§4.3、§11.1、§11.3 · 完整参考：[Radiante-Hybrid-Windows-v1.md](../reference/Radiante-Hybrid-Windows-v1.md)

## 1. 环境分工原则

- **Windows 本机（运行与验证）**：只需 RTX 显卡驱动 / Vulkan 运行时、PowerShell、编辑工具、以及游戏集成时的独立 Fabric 26.4.1 实例（含 Java 25 运行时与 Fabric API）。**禁止默认在本机安装 Visual Studio / CMake / Vulkan SDK / Python / WSL 等重型编译环境**。
- **GitHub Actions（编译、打包、CPU 测试）**：托管 `windows-2025` runner 负责 CMake Release 原生编译、`native_tests`（CTest）、`:common:test`、`:fabric:build` 与 JAR 内 `prismrt.dll` 校验。
- **安全红线**：仅按 [AGENTS.md](../../../AGENTS.md) 的长期授权推送开发代码并手动触发构建。不改变仓库可见性、不上传私人存档/贴图/截图/原始日志、不改 `mod_version`、不创建 Release、不向上游推送、不覆盖玩家实例。

## 2. 仓库与工作流隔离

- `upstream` 指向 `https://github.com/Gabrieli2806/Radiante.git`（仅追踪 `mc/26.4`）。
- `origin` 指向开发仓库 `QLFY233/FirstPrinciple`（所有者于 2026-12-29 明确授权设为公开仓库以使用免费标准托管 runner），日常开发分支为 `hybrid/dev`（默认分支，不镜像上游所有分支和标签）；个人存档、材质包、捕获与凭据严守 `.gitignore` 绝不提交。
- 上游 `.github/workflows/build.yml` 含自动发布 Release / Modrinth / CurseForge 逻辑，已移出至 [docs/hybrid/upstream/workflows/build.yml](../upstream/workflows/build.yml) 存档。
- 当前唯一有效工作流为 `.github/workflows/hybrid-windows.yml`（仅 `workflow_dispatch` 手动触发，`permissions: contents: read`）。

## 3. 触发云构建与本机验包

### 3.1 触发与下载

```powershell
# 触发开发构建（默认当前仓库）
gh workflow run hybrid-windows.yml --ref hybrid/dev
gh run list --workflow hybrid-windows.yml --branch hybrid/dev --limit 5 --json databaseId,headSha,status,conclusion,url

# 填入本次目标 SHA 对应的 Run ID
$runId = Read-Host 'Run ID for the intended commit'
gh run watch $runId --exit-status
if ($LASTEXITCODE -ne 0) { throw 'Build failed or unavailable' }
gh run download $runId --pattern 'hybrid-win64-*' --dir ".\downloads\$runId"
```

### 3.2 解压后校验（防止串包 / 旧 DLL）

```powershell
# 在单个解压目录中执行
$meta = Get-Content .\build-info.json -Raw | ConvertFrom-Json
$expected = Read-Host 'Expected full Git commit'
if ($expected -notmatch '^[0-9a-fA-F]{40}$' -or $meta.GITHUB_SHA -ne $expected) { throw 'Unexpected commit' }
if ($meta.artifact -notmatch '^[A-Za-z0-9._+-]+\.jar$') { throw 'Unexpected artifact name' }
$actual = (Get-FileHash -LiteralPath $meta.artifact -Algorithm SHA256).Hash
if ($actual -ne $meta.jar_sha256) { throw 'Bad SHA256' }
$meta | Select-Object GITHUB_REPOSITORY,GITHUB_SHA,minecraft_version,mod_build,artifact
```

校验通过后再将 JAR 复制到**独立测试实例**的 `mods/`（同一实例只保留一个 Radiante JAR；保留上一可用包作为回退）。

## 4. `hybrid-windows.yml` 演进计划

| 阶段 | 工作流增量 | 验收信号 |
|---|---|---|
| M0 | 实跑首版，锁定 `ImageVersion`、`VULKAN_INSTALLER_SHA256`、`DLSS_COMMIT`；将第三方 Actions 标签换成审计过的完整 SHA | 两次冷构建成功；人工注入旧 DLL 时校验步骤失败 |
| M0 扩展 | 增加 `check_shaders.py`（含 `--ray-query`）与示例光影包校验 | PT / 手机 Ray Query 变体无编译回归 |
| M1a | 新增 CMake 目标 `renderlab`，产出 `renderlab-win64-<SHA>` 离线包与哈希清单 | 干净 Windows 机器解压即可跑 `renderlab.exe doctor` |
| M1b+ | 新增 `check_hybrid_shaders`（SPIR-V 验证 + 反射校验）与独立 shader 包产出 | 接口/布局错配自动拒绝 |

**失败排查顺序**：SDK 版本与签名 → NGX 目录 → CMake 配置 → `INSTALL` 产物 `prismrt.dll` → CTest → Gradle 任务图 → JAR 内 DLL 校验（禁止空 DLL 占位）。

## 5. 上游同步规范

1. 每次同步新建 `integration/upstream-YYYYMMDD` 分支，保留更新前 SHA。
2. 先检查 `.github/workflows/`、许可证文件与构建/数据格式变化，再处理代码冲突，**严禁把自动发布工作流带回 `.github/workflows/`**。
3. 提交按“只读接口抽离 / Hybrid 模块 / Java 预设 / 工具与测试”拆分，减少上游合并冲突。
4. 合并后复跑 L0 测试、同机 PT/Flux 回归、Hybrid 场景回放与包校验。
