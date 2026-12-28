# ringfirst (experimental)

A small Direct3D 9 shim between d3d8to9 and RTX Remix. It moves the game's distant mountain ring to the
start of the frame and fills the sky with the game's time-of-day fog colour, so Remix takes both as sky:
a tan dawn sky with faint mountain silhouettes, like the game without Remix.

**Not installed by `install-rtx.sh`.** The ground still looks wrong with it (see below), and on the
default `rtx.conf` (sky auto-detect) the sky fill shows up as a wall around the player.

## What it does

The game has no sky: it clears the screen to its fog colour. The mountains are a 66-vertex ring centred on
the camera, drawn after the first terrain patches (`DrawIndexedPrimitive`, 66 vertices, 64 triangles;
terrain patches are 289 vertices, 512 triangles). The shim:

1. skips the ring's draw and captures its state in a state block;
2. right before the first terrain patch of the next frame, draws the ring's geometry stretched 40x
   vertically and filled with the last clear colour, then the ring itself.

The one-frame delay doesn't show: the ring follows the camera.

## Build and install

```sh
i686-w64-mingw32-gcc -O2 -shared -o d3dr.dll ringfirst.c -Wl,--kill-at -static-libgcc
cd "/path/to/Trophy Hunter 2003 RTX"
cp d3d8.dll d3d8.dll.before-ringfirst
cp /path/to/d3dr.dll .
# d3d8to9 imports Direct3DCreate9 from "d3d9.dll": point it at the shim (same length)
python3 -c "p='d3d8.dll';b=open(p,'rb').read();assert b.count(b'd3d9.dll\0')==1;open(p,'wb').write(b.replace(b'd3d9.dll\0',b'd3dr.dll\0'))"
```

`Game/rtx.conf` additions:

```
rtx.skyAutoDetect = 0
rtx.skyDrawcallIdThreshold = 2
rtx.tonemap.exposureBias = -1.2
rtx.skyBrightness = 2
```

Without the exposure and sky brightness settings the fill is washed out to near white.
The shim writes `ringfirst.log` next to the exe. Environment: `TH_RINGFIRST=0` (pass through),
`TH_RINGFIRST=hide` (drop the ring), `TH_SKYFILL=0` (no fill), `TH_SKYFILL_SCALE` (stretch, default 40).

To remove: restore `d3d8.dll.before-ringfirst` and delete `d3dr.dll`.

## Results

Compared against a 360 of the game without Remix (Southern Alberta, 6:00, Quick Hunt):

| test | result |
|---|---|
| ring first, `rtx.skyAutoDetect = 1`, no fill | nearly identical to no shim: faint mountains, pale grey-white sky |
| fill as a `DrawPrimitiveUP` box around the camera | box became world geometry: black sky, scene dark |
| fill as the stretched ring, sky auto-detect | the cylinder became a brown wall around the player |
| fill + ring, `skyDrawcallIdThreshold = 2` | sky slightly warmer, still near white |
| + `exposureBias = -1.2`, `skyBrightness = 2` | tan sky (190,183,155; game: 242,229,189), faint mountains |

Still wrong with the best settings:

- the ground is bright snow; the game's is dark grey-green (game ~80, Remix ~170);
- a translucent bluish copy of the ring shows over nearby hills in some directions;
- tested at dawn on one map only.
