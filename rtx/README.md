# RTX Remix for Trophy Hunter 2003 (experimental)

Path tracing for Trophy Hunter 2003 v1.1 with [Remix Plus](https://github.com/RemixPlus/remix-plus),
a community fork of NVIDIA RTX Remix, on **Linux/Proton**. Tested with Remix Plus 2.2.1 (x86),
d3d8to9 1.17.0, Proton 11.0, an RTX 3070 and NVIDIA 620 drivers, on X11 (XFCE).

The game fits Remix well: it's a 32-bit Direct3D 8 game with a fixed-function renderer and
hardware T&L, so the 3D world reaches Remix intact. Terrain, buildings, trees, the rifle and the HUD all
render; the sky lights the scene; 135-200 fps on Remix's Low preset.

## Install

Use a **copy** of your patched game folder; the installer replaces `d3d8.dll`, adds Remix next to
`TH2003.exe` and patches `Aspen.dll` (with backups).

1. Download `Remix_Plus_v2.2.1_for_x86_games.zip` from the Remix Plus releases page. Use the
   **x86** build: the game is 32-bit.
2. ```sh
   cp -a "/path/to/Trophy Hunter 2003" "/path/to/Trophy Hunter 2003 RTX"
   rtx/install-rtx.sh "/path/to/Trophy Hunter 2003 RTX" ~/Downloads/Remix_Plus_v2.2.1_for_x86_games.zip
   ```
3. Start Steam, then `"/path/to/Trophy Hunter 2003 RTX/play-proton.sh"`. The first start compiles
   shaders for a few minutes. **Alt+X** opens the Remix menu.

The installer downloads [d3d8to9](https://github.com/crosire/d3d8to9) itself and checks its sha256.

## What the setup changes, and why

| problem | fix | where |
|---|---|---|
| Remix only hooks Direct3D 9 | crosire's d3d8to9 as `d3d8.dll`, loaded natively | installer, `play-proton.sh` |
| Menus and HUD missing: they're drawn with pre-transformed (screen-space) vertices, which Remix skips | `rtx.preTransformedVerticesIsUI = True` | `rtx.conf` |
| Remix finds no config | it reads `rtx.conf`/`dxvk.conf` from `Game/`, the game's working folder, not next to the exe | installer |
| Far mountains and clouds cut through the scene, black sky | `rtx.skyAutoDetect = 1` | `rtx.conf` |
| Mouse feels laggy, system pointer visible and drifting | Under Wine, Remix's renderer (`NvRemixBridge.exe`) puts its own fullscreen window over the game's, so mouse events land there. `th-cursor-lock -R` gives that window an empty X input shape so the mouse reaches the game, and `-H` hides the X pointer while the game has focus | `tools/th-cursor-lock.c` |
| Remix menu (Alt+X) doesn't react to the mouse: it's drawn in the same window `-R` made click-through | `th-cursor-lock` watches Alt+X (XInput2 raw key events, so the key still reaches Remix) and gives that window the mouse, and the pointer, while the menu is open | `tools/th-cursor-lock.c` |
| Mouse movement lost, low sensitivity | the engine's DirectInput mouse buffer holds 16 events, read once a frame; it overflows at Remix frame rates. Patched to 1024 events and drained every frame | `patch-aspen-mouse.py` |
| Frame stalls (~50 ms) on fast movement | Remix's own vsync (FIFO) stalls under Proton/X11. `rtx.enableVsync = 0`, `d3d9.presentInterval = 0`, `d3d9.maxFrameLatency = 1` | `rtx.conf`, `dxvk.conf` |
| Engine shadow maps / reflections render to textures Remix can't use | `-NoShadows`, `-NoReflections` | `Game/Aspen.cfg` |
| Crash at start, `xf86vm_free_modes: Assertion ... failed`: Remix switches the display to the game's resolution, and Wine crashes when the monitor doesn't offer it (1920x1080 on a 1920x1200 laptop panel) | `-Res` set to the monitor's current resolution (from `xrandr`; `TH_RES=WxH` or `TH_RES=keep` overrides) | installer, `Game/Aspen.cfg` |
| Texture tags differ between installs: Remix hashes texture data, which the detail settings change | full texture detail, as `install.sh --max-detail` | installer, `Game/Aspen.cfg` |

`play-proton.sh` switches all of this on when it finds `d3d9.dll` and `.trex/` next to the exe.

## Known issues / to do

[shim/](shim/README.md) is an experimental d3d9 shim that fixes the dark terrain bake and lets an AI agent
change Remix options live through an MCP server ([mcp/](mcp/th_remix_mcp.py)).

[TESTED.md](TESTED.md) has what was tried for the sky, terrain, grass and mountain panorama, with the
texture hashes and results. In short: the tuned result still looked worse than the game without Remix.

- **Sky and shadows:** the game draws no sky (it clears to its fog colour), and its sky light lit
  everything evenly, without shadows. The physical sky (`rtx.skyMode = 1`, settings in TESTED.md) gives
  a real sun, long tree shadows and a warm haze. The shim steers that sun from the game's own sun, so it
  rises and sets with the game clock (`sunfollow`, MCP `remix_sun`), but never lower than 22 degrees by day
  (`sunmin`): a lower sun shows the terrain's flat triangles as patches. Terrain needs
  `rtx.smoothNormalsTextures`, or a low sun stripes the slopes.
- **Terrain seams:** each terrain patch blends several textures (ice, gravel, snow) in the original;
  Remix keeps one layer, so patches end in hard straight edges. Remix Plus's terrain baker
  (`rtx.terrainBaker`) merges them; settings and hashes in TESTED.md.
- **Flat-looking ground:** baked lightmaps are probably picked as the albedo. Tag them as
  *Lightmap* textures in the Remix menu.
- **Water:** handled by the material mod in `mods/th2003-water` (installed into `rtx-remix/mods/`) with the
  water tags in `rtx.conf`. The game's water is a blue-grey texture plus a sphere-map reflection layer;
  the reflection layer is ignored, and the texture gets Remix translucent water with a blue-grey diffuse
  layer and IOR 1.8: dark like the original looking down, a mirror at shallow angles. The diffuse texture
  is generated (`mods/make-water-texture.py`), not taken from the game. The shim lifts the water 30 cm:
  in fords and along banks the riverbed is a little above the water plane, which the game's raster depth
  test hides but the path tracer showed as dry rock.
- **Short view distance / pop-in:** the game's distance fog hid far low-detail terrain. Try
  `rtx.volumetrics.enableFogRemap`, `enableFogMaxDistanceRemap` and `enableFogColorRemap`.
- **Switching away from the game** can leave the screen black (Remix's swapchain keeps coming back
  out of date). Restart the game if that happens.
- Some particles and billboards use primitive layouts Remix ignores.
- Texture tags are saved by the Remix menu into `Game/rtx.conf`; collect them back into `rtx/rtx.conf`.
