#Requires -Version 7.0
# Generate an in-world command pack for an empty MC 26.4.1 Radiante flat test world.
param([Parameter(Mandatory)][string]$World)
$ErrorActionPreference = 'Stop'
$World = (Resolve-Path -LiteralPath $World).Path
if ((Split-Path $World -Leaf) -cne 'RadianteHybridBench' -or !(Test-Path "$World/level.dat")) {
    throw 'Expected a new RadianteHybridBench save.'
}
$pack = "$World/datapacks/hybrid_bench"
$dir = "$pack/data/bench/function"
if (Test-Path $pack) { throw "Pack already exists at $pack" }
New-Item -ItemType Directory -Path "$dir/build","$dir/switch" | Out-Null
'{"pack":{"description":"Radiante Hybrid Bench / 26.4.1","min_format":[129,0],"max_format":[129,0]}}' |
    Set-Content "$pack/pack.mcmeta" -Encoding utf8NoBOM

function Write-BenchFunction([string]$Name, [string[]]$Lines) {
    $Lines | Set-Content "$dir/$Name.mcfunction" -Encoding utf8NoBOM
}

# Each visit changes only time and pose. Switches remain in effect until explicitly restored.
$views = [ordered]@{
    d01  = '0.5 4 10.5 180 4'
    d02  = '160.5 7 12.5 180 16'
    d02b = '170.5 4 45.5 90 9'
    d03  = '320.5 4 4.5 180 6'
    d03b = '330.5 4 4.5 180 6'
    d04  = '480.5 4 7.5 180 3'
    d04b = '510.5 4 7.5 180 2'
    d05  = '0 7 169.5 180 30'
    d05b = '32.5 4 166.5 180 4'
    d05c = '64.5 4 166.5 180 4'
    d06  = '156.5 4 170.5 180 2'
    d06b = '160.5 4 170.5 180 2'
    d07  = '320 6 179.5 180 -10'
    d08  = '476.5 4 175.5 -164 -5'
    d08b = '481.5 4 158.5 180 40'
}
foreach ($id in $views.Keys) {
    $time = switch ($id) {
        d02b { 2100 }
        d04  { 6000 }
        d08  { 9700 }
        d08b { 9700 }
        default { 3000 }
    }
    Write-BenchFunction $id @("time set $time", "tp @s $($views[$id])")
}
Write-BenchFunction setup @'
difficulty peaceful
gamerule minecraft:advance_time false
gamerule minecraft:advance_weather false
gamerule minecraft:spawn_mobs false
gamerule minecraft:spawn_wandering_traders false
gamerule minecraft:spawn_patrols false
gamerule minecraft:spawn_phantoms false
gamerule minecraft:random_tick_speed 0
gamerule minecraft:fire_spread_radius_around_player 0
gamerule minecraft:respawn_radius 0
weather clear
setworldspawn 0 4 10 180 4
function bench:d01
'@

# D01. Asymmetric fiducials, neutral background and a stair/slab silhouette.
Write-BenchFunction build/d01 @'
fill -26 3 -12 26 3 15 light_gray_concrete
fill -26 4 -8 26 19 -8 white_concrete
fill -7 4 -3 -6 8 -2 gray_concrete
fill -4 4 0 -3 5 1 white_concrete
fill 3 4 -4 5 6 -2 gray_concrete
fill 1 4 1 1 7 1 white_concrete
fill 3 4 2 5 4 2 smooth_stone
fill 4 5 2 5 5 2 smooth_stone
setblock 5 6 2 smooth_stone_slab
setblock -2 4 4 red_concrete
setblock 4 4 4 blue_concrete
'@

# D02. Three contact conditions and a separate, off-camera caster east of the west-facing view.
Write-BenchFunction switch/pillar_on  'fill 173 4 42 174 16 43 gray_concrete'
Write-BenchFunction switch/pillar_off 'fill 173 4 42 174 16 43 air'
Write-BenchFunction build/d02 @'
fill 123 3 -22 197 3 20 light_gray_concrete
fill 123 4 -14 197 22 -14 white_concrete
fill 153 4 -6 154 10 -5 gray_concrete
fill 155 4 -8 161 6 -8 white_concrete
fill 164 6 -6 165 7 -5 gray_concrete
fill 156 4 3 156 4 5 white_concrete
fill 157 4 3 157 5 5 white_concrete
fill 158 4 3 158 6 5 white_concrete
fill 149 4 10 171 6 15 light_gray_concrete
fill 140 3 10 180 3 80 light_gray_concrete
fill 149 4 11 149 22 79 white_concrete
fill 160 4 50 161 6 51 gray_concrete
function bench:switch/pillar_on
'@

# D03. Fixed camera positions on either side of a shared wall. Add thickness on the source side.
Write-BenchFunction switch/light_on  'setblock 323 5 -2 sea_lantern'
Write-BenchFunction switch/light_off 'setblock 323 5 -2 air'
Write-BenchFunction switch/torch     'setblock 323 5 -2 torch'
Write-BenchFunction switch/roof_open 'fill 319 11 -3 320 11 -2 air'
Write-BenchFunction switch/roof_shut 'fill 319 11 -3 320 11 -2 light_gray_concrete'
Write-BenchFunction switch/wall_1    'fill 324 4 -5 324 10 5 air'
Write-BenchFunction switch/wall_2    'fill 324 4 -5 324 10 5 light_gray_concrete'
Write-BenchFunction build/d03 @'
fill 315 3 -6 335 11 6 light_gray_concrete hollow
fill 325 4 -5 325 10 5 light_gray_concrete
setblock 323 4 -2 light_gray_concrete
setblock 333 4 -2 light_gray_concrete
function bench:switch/light_on
'@

# D04. Reversible bounce panels, plus a separate real-block material gallery.
Write-BenchFunction switch/color_on @'
fill 475 4 -5 475 10 3 red_concrete
fill 485 4 -5 485 10 3 green_concrete
'@
Write-BenchFunction switch/color_off @'
fill 475 4 -5 475 10 3 light_gray_concrete
fill 485 4 -5 485 10 3 light_gray_concrete
'@
Write-BenchFunction build/d04 @'
fill 466 3 -7 494 3 11 light_gray_concrete
fill 466 4 -6 494 13 -6 white_concrete
fill 475 11 -5 485 11 3 light_gray_concrete
fill 479 11 -3 481 11 -1 air
fill 477 4 -3 478 7 -2 white_concrete
fill 481 4 0 482 5 1 white_concrete
function bench:switch/color_on
fill 494 3 -9 526 3 12 light_gray_concrete
fill 494 4 -5 526 14 -5 white_concrete
fill 504 4 -1 516 4 0 gray_concrete
setblock 504 5 0 smooth_stone
setblock 506 5 0 iron_block
setblock 508 5 0 gold_block
setblock 510 5 0 waxed_copper_block
setblock 512 5 0 waxed_oxidized_copper
setblock 514 5 0 diamond_block
setblock 516 5 0 obsidian
'@

# D05. Equal bottom material at four depths. Separate glass and cutout bays.
Write-BenchFunction build/d05 @'
fill -35 3 142 35 3 173 light_gray_concrete
fill -29 4 153 29 14 153 white_concrete
fill -9 -5 153 8 3 165 light_gray_concrete
fill -8 3 154 -5 3 164 water
fill -4 2 154 -1 3 164 water
fill 0 0 154 3 3 164 water
fill 4 -4 154 7 3 164 water
fill -5 4 167 5 6 170 light_gray_concrete
fill 14 3 150 85 3 171 light_gray_concrete
fill 14 4 154 85 16 154 white_concrete
fill 26 4 156 38 4 156 gray_concrete
fill 26 6 156 38 6 156 gray_concrete
fill 26 8 156 38 8 156 gray_concrete
fill 27 4 160 29 7 160 glass
fill 31 4 160 33 7 160 light_blue_stained_glass
fill 35 4 160 37 7 160 glass
fill 35 4 159 37 7 159 orange_stained_glass
fill 59 4 160 61 7 160 oak_leaves[persistent=true]
fill 63 4 160 65 7 160 spruce_leaves[persistent=true]
fill 67 4 160 69 7 160 birch_leaves[persistent=true]
'@

# D06. A lateral glide reveals high-contrast stripes behind the central occluder.
Write-BenchFunction build/d06 @(
    'fill 127 3 146 193 3 176 light_gray_concrete'
    'fill 127 4 151 193 20 151 white_concrete'
    foreach ($x in 154..166) {
        if ($x % 2 -eq 0) { "fill $x 4 152 $x 9 152 gray_concrete" }
    }
    'fill 159 4 164 161 7 164 gray_concrete'
    'fill 150 4 161 154 6 161 iron_bars'
    'fill 164 4 160 169 5 160 dark_oak_fence'
    foreach ($x in 155,156,157,163,164,165) { "fill $x 4 162 $x 9 162 iron_chain" }
    'fill 154 10 162 166 10 162 gray_concrete'
    'fill 165 4 164 167 4 164 smooth_stone_slab'
    'fill 165 4 163 167 4 163 stone_stairs[facing=north]'
)

# D07. Four sections meet at (320,160). The removable column straddles Y=16 too.
Write-BenchFunction switch/seam_on  'fill 319 4 159 320 19 160 gray_concrete'
Write-BenchFunction switch/seam_off 'fill 319 4 159 320 19 160 air'
Write-BenchFunction build/d07 @'
fill 277 3 136 362 3 182 light_gray_concrete
fill 277 4 153 362 36 153 white_concrete
fill 305 4 158 334 4 158 gray_concrete
fill 310 4 178 329 5 182 light_gray_concrete
function bench:switch/seam_on
'@

# D08. Timber and plaster lodge, glazing, a side lamp and a descending dog-leg passage.
Write-BenchFunction build/d08 @(
    'fill 453 3 138 507 3 180 light_gray_concrete'
    'fill 472 3 151 488 9 164 white_concrete hollow'
    'fill 473 3 152 487 3 163 spruce_planks'
    'fill 471 3 165 489 3 166 smooth_stone'
    'fill 471 9 150 489 9 165 dark_oak_planks'
    'fill 471 10 150 489 10 165 smooth_stone_slab'
    'fill 474 5 164 478 7 164 glass'
    'fill 484 5 164 486 7 164 glass'
    'fill 480 4 164 482 7 164 air'
    'fill 488 5 154 488 7 161 glass'
    foreach ($x in 472,479,483,488) {
        "fill $x 4 164 $x 8 164 stripped_spruce_log"
    }
    'fill 474 4 161 477 4 161 spruce_planks'
    'setblock 475 5 161 lantern'
    foreach ($i in 0..13) {
        $z = 157 - $i
        $y = 3 - $i
        "fill 480 $($y+1) $z 482 $($y+5) $z air"
        "fill 480 $y $z 482 $y $z stone_stairs[facing=south]"
    }
    'fill 479 -11 135 483 -1 143 sandstone'
    'fill 480 -10 136 482 -6 143 air'
    'fill 483 -10 136 493 -6 138 air'
    'setblock 479 0 153 sea_lantern'
    'setblock 493 -9 137 sea_lantern'
)

# Clickable chat entries stay out of all test views.
$menu = @(
    'tellraw @s {text:"Hybrid Bench   /   选择机位",color:"gold"}'
    foreach ($row in @(
        'd01 几何,d02 硬阴影,d02b 镜头外柱'
        'd03 亮室,d03b 暗室,d04 色溢,d04b 材质'
        'd05 水深,d05b 玻璃,d05c 树叶'
        'd06 横移起点,d06b 细杆,d07 区块交点'
        'd08 小屋,d08b 矿道'
        'switch/pillar_off 拆柱,switch/pillar_on 补柱,switch/seam_off 拆边界柱,switch/seam_on 补边界柱'
        'switch/light_on 亮灯,switch/torch 火把,switch/light_off 灭灯,switch/roof_open 天窗开,switch/roof_shut 天窗关'
        'switch/wall_1 单墙,switch/wall_2 双墙,switch/color_on 彩墙,switch/color_off 灰墙'
    )) {
        $buttons = foreach ($item in $row.Split(',')) {
            $id,$label = $item.Split(' ')
            $color = if ($id.StartsWith('switch/')) { 'yellow' } else { 'aqua' }
            '{text:"[' + $label + '] ",color:"' + $color + '",click_event:{action:"run_command",command:"/function bench:' + $id + '"}}'
        }
        'tellraw @s [' + ($buttons -join ',') + ']'
    }
)
Write-BenchFunction menu $menu
