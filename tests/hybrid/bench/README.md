# RadianteHybridBench 光影测试地图使用指南

本机 MC 26.4.1 Fabric 创造超平坦存档，使用 Radiante 的平坦测试预设。世界保存在独立实例的 `saves/RadianteHybridBench`，数据包随存档走。原有 `RadianteM0Terrain` 继续承担真实地形测试。

## 第一次进图

1. 启动独立实例 `E:\FirstPrinciple_MC` 下的 `26.4.1-Fabric_0.20.1`，在「单人游戏」中打开 **RadianteHybridBench**。已有存档可以直接使用，无需再建图。
2. 在聊天栏执行 `/function bench:menu`，再按 T 打开聊天栏，点击中文机位名。也可以直接输入 `/function bench:d01` 回到起点，确认左红右蓝。
3. **先到机位，等区块加载，再操作开关。** 跨区远程切换可能因区块未加载而无效。按 F1 隐藏界面，再按 F2 截图。操作菜单前用 F1 恢复界面。手动截图保存在实例版本目录的 `screenshots` 中。

## 跟做一次镜头外阴影测试

在聊天栏逐条执行下列命令。每次切换后保持镜头不动，等画面稳定再截图。建议使用第一人称、FOV 70°、关闭 FG。如需消除玩家投影，先执行 `/gamemode spectator @s`，结束后执行 `/gamemode creative @s`。

| 步骤 | 聊天命令 | 观察或操作 |
|---|---|---|
| 定位 | `/function bench:d02b` | 面向西侧灰地，左侧有参照块 |
| A | `/function bench:switch/pillar_on` | 确保柱子存在，拍下右侧长影 |
| B | `/function bench:switch/pillar_off` | 长影应消失，左侧参照块位置不变 |
| A 复测 | `/function bench:switch/pillar_on` | 长影应恢复，拍完保留此状态 |

**切换机位、返回起点和退出存档都不会还原开关。** 如果 A 和复测 A 差异明显，先检查曝光、太阳轨道和区块加载情况，再判断是否有渲染问题。

## 机位与开关速查

把表中的小写机位名接在 `/function bench:` 后，开关名接在 `/function bench:switch/` 后。箭头右侧为默认状态。每次只改一个条件。例如用 `/function bench:d03b` 进入暗室，执行 `/function bench:switch/light_off` 拍灭灯基线，再用 `/function bench:switch/light_on` 拍亮灯对照，期间保持天窗关闭和单层隔墙。

| 机位 | 主要观察内容 | 切换与还原 |
|---|---|---|
| d01 | 红色在左、蓝色在右，比较柱体轮廓与阶梯深度 | 无 |
| d02 | 实心柱接地、悬空块阴影与阶梯自阴影 | 无 |
| d02b | 向西看，镜头东侧柱投影应随拆补消失和恢复，参照块保持原位 | `pillar_off` → `pillar_on` |
| d03 / d03b | 同一隔墙两侧的光源室和暗室。先测灭灯基线，再测净增亮度 | `light_off` 或 `torch` → `light_on`，`roof_open` → `roof_shut`，`wall_2` → `wall_1` |
| d04 / d04b | 灰墙和彩墙的间接光变化，另看实际方块的材质分类 | `color_off` → `color_on`，材料展台不代表数值粗糙度阶梯 |
| d05 / d05b / d05c | 从左至右 1、2、4、8 格水深，另有单层与叠层玻璃、三种持久树叶 | 不混合判定三类效果 |
| d06 / d06b | 从左侧平移经过中点，观察细杆闪烁和遮挡墙后露出的条纹 | 运动测试保留连续帧 |
| d07 | 中柱跨 X=320、Z=160 及 Y=16 边界，拆后看残影和地板连续性 | `seam_off` → `seam_on` |
| d08 / d08b | 有玻璃与灯笼的小屋、通往转角的下行矿道 | 检查明暗过渡与拐角漏光 |

开关命令示例为 `/function bench:switch/pillar_off`。固定机位通常使用时间 3000，d02b 用 2100，d04 用 6000，d08 和 d08b 用 9700。坐标和时间以 [New-BenchPack.ps1](New-BenchPack.ps1) 为准。默认太阳轨道倾角、方位角均为 0，改动后要重新确认落影位置。

## 自动截图

在仓库根目录使用 PowerShell 7 和本机已有的 `E:\FirstPrinciple_MC\launch-m0-test.ps1`。运行前退出该测试实例。以下命令各自独立，日常只抓需要的机位。

```powershell
./tests/hybrid/bench/Invoke-Bench.ps1 -View d02b
./tests/hybrid/bench/Invoke-Bench.ps1 -View d03,d03b
./tests/hybrid/bench/Invoke-Bench.ps1 -View all
```

三条命令分别拍单机位、两个机位和全部 15 个机位。默认只拍 `d01`。脚本沿用当前渲染管线和存档中的开关状态，设置 1920×1080、FOV 70、FG 关、HUD 隐藏、旁观模式。每次传送后等待 80 个客户端 tick 拍一张，最后返回 d01 创造模式并退出。

每次运行会在仓库的 `results/bench/bench_<时间戳>/` 下生成独立目录。按机位名查看 PNG，例如 `d02b.png`。出错先查同目录的 `capture-stdout.log` 和 `capture-stderr.log`。本机建图时的总览在 `results/bench/overview.png`，详见[实机记录](../../../docs/hybrid/experiments/20261229-hybrid-bench.md)。

脚本只拍当前状态，不会自动拆补方块、切换 PT / Flux / Hybrid 或给画质打分。曝光、后处理、渲染比例、资源包与风由当前管线决定，做定量验收前应另行固定并核对。客户端 tick 不能当作渲染帧数。

横移复现可在 DevAutomation 进入 d06 并稳定后使用 `glide=160,0,0,0.05,0,0,bench_end`，沿 X 正向平移 8 格。该命令只在终点截图。

## 排查与恢复

- **环境被改动**。在测试世界内执行 `/function bench:setup`，恢复和平难度、晴天、冻结时间和天气、关闭生物生成、随机刻为 0，并返回 d01。方块开关仍需按表逐项还原。
- **找不到世界或提示 Unknown function**。确认存档目录为 `E:\FirstPrinciple_MC\versions\26.4.1-Fabric_0.20.1\saves\RadianteHybridBench`。其下应直接包含 `level.dat` 和 `datapacks/hybrid_bench/data/bench/function/menu.mcfunction`，检查解压时是否多套了一层同名目录。
- **恢复本机备份**。退出游戏，先将已有同名世界移到 `saves` 之外保留。把仓库本地的 `results/bench/RadianteHybridBench.zip` 解压到版本目录的 `saves` 下。压缩包已包含顶层世界目录。
- **从零建图**。若没有备份，在配有本机启动脚本和 Radiante 的独立实例中执行 `./tests/hybrid/bench/Invoke-Bench.ps1 -Action Build`。脚本拒绝覆盖同名存档，会启动两次客户端，分别创建世界和加载数据包逐区施工。完成后用 `-View all` 检查各机位。

不要在个人世界中调用 `bench:build/` 下的施工函数。存档、日志、截图均留在本地。
