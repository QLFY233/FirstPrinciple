# Radiante Hybrid 当前状态（L1 实时记录）

> 本文件是当前进度、已通过提交、阻塞项与下一步命令的唯一事实源。每次完成可验证步骤后更新。

## 总览

| 字段 | 当前值 |
|---|---|
| 当前里程碑 | `M0`（云构建与上游基线） |
| 当前任务 | `T01` 完成、`T02` 就绪（待首次运行 GitHub Actions） |
| 工作分支 | `hybrid/dev` |
| 上游锁定基线 | `Gabrieli2806/Radiante` @ `mc/26.4` (`8dfb2a7ed42e5d85160aebf2b907ea65d414aa47`) |
| 最后通过的云构建 SHA | `none`（尚未触发首次 CI 运行） |
| 可回退基线 | `8dfb2a7ed42e5d85160aebf2b907ea65d414aa47`（纯净上游 `mc/26.4`） |
| 最后更新日期 | `2026-12-29` |

## M0 进度清单

- [x] **T01 基线初始化**：克隆 `mc/26.4`，建分支 `hybrid/dev`，记录 `upstream-lock.json` 与许可哈希，检查并隔离 `.github/workflows/build.yml`。
- [x] **文档与工作流就位**：安装 `.github/workflows/hybrid-windows.yml`，建立 `docs/hybrid/` 分层文档、更新 `.gitignore`、`README.md` 与 `AGENTS.md`。
- [ ] **T02 首次云构建验证**：在 GitHub Actions 手动运行 `Hybrid Windows development build`，回填 `VULKAN_INSTALLER_SHA256`、`DLSS_COMMIT` 与首次 artifact 校验结果。
- [ ] **T03 本机 GPU 基线与远景调查**：独立 Fabric 26.4.1 实例加载云端 JAR，验证本次 `prismrt.dll` 生效，记录本机设备/驱动与 PT/Flux 基线，并核实 Voxy 对 MC 26.4.1 的可用性与许可。

## 当前阻塞 / 未验证项（BLOCKED / UNKNOWN）

- `ci_first_run`: 尚未执行 GitHub Windows runner 构建，PowerShell、Vulkan SDK 安装、CMake/Gradle 编译与 JAR 内 DLL 校验均待 T02 实跑确认。
- `local_gpu_test`: 尚未在真实 RTX 机器的 Minecraft 26.4.1 Fabric 实例中运行成品 JAR（标记为 `not_run`）。
- `voxy_mc_26_4`: Voxy 在 26.4.1 的兼容版本、只读数据接口及许可条款待 T03 核查。

## 下一条可执行命令

推送后触发 M0 首次 Windows 开发构建（需在仓库拥有 Actions 权限）：

```powershell
gh workflow run hybrid-windows.yml --ref hybrid/dev
gh run list --workflow hybrid-windows.yml --branch hybrid/dev --limit 5
```

构建完成后下载 artifact，在解压目录校验 `build-info.json` 与 JAR SHA-256，见 [guides/ci-and-workflow.md](guides/ci-and-workflow.md)。
