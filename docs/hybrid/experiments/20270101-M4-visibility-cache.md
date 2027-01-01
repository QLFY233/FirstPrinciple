# 局部灯可见性缓存重复性

## 复现

[先前的 M5 对照](20261231-M5-ddgi-renderlab.md) 在关闭 GI 后仍然出现重复回放差异。原版照明派发在同一个表中查找和写入，多像素竞争同一个槽位。冷启动的第 0 帧已经有缓存命中。不同字段的非原子写入也可能来自不同像素。校验位无法阻止这种竞争。

## 第一轮，按帧发布

`87f8b9c3489f1673fc5859123a3adb8b79cdf3fc` 保留 65,536 个已发布条目，新增 1 MiB 暂存区。照明只读取已发布的值。暂存时用原子操作检测键与光源版本是否一致，以像素哈希排序选取一个完整的 RGB 样本。计算屏障后每槽一个线程发布已确认的样本并清空暂存区。冲突时保留旧值及原有年龄。写回计入光照耗时，写入计数仍代表提交的样本数。

[RenderLab 53068708193](https://github.com/QLFY233/FirstPrinciple/actions/runs/53068708193) 的 14 个文件校验通过，EXE 为 `4dedf046a18c07a756b07fd7f1d47bd2976054774e323c5ba3cf3d7e480343f7`。[Fabric 53068704814](https://github.com/QLFY233/FirstPrinciple/actions/runs/53068704814) JAR 为 `006b161b32c14f5c3dc5d0c40f10d0f01c4d6e88d829db8e2b802b3165ee35a8`，DLL 清单为 `20dae471468c7972b32316715a5fadfb74223da6b7c930175732ce98b6868da8`。仅验包，尚无该包游戏数据。

本机 `results/renderlab/cache-87f8b9c3-{False,True}/`。使用 [Test-VisibilityCache](../../../tests/hybrid/lighting/Test-VisibilityCache.ps1) 的 M4b 夹具，1280×720，FG 关闭，局部光调试视图，限制每像素 2 条局部射线。硬影、软影各一次关缓存和三次开缓存。每次独立启动，60 帧取 0、14、15、24、25、35、45、55 帧各 7 层文件。每档三轮 56 份文件哈希一致，逐帧计数一致，首帧无命中且等于关缓存画面。关缓存的第 14 帧仍匹配原 M4b 参考。硬影照明 P50 为 2.505–2.532 ms，软影 2.480–2.506 ms。

## 画质诊断

用相同夹具另跑硬影、关缓存、每像素最多 8 条射线的独立诊断，保留原始参考。帧 14 共 4 盏灯、2,481,408 条局部射线、0 次证据不足。用 `renderlab compare --profile inspect --expect-same-geometry` 检查同一帧。以下误差为局部光调试图归一化 RGB。

| 每像素 2 条射线 | 缺少证据 | 差异像素 / 921,600 | MAE | 最大绝对差 |
|---|---:|---:|---:|---:|
| 关闭缓存 | 1,240,704 | 310,176 | 0.015288 | 0.270588 |
| 旧版 `a6541434` 单次结果，不能稳定复现 | 295 | 159 | 0.000005 | 0.058824 |
| 按帧发布 `87f8b9c3` | 24,536 | 10,642 | 0.000340 | 0.160784 |

第一轮通过重复性，画质仍有退步。不同键持续竞争时均无法提交。下一轮只改变冲突处理，比较原机位误差与相同计数，保持缺失证据时禁止加光。

## 文件范围

涉及 `.github/workflows/renderlab-windows.yml`、`native/src/hybrid_core/{CMakeLists.txt,local_light_contract.hpp,replay_renderer.cpp,replay_renderer.hpp}`、`native/src/prism/render/modules/world/hybrid/hybrid_module.{cpp,hpp}`、`native/src/shader/world/hybrid/` 的 `hybrid_lighting.comp`、`m1c_sun_shadow.comp`、`{hybrid,replay}_vis_cache_commit.comp` 和 `common/{cluster_ubo_fields,hybrid_ray_inputs,replay_lighting_inputs,vis_cache_commit,vis_cache_stage}.glsl`，另含测试脚本、本报告与 [STATUS](../STATUS.md)。
