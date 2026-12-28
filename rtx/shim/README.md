# thshim: terrain fix and live Remix control (experimental)

A small Direct3D 9 shim between d3d8to9 and RTX Remix. Not installed by `install-rtx.sh` yet.

## 1. Terrain without the game's time-of-day lighting

The game colours each terrain patch with per-vertex colours: RGB holds its time-of-day lighting (dark and
bluish at dawn), alpha holds the fade between texture layers (sand, river cobble, snow). It also lights the
terrain with fixed-function lighting. Remix's terrain baker (`rtx.terrainBaker`) draws the layers the way the
game does, so with the baker on the ground came out as dark as the game's clock: dark grey at 6:00, about right
from 7:00. Remix's `rtx.ignoreBakedLightingTextures` and `rtx.ignoreAllVertexColorBakedLighting` didn't change
the bake.

For terrain patches only (289 vertices, 512 triangles, and the lower-detail far patches drawn with the same
textures) the shim turns lighting off and takes texture stage 0's
colour from the texture alone, keeping the alpha. The baker then gets the textures at full brightness with the
fade intact, and Remix does the lighting. Result: bright ground at dawn, with the cobble fading into the sand by
the river. Open: horizontal streaks in the bake a few metres out, and the sand is paler than the original (the
vertex colours also carried a tan tint).

## 2. Live control

The shim listens on `127.0.0.1:47812` (`TH_SHIM_PORT`, 0 turns it off) for one command per line:

| command | |
|---|---|
| `set <rtx.option> <value>` | Remix's `SetConfigVariable`: the user layer, as the Alt+X menu writes. Through the 32-bit bridge it reports success even for unknown keys. |
| `unlit <0\|1>` | terrain fix off or on |
| `status` | frames presented, terrain draws, terrain fix, Remix API state |

Commands run on the game's render thread before Present, so they need the game in front (Remix only draws
then). The Remix API has to be enabled in `.trex/bridge.conf`: `exposeRemixApi = True` (in `rtx/bridge.conf`).

[`../mcp/th_remix_mcp.py`](../mcp/th_remix_mcp.py) is an MCP server in front of it, so an AI agent can change
options, take screenshots of the game, read the texture tags set in the menu, and write the settings that worked
into `Game/rtx.conf`:

```sh
claude mcp add th-remix -- python3 /path/to/rtx/mcp/th_remix_mcp.py "/path/to/Trophy Hunter 2003 RTX"
```

It needs Python 3, and ffmpeg, xdotool and xwininfo for screenshots (X11).

## Build and install

```sh
i686-w64-mingw32-gcc -O2 -shared -o d3dt.dll thshim.c -Wl,--kill-at -static-libgcc -lws2_32
cd "/path/to/Trophy Hunter 2003 RTX"
cp d3d8.dll d3d8.dll.before-thshim
cp /path/to/d3dt.dll .
# d3d8to9 imports Direct3DCreate9 from "d3d9.dll": point it at the shim (same length)
python3 -c "p='d3d8.dll';b=open(p,'rb').read();assert b.count(b'd3d9.dll\0')==1;open(p,'wb').write(b.replace(b'd3d9.dll\0',b'd3dt.dll\0'))"
```

`Game/rtx.conf` for the terrain: `rtx.terrainBaker.enableBaking = True`, `rtx.zUp = False` with
`rtx.leftHandedCoordinateSystem = True` (with `zUp = True` the ground bakes in streaks), the map's terrain
layers in `rtx.terrainTextures`, and `rtx.terrainBaker.cascadeMap.levelResolution = 4096`, `maxLevels = 8`,
`expandLastCascade = True` (see `../TESTED.md`). The shim writes `thshim.log` next to the exe.
`TH_TERRAINUNLIT=0` starts with the terrain fix off.

Trees (FVF 0x252, alpha test plus blending) are drawn as cutouts, blending off with alpha ref 128, and with
colour and alpha from the texture alone. Without that Remix showed the needles half-transparent and the far tree
models black (their vertex colour is 00000000; the game takes the colour from the material). Control port:
`trees <n>`, 0 off, 1 cutout, 2 texture colour, 3 both (default), above 3 the alpha ref (MCP: `remix_trees`).

To find which terrain pass an artefact comes from, the control port takes `tdebug <n>` (MCP:
`remix_terrain_debug`): 1 skips the base passes (two texture sets), 2 the blended layer passes, 4 draws the base
passes without their detail texture; 0 turns it off.

Solid models in the tree format (FVF `0x252` without alpha test or blending: trunks, the rifle, animals) are
darkened by a texture factor, `0x585858`. Their textures are pale and low in contrast and the game darkens them
with its weak lighting (about 0.6 at dawn); in Remix's sunlight the trunks showed pale beige. Remix takes the
factor into the albedo. Control port: `bark <hex>`, 0 off.

Water draws (FVF `XYZ|NORMAL|TEX3`, both passes) are lifted 30 cm through their world transform. The game draws
water without depth writes over a riverbed that in fords and along the banks is a little above the water plane,
and its raster depth test still lets the water cover it; Remix traces the real geometry, so there the bed showed
as dry rock with water only in the dips. Control port: `water <cm>`, 0 off.

With the physical sky (`rtx.skyMode = 1`) the shim steers its sun from the game's: every 30 frames it takes the
strongest directional light and sets `rtx.atmosphere.sunElevation` and `sunRotation`, so the sun rises with the
game clock. It never goes below -4 degrees, where the sky turns black. The daytime sun is kept at least 22 degrees
up (the rest of the arc rescaled, twilight eased up to it): under a lower sun the terrain's large flat triangles
show as hard-edged light and dark patches. `sunmin <deg>` changes the floor, `sunmin 0` follows the game exactly. Control port: `sunfollow <0|1>`,
`sunoffset <deg>` (azimuth correction, 0 matches), `camera` (view direction); `TH_SUNFOLLOW=0` starts with it off
(MCP: `remix_sun`, which can also hold the sun at an elevation to test a time of day).

To remove: restore `d3d8.dll.before-thshim` and delete `d3dt.dll`.
