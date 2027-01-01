[← Settings](../settings.md) · [Index](../README.md)

# Lighting

![Radiante settings: Lighting](../../images/ui/settings-lighting.png)

| Control | Range | Default | What it does |
|---|---|---|---|
| **Day Brightness** | 0% – 400% | 25% | Sun and sky light by day. |
| **Night Brightness** | 0% – 400% | 35% | Moon and sky light by night. |
| **Light Source Brightness** | 0% – 400% | 12% | Blocks that give off light: torches, lava, glowstone… |
| **Translucency** | 0% – 200% | 100% | Sun and moonlight let through leaves and plants from behind (they glow against a low sun), and wrapped a little past the shadowed edge of ice and snow, with a blue tint. 0% lights only their sunny side. Costs no extra rays. Shader packs can set it per surface (`surface.mat.subSurface` in `hookSurface`). |
| **Block Light Sampling** | On / Off | On | Each surface casts a shadow ray straight at a nearby light. Much less noise at night and in caves. Needs Block Emission (in [Performance](performance.md)). |
| **Adaptive Light Grid** | On / Off | On | Learns per two-block world cell which nearby block lights actually reach surfaces unshadowed (NEE-AT) and picks them more often, mixed with uniform exploration so brightness stays exact. Cuts grain and crawling spots in rooms and caves with many lights while keeping sharp shadows. Needs Block Light Sampling. |
| **ReSTIR Block Lights** | On / Off | Off | Reuses the light each pixel picked across frames and neighbours. Much less noise in rooms with many lights before denoising, but softer shadows where several lights meet, and a little slower. Needs Block Light Sampling. |
| **ReSTIR Bounced Light** | On / Off | Off | ReSTIR GI: reuses the first bounce of light each pixel found across frames and neighbouring pixels. Less noise in rooms and caves lit only by bounced light; light that changes (a torch broken, a door opened) may take a moment to follow. Experimental: it can leave dark lines along corners and blotches while the camera moves. |
| **Entity Light Reach** | 8 – 256 blocks | 64 | How far from you glowing dropped items, item frames and end crystals still light their surroundings. Lower is a little faster where there are many. |

## Hybrid lighting

**Indirect Light (DDGI)** is experimental and off by default. When enabled, light probes replace the hemispherical ambient fill. Diffuse light bounces once by default. **Cave Ambient Brightness** applies only with DDGI off. Its setting is kept when you turn DDGI on.

**Multiple Diffuse Bounces** (Advanced) is off by default. It uses the last completed probe updates to estimate extra bounces. This takes more GPU time, and changes in lighting can take longer to appear. Turning off DDGI disables the control and keeps your choice for the next time you enable DDGI.

**Sky Light Assist** (Advanced) is off by default. With DDGI on, surfaces without a valid probe no longer receive automatic ambient fill. Enable this option to add a small amount of light to those surfaces in the Overworld. Minecraft's sky light limits the fill, and an extra ray checks for obstructions. Block light has no effect. Surfaces with valid probe lighting receive no extra light. Turning off DDGI keeps your choice. The `sky_assist` debug view shows only the light this option adds.

## Changing a held light

Changing the effective light in either hand clears denoiser and upscaler history once, including when the light is
removed or its brightness changes. This avoids a bright, discoloured afterimage of the previous light. The first
new frame can be noisier while accumulation resumes. Walking, hand animations and camera movement keep their history.

## Per-block HDR emission (Advanced)

Open **Lighting → Advanced → Block Emission**: one row per light block, drawn as in the inventory, its value reading **Pack colour** while untouched (the light keeps the colour its texture and pack give it; white means no change, not a white light), the colour covering all of
its textures (every face of a crafter, a command block or a furnace). Click a row to edit it: the picker shows the
block and a preview of the light it casts, and has RGB controls,
exposure, and numeric **linear HDR RGB** fields. **(1,1,1)** preserves the sampled light's colour and brightness;
**(0,0,0)** disables cast light; **(10,10,10)** casts ten times more light. The maximum per channel is 65408.
Values multiply the sampled illumination rather than replacing its texture. The visible glow keeps its resource-pack
colour and strength, including in reflections and through glass; edit the pack to change that appearance. Done stages the colour; Apply on the
settings screen updates geometry and lighting. Cancel leaves the colour alone; Reset restores neutral white.

The searchable list includes built-in sources, emissive LabPBR/MER textures from active packs, vines and saved
custom entries. Textures discovered only through a resource pack also cast sampled light, even if the block has
no vanilla light level. Overrides persist when a pack is disabled and are included in shared settings codes.
Old 0–1000% settings migrate automatically to equal RGB multipliers.

A pack may supply material-only RGB emission tints in `assets/radiante/emission_tints.json`, for example
`{"minecraft:block/sea_lantern":[0.9,0.95,1.0]}`. These tint the material's diffuse-derived cast light, preserving the
original diffuse texture and visible glow. The player's picker multiplies this authored tint. Dedicated held-light colours retain
their existing calibration and take the player's additional tint.

Unlit redstone ore casts a quarter of its light; touched, it casts all of it. **Light From Unlit Blocks** (on by
default) lets blocks with no light level, such as crimson and warped stems, cast light from their emissive textures.
It costs some frame time where many of them are in view.
