# RTX Remix: what was tested

Notes from tuning Remix Plus 2.2.1 (x86) on Trophy Hunter 2003 v1.1, Proton 10.0, an RTX 2050 laptop GPU
(1920x1200 panel), Remix's Low preset. None of the settings below are in `rtx.conf`: the result looked
worse than the game without Remix, so `rtx.conf` stays the minimal setup. They're here so the next attempt
doesn't start from zero.

**Summary:** every trick the game uses to look right breaks under path tracing. Its sky is a screen clear,
its mountains a translucent ring around the camera, its grass alpha-blended cards and its ground blended
terrain layers. Each has a workaround below, and each workaround costs something visible. Looking better
than the original would need replacement assets (sky, mountains, terrain materials), not just settings.

## How the game draws a frame

Traced with apitrace on the game without Remix:

- **No sky dome.** Each frame starts with `Clear(color = FOGCOLOR)`. The fog colour comes from the time of
  day's `FogFrame` table (dawn: `0xFFFBDEAE`, a tan). The sky is that colour; everything is fogged into it
  (`FOGVERTEXMODE LINEAR`, `RANGEFOGENABLE`).
- **Terrain first**, as 289-vertex patches, each blending several layers (needles/gravel, grass) with a
  dark grey noise overlay on top.
- **Mountain panorama:** right after the terrain, a 66-vertex, 32-sided ring centred on the camera,
  material alpha 0.2, no depth writes. A faint backdrop.
- **Cloud layer** (`0x422F257C510A5B5F`) only with rain or snow.
- Fixed-function lighting: two directional lights (sun, blue fill) from the time of day's `LightFrame`.
- World units are metres; Z is up.
- The game clock runs ~10 game minutes per real minute (a 24 h day in ~150 min); matches start at 6:00.

## Results

| what | setting | result |
|---|---|---|
| Crash at start (`xf86vm_free_modes`) on a 1920x1200 panel | `-Res` = monitor's mode | fixed; in `install-rtx.sh` |
| Texture hashes differ between installs | full texture detail (as `install.sh --max-detail`) | fixed; in `install-rtx.sh` |
| Terrain patches end in hard edges ("chunks") | `rtx.terrainBaker.enableBaking = True`, `rtx.terrainTextures = 0x099F8A76ABD2569D, 0xE64988CC2E35F037` (Alaska Peninsula) | works with the game's own sky |
| Baked ground grey | `rtx.zUp = True` (later replaced, see the next row); `rtx.ignoreTextures = 0x8C8766E8C0339543` (the grey overlay; tagged as terrain it greys everything) | fixed |
| Baked ground streaked in lines along one direction (worst near the rivers) | `rtx.zUp = False` with `rtx.leftHandedCoordinateSystem = True`. The game is Y-up (height is the middle coordinate), so `zUp = True` baked the ground from the side. `zUp = False` alone bakes nothing (the baker looks up from below); left-handed fixes that | fixed: sharp ground, cobble fades into snow by the water |
| Far hills baked dark grey (no snow) | shim: far terrain is drawn at lower detail (25/32, 81/114, 9/8 vertices/triangles and seam strips) with the full patches' textures; the shim now treats any triangle list with a learned terrain texture as terrain, so far patches lose the time-of-day lighting too | fixed: snow on far slopes |
| Trees: needles thin and see-through, far trees black | shim: tree draws (FVF 0x252, alpha test ref 1 plus blending, colour from the material) drawn as cutouts (blend off, ref 128) and with colour from the texture alone. Remix read the blend as translucency and "diffuse" as the vertex colour, which the far tree models leave at 00000000 | fixed: green far trees and clean reflections |
| Baked ground blurry | `rtx.terrainBaker.cascadeMap.levelHalfWidth = 0.15` | sharper. `rtx.sceneScale = 0.01` also sharpened it but turned grass black and the haze 100x denser |
| Sky blown out to white | `rtx.lightConversionDistantLightFixedIntensity = 12` | sky back to pale, not white |
| Sky pale grey, ignores time of day (dawn 212,208,202; game: 251,222,174) | `rtx.fogColorScale = 1`, `rtx.volumetrics.enableFogColorRemap`, `rtx.enableFog = False`, `rtx.atmosphere.aerialPerspective` off, `rtx.skyBrightness = 0.3`, `rtx.numos.gameFogInHaze` | no effect (sky brightness only darkens it). In the game's-skybox mode Remix doesn't use the clear colour |
| Physical sky | `rtx.skyMode = 1` (NUMOS) | a real sky, but see the problems below |
| NUMOS sky black | `rtx.atmosphere.unitsPerMeter = 1` (default 100 made the game's fog 38 m deep), `rtx.atmosphere.timeOfDayHours = 6.5` (sun at the horizon at 6.0) | dawn sky |
| NUMOS time of day | `rtx.atmosphere.timeCycleEnable = True`, `rtx.atmosphere.dayLengthMinutes = 150` | runs at the game clock's speed, but starts when the game launches, not with the match, so it drifts. Following the game's clock needs a game plugin |
| Flat sheets with hard edges in the sky | `rtx.atmosphere.cloudEnabled = False` | gone (they were NUMOS clouds), no clouds left |
| Ground buried in thick fog | `rtx.numos.gameFogInHaze = False` | clear |
| Scene far too bright and teal | `rtx.ignoreGameDirectionalLights = True` (the game's lights added to NUMOS's sun and sky) | right brightness, but the low NUMOS sun tints everything brown at dawn |
| Ground missing with NUMOS (trunks go on into sky) | `rtx.skyAutoDetect = 0`: auto-detect takes the first draws (the terrain) as sky | ground back |
| Ground textureless, mirrors the sky | `rtx.terrainBaker.enableBaking = False`: with NUMOS and auto-detect off the bake comes out empty | textured, terrain seams can return |
| `rtx.atmosphere.hazeMode = 1` (v3 haze) | | no visible difference |
| No shadows, flat light (after the axis fix) | game's lights logged by the shim: a warm sun 10 degrees up (direction -0.98, -0.18, 0) and a bluish fill from the opposite side; ignoring them changed almost nothing, so the bright game sky lit everything. A stronger converted sun (`rtx.lightConversionDistantLightFixedIntensity = 40`) blew out the scene, lower `rtx.skyBrightness` only greyed it | the game's sky can't give shadows |
| Physical sky again, after the axis fix | `rtx.skyMode = 1`, `rtx.skyAutoDetect = 0`, `rtx.atmosphere.unitsPerMeter = 1`, `cloudEnabled = False`, `rtx.numos.gameFogInHaze = False`, `rtx.ignoreGameDirectionalLights = True`. With `zUp = False` + left-handed the ground and the terrain bake now work with it | blue sky, a real sun, sharp tree shadows |
| Low sun and haze like the game's dawn | `rtx.atmosphere.sunElevation = 15` (live), `rtx.atmosphere.fogVisibilityMeters = 3000` (800 at first: too thick later in the morning), `rtx.atmosphere.fogTint = 1.0, 0.88, 0.7` (live). `timeOfDayHours` didn't change the sun live | warm hazy horizon, long shadows |
| Sun at other times of day | held at -6, -3, -1, 0.5, 2, 8, 25, 45 and 75 degrees: 0.5-8 pink to golden dawn light, 25-75 white daylight with shorter shadows, -1 to -3 dim violet twilight, -6 nearly black | all usable down to about -4 |
| Sun following the game clock | the shim reads the game's strongest directional light every 30 frames and sets `rtx.atmosphere.sunElevation` and `sunRotation` from it (azimuth `atan2(x, z)` of the direction towards the sun; offset 0 matches, checked against the camera direction and the shadows). Held at -4 degrees or above | the sun rises from 10 degrees at the dawn start, about 1-2 degrees a minute |
| Haze hid the far hills (later in the morning the game's own fog thins) | `rtx.atmosphere.fogVisibilityMeters` 1500 / 3000 / 6000 (live): 1500 still milky, 6000 loses the haze | 3000 |
| Mountain panorama ring as sky with the physical sky | `rtx.skyBoxTextures = 0x9B251CB65592C18D` instead of ignoring it | not drawn (the physical sky replaces the skybox); kept ignored |
| Shallow water (a ford) showed as dry stony riverbed with teal stripes; the original shows green water | water draws logged by the shim: the same two water passes as the deep river, constant opacity (material alpha 0.82), no fade. The riverbed there is a little above the water plane; the game's raster depth test hides that, the path tracer doesn't. Stronger absorption in the material (`transmittance_measurement_distance` 0.3) changed nothing there | the shim lifts water draws 30 cm (world transform): green water over the bed. With the lift the material's absorption could stay as it was |
| Pale beige tree trunks (the original's are dark grey-brown) | logged: trunks are FVF 0x252 without alpha test or blend, white material, texture x lighting; the bark textures are mid grey (mean about 128) and low in contrast, the game's lighting makes them about 0.6. Texture-only colour and a -4 mip bias didn't add detail; baker off changed nothing | the shim multiplies stage 0 by a texture factor `0x585858`, which Remix honours: brown trunks, a darker rifle and moose, closer to the original. The bark pattern stays faint |
| `rtx.shadowTerminator.enableOffset`, `soften` | live, on the striped slope | no visible change |
| Sawtooth stripes on sloped ground at a low sun | `rtx.smoothNormalsTextures` = the terrain textures. Terrain vertices have no normals, so alternate triangles of a slope faced away from the sun. Not the mountain ring (ignoring it didn't help) and not the bake (baker off kept them); texture lists only apply after a restart | fixed |
| Straight-edged light and dark patches on distant snow at a low sun (spot 3) | still there with the baker off, terrain unlit off, straight-up normals from a second vertex stream, the blended layers lifted 2-100 mm, `aerialPerspectiveSceneShadow` off, `shadowTerminator.enableOffset` (softens ridge shadows but drops the rocks' shadows), `sunShadowSoftnessDeg` 0.27-5, ReSTIR GI instead of SHARC, haze off, or with any one terrain draw shape skipped. Faint at 25 degrees, gone at 50: the terrain's large flat triangles each lose direct sun once they tilt away from it, and Remix has no option for that | the shim lifts the daytime sun to at least 22 degrees (`sunmin`), rescaling the rest of the arc: patches gone, dawn looks more like morning |
| Mountain panorama ring with the physical sky | `rtx.ignoreTextures` += `0x9B251CB65592C18D` | no ring standing around the camera; the haze covers the distance |
| See-through grass | `rtx.hairCardTextures = 0x0EFAE2949B287FDA, 0x4637792C1B2BBB26, 0xD707AE46C2AFC24D` (short grass, weeds, tall grass) | solid blades |

## The mountain panorama (`0x9B251CB65592C18D`)

| tried | result |
|---|---|
| untagged | faint, sky-tinted mountains with bright, flat-bottomed snow caps |
| `rtx.ignoreTextures` | no mountains (an earlier test blamed it for missing ground; that was auto-detect) |
| `rtx.hairCardTextures` | solid, fully textured mountains, but the ring stands a short way out and hides trees beyond it |
| `rtx.skyBoxTextures` | mountains gone, flat angular bands in the sky |
| `rtx.skyBoxTextures` + `rtx.skyReprojectToMainCameraSpace` + `rtx.skyReprojectScale` (4, 20) | same; reprojection only works for sky drawn from a separate sky camera |
| Replacement mod scaling the ring's mesh (`mesh_7D697EE4FA2D5372` in the capture) 20x | never applied. Mods do work (a test replaced terrain patches), but the ring's mesh hash in play differs from the capture's; probably the game rewrites it every frame |
| Drawn first in the frame, plus a fog-coloured sky fill (`ringfirst/`, a d3d9 shim) | tan sky with faint mountains, closest to the original so far; ground still too bright. Details in [ringfirst/README.md](ringfirst/README.md) |

## Tools and gotchas

- `rtx.captureHotKey = CTRL, SHIFT, P` captures without the menu; captures need
  `rtx.enableReplacementAssets = False`, and never include draws classified as sky.
- Remix reads `Game/rtx.conf` only at startup. Menu changes are live, but only texture tags reach the log
  (`rtx-remix/logs/remix-dxvk.log`, e.g. `terraintextures - added ... HASH`). "Save" in the menu
  rewrites `Game/rtx.conf` and drops its comments.
- "Reload Enhancements" in the menu reloads mods (`rtx.usd.reloadOnChanged` didn't pick up edits).
- Synthetic key presses (xdotool) reach the game but not Remix: Alt+X and hotkeys need a real keyboard.
- Remix Plus's NUMOS weather presets live in `rtx-remix/weather/*.conf` and only apply with `rtx.skyMode = 1`.
