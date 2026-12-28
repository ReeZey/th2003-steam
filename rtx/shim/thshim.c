/* thshim: d3d9 shim between d3d8to9 and RTX Remix for Trophy Hunter 2003. Experimental; see README.md.
 *
 * 1. Terrain unlit. The game colours its terrain with per-vertex colours that carry its time-of-day lighting
 *    (dark at dawn) in RGB and the fade between texture layers in alpha, and lights it with fixed-function
 *    lighting on top. Remix's terrain baker draws the layers the way the game does, so the bake came out as dark
 *    as the game's clock. For terrain patches only (289 vertices, 512 triangles) this turns lighting off and
 *    takes stage 0's colour from the texture alone, keeping the alpha, so the bake gets the textures at full
 *    brightness with the layer fade intact, and Remix does the lighting.
 *
 * 2. Live control. A TCP port on 127.0.0.1 (default 47812, TH_SHIM_PORT) takes one command per line:
 *      set <rtx.option> <value>   Remix's SetConfigVariable (the user layer, as the Alt+X menu writes)
 *      unlit <0|1>                turn the terrain fix off or on
 *      tdebug <n>                 terrain debugging: 1 skip base passes, 2 skip blended layers, 4 base without detail
 *      trees <n>                  tree fix: 0 off, 1 cutout, 2 texture colour, 3 both (default); >3 sets the alpha ref
 *      water <cm>                 lift the water surface (default 30, 0 off)
 *      bark <hex>                 darken solid models (trunks, rifle, animals) by this RRGGBB factor (585858, 0 off)
 *      sunfollow <0|1>            steer the physical sky's sun from the game's sun (default on)
 *      sunoffset <deg>            turn the followed sun's azimuth; camera: print the view direction
 *      sunmin <deg>               lowest daytime sun (default 22, hides coarse terrain facets); 0 = exact
 *      status                     frames presented, terrain draws, whether the Remix API is up
 *    Commands are applied on the game's render thread, right before Present. Replies: "ok ...", "err ...".
 *    Through the 32-bit bridge SetConfigVariable reports success even for a key that is not an option.
 *    rtx/mcp/th_remix_mcp.py puts an MCP server in front of it.
 *
 * Install: d3d8.dll (d3d8to9) imports Direct3DCreate9 from "d3d9.dll"; patch that name to "d3dt.dll" and put
 * this as d3dt.dll next to TH2003.exe. It loads the real d3d9.dll (Remix) from the same folder.
 * TH_TERRAINUNLIT=0 starts with the terrain fix off, TH_SUNFOLLOW=0 without sun follow. TH_SHIM_PORT=0 turns the control port off.
 * Writes thshim.log next to the exe.
 *
 * Build: i686-w64-mingw32-gcc -O2 -shared -o d3dt.dll thshim.c -Wl,--kill-at -static-libgcc -lws2_32
 */
#define COBJMACROS
#define CINTERFACE
#include <winsock2.h>
#include <windows.h>
#include <d3d9.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

typedef IDirect3D9 *(WINAPI *Create9Fn)(UINT);
typedef HRESULT(STDMETHODCALLTYPE *CreateDeviceFn)(IDirect3D9 *, UINT, D3DDEVTYPE, HWND, DWORD,
                                                   D3DPRESENT_PARAMETERS *, IDirect3DDevice9 **);
typedef HRESULT(STDMETHODCALLTYPE *DIPFn)(IDirect3DDevice9 *, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE *PresentFn)(IDirect3DDevice9 *, const RECT *, const RECT *, HWND, const RGNDATA *);

/* Remix API (Remix Plus public/include/remix/remix_c.h, 1.x line): the parts used here. Asking for 1.0.0 gets
 * the 1.0 table on every 1.x runtime; SetConfigVariable is slot 12 of it. */
typedef struct {
    uint32_t sType; /* REMIXAPI_STRUCT_TYPE_INITIALIZE_LIBRARY_INFO = 1 */
    void *pNext;
    uint64_t version;
} RemixInitInfo;
typedef int(__stdcall *RemixSetConfigFn)(const char *key, const char *value);
typedef int(__stdcall *RemixInitFn)(const RemixInitInfo *info, void **outInterface);
#define REMIX_IFACE_SLOTS 64 /* the 1.0 table has 41; room to spare */
#define REMIX_SLOT_SETCONFIG 12

static CreateDeviceFn realCreateDevice;
static DIPFn realDIP;
static PresentFn realPresent;
static HMODULE remixDll;
static RemixSetConfigFn remixSetConfig;
static int remixState; /* 0 not tried, 1 up, -1 failed */
static volatile LONG unlit = 1;
/* debug bits (command "tdebug <n>"): 1 skip base passes (FVF with 2 texcoord sets), 2 skip blended layer passes,
 * 4 base passes without their stage 1 detail texture */
static volatile LONG tdebug;
static volatile LONG frames, terrainDraws;
static FILE *logf;
static int logged;

static void logmsg(const char *fmt, ...)
{
    if (!logf) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(logf, fmt, ap);
    va_end(ap);
    fflush(logf);
}

static void patch(void **slot, void *fn, void **orig)
{
    DWORD old;
    if (*slot == fn) return;
    if (!*orig) *orig = *slot;
    VirtualProtect(slot, sizeof(void *), PAGE_EXECUTE_READWRITE, &old);
    *slot = fn;
    VirtualProtect(slot, sizeof(void *), old, &old);
}

static FARPROC proc(HMODULE m, const char *name) { return m ? GetProcAddress(m, name) : NULL; }

#define SLOT(obj, Vtbl, m) ((void **)(obj)->lpVtbl + offsetof(Vtbl, m) / sizeof(void *))

/* ---- terrain ---------------------------------------------------------------------------------------------- */

/* A full terrain patch is 289 vertices and 512 triangles. Far patches are drawn at lower detail (25/32, 81/114,
 * 9/8, ...) with seam strips, all with the same textures, so the textures of full patches are learned and any
 * triangle list drawn with one of them counts as terrain too. Without that, far hills kept the game's
 * time-of-day lighting and the terrain baker baked them dark. */
static void *terrainTex[32];
static int nTerrainTex;

static int isTerrain(IDirect3DDevice9 *d, D3DPRIMITIVETYPE t, UINT num, UINT prims)
{
    if (t != D3DPT_TRIANGLELIST) return 0;
    IDirect3DBaseTexture9 *bt = NULL;
    IDirect3DDevice9_GetTexture(d, 0, &bt);
    if (!bt) return 0;
    IDirect3DBaseTexture9_Release(bt); /* only the pointer is compared */
    int known = 0;
    for (int i = 0; i < nTerrainTex; i++)
        if (terrainTex[i] == bt) known = 1;
    if (num == 289 && prims == 512) {
        if (!known) {
            if (nTerrainTex == 32) memmove(terrainTex, terrainTex + 1, 31 * sizeof *terrainTex), nTerrainTex--;
            terrainTex[nTerrainTex++] = bt;
        }
        return 1;
    }
    return known;
}

/* the first few terrain draws' states, to see how the layers are blended */
static void logStates(IDirect3DDevice9 *d)
{
    DWORD fvf = 0, v[5];
    IDirect3DDevice9_GetFVF(d, &fvf);
    IDirect3DDevice9_GetRenderState(d, D3DRS_LIGHTING, &v[0]);
    IDirect3DDevice9_GetRenderState(d, D3DRS_DIFFUSEMATERIALSOURCE, &v[1]);
    IDirect3DDevice9_GetRenderState(d, D3DRS_ALPHABLENDENABLE, &v[2]);
    IDirect3DDevice9_GetRenderState(d, D3DRS_SRCBLEND, &v[3]);
    IDirect3DDevice9_GetRenderState(d, D3DRS_DESTBLEND, &v[4]);
    logmsg("terrain draw %d: fvf %08lx lighting %lu diffusesrc %lu blend %lu %lu/%lu\n", logged, fvf, v[0], v[1], v[2],
           v[3], v[4]);
    for (DWORD s = 0; s < 3; s++) {
        DWORD co, c1, c2, ao, a1, a2;
        IDirect3DDevice9_GetTextureStageState(d, s, D3DTSS_COLOROP, &co);
        IDirect3DDevice9_GetTextureStageState(d, s, D3DTSS_COLORARG1, &c1);
        IDirect3DDevice9_GetTextureStageState(d, s, D3DTSS_COLORARG2, &c2);
        IDirect3DDevice9_GetTextureStageState(d, s, D3DTSS_ALPHAOP, &ao);
        IDirect3DDevice9_GetTextureStageState(d, s, D3DTSS_ALPHAARG1, &a1);
        IDirect3DDevice9_GetTextureStageState(d, s, D3DTSS_ALPHAARG2, &a2);
        logmsg("  stage %lu: color op %lu (%lx,%lx) alpha op %lu (%lx,%lx)\n", s, co, c1, c2, ao, a1, a2);
        if (co == D3DTOP_DISABLE) break;
    }
}

/* Trees: FVF XYZ|NORMAL|DIFFUSE|TEX2, alpha test at ref 1 plus alpha blending, stage 0 texture * diffuse with the
 * diffuse colour from the material. Remix renders the blend as half-transparent needles, and reads "diffuse" as
 * the vertex colour, which the far tree models leave at 00000000: they came out black. Bit 1 draws them as
 * cutouts (blending off, alpha ref 128), bit 2 takes colour and alpha from the texture alone. */
static volatile LONG treeFix = 3; /* 1 cutout, 2 texture colour; "trees <n>": 0..3 sets these, >3 the alpha ref */
static volatile LONG treeRef = 128;
static int isTree(IDirect3DDevice9 *d)
{
    DWORD fvf = 0, at = 0, ab = 0;
    IDirect3DDevice9_GetFVF(d, &fvf);
    if (fvf != (D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_DIFFUSE | D3DFVF_TEX2)) return 0;
    IDirect3DDevice9_GetRenderState(d, D3DRS_ALPHATESTENABLE, &at);
    IDirect3DDevice9_GetRenderState(d, D3DRS_ALPHABLENDENABLE, &ab);
    return at && ab;
}
/* Water (FVF XYZ|NORMAL|TEX3, both passes) is lifted by waterLift centimetres. The game draws it without depth
 * writes over a riverbed that in fords and along banks is a little above the water plane, and the raster depth
 * test still lets it cover the bed; Remix traces the real geometry, so there the bed showed as dry rock with
 * water only in the dips. "water <cm>", 0 off. */
static volatile LONG waterLift = 30;
static int isWater(IDirect3DDevice9 *d)
{
    DWORD fvf = 0;
    IDirect3DDevice9_GetFVF(d, &fvf);
    return fvf == (D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_TEX3);
}

/* Tree trunks and the other solid models in the tree FVF (rifle, animals; no alpha test or blending): their
 * textures are pale and low in contrast (bark is mid grey), and the game darkens them with its weak lighting,
 * about 0.6 of the texture at dawn. In Remix's sunlight they showed pale beige. Stage 0 is multiplied by
 * barkTint (D3DRS_TEXTUREFACTOR, 0x00RRGGBB), which Remix takes into the albedo. "bark <hex>", 0 off. */
static volatile LONG barkTint = 0x00585858;
static int isBark(IDirect3DDevice9 *d)
{
    DWORD fvf = 0, at = 0, ab = 0;
    IDirect3DDevice9_GetFVF(d, &fvf);
    if (fvf != (D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_DIFFUSE | D3DFVF_TEX2)) return 0;
    IDirect3DDevice9_GetRenderState(d, D3DRS_ALPHATESTENABLE, &at);
    IDirect3DDevice9_GetRenderState(d, D3DRS_ALPHABLENDENABLE, &ab);
    return !at && !ab;
}

static HRESULT STDMETHODCALLTYPE hkDIP(IDirect3DDevice9 *d, D3DPRIMITIVETYPE t, INT base, UINT minIdx, UINT num,
                                       UINT start, UINT prims)
{
    if (waterLift && isWater(d)) {
        D3DMATRIX w, lifted;
        IDirect3DDevice9_GetTransform(d, D3DTS_WORLD, &w);
        lifted = w;
        lifted._42 += (float)waterLift / 100.0f * w._44; /* world units are metres, Y is up: the translation row */
        IDirect3DDevice9_SetTransform(d, D3DTS_WORLD, &lifted);
        HRESULT hr = realDIP(d, t, base, minIdx, num, start, prims);
        IDirect3DDevice9_SetTransform(d, D3DTS_WORLD, &w);
        return hr;
    }
    if (barkTint && isBark(d)) {
        DWORD cop, a1, a2, tf;
        IDirect3DDevice9_GetTextureStageState(d, 0, D3DTSS_COLOROP, &cop);
        IDirect3DDevice9_GetTextureStageState(d, 0, D3DTSS_COLORARG1, &a1);
        IDirect3DDevice9_GetTextureStageState(d, 0, D3DTSS_COLORARG2, &a2);
        IDirect3DDevice9_GetRenderState(d, D3DRS_TEXTUREFACTOR, &tf);
        IDirect3DDevice9_SetTextureStageState(d, 0, D3DTSS_COLOROP, D3DTOP_MODULATE);
        IDirect3DDevice9_SetTextureStageState(d, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        IDirect3DDevice9_SetTextureStageState(d, 0, D3DTSS_COLORARG2, D3DTA_TFACTOR);
        IDirect3DDevice9_SetRenderState(d, D3DRS_TEXTUREFACTOR, (DWORD)barkTint);
        HRESULT hr = realDIP(d, t, base, minIdx, num, start, prims);
        IDirect3DDevice9_SetTextureStageState(d, 0, D3DTSS_COLOROP, cop);
        IDirect3DDevice9_SetTextureStageState(d, 0, D3DTSS_COLORARG1, a1);
        IDirect3DDevice9_SetTextureStageState(d, 0, D3DTSS_COLORARG2, a2);
        IDirect3DDevice9_SetRenderState(d, D3DRS_TEXTUREFACTOR, tf);
        return hr;
    }
    if (isTree(d)) {
        if (!treeFix) return realDIP(d, t, base, minIdx, num, start, prims);
        DWORD ref = 0, cop = 0, aop = 0;
        IDirect3DDevice9_GetRenderState(d, D3DRS_ALPHAREF, &ref);
        IDirect3DDevice9_GetTextureStageState(d, 0, D3DTSS_COLOROP, &cop);
        IDirect3DDevice9_GetTextureStageState(d, 0, D3DTSS_ALPHAOP, &aop);
        if (treeFix & 1) {
            IDirect3DDevice9_SetRenderState(d, D3DRS_ALPHABLENDENABLE, FALSE);
            IDirect3DDevice9_SetRenderState(d, D3DRS_ALPHAREF, (DWORD)treeRef);
        }
        if (treeFix & 2) { /* the game's colour comes from the material; Remix would multiply by the vertex colour */
            IDirect3DDevice9_SetTextureStageState(d, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
            IDirect3DDevice9_SetTextureStageState(d, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        }
        HRESULT hr = realDIP(d, t, base, minIdx, num, start, prims);
        IDirect3DDevice9_SetTextureStageState(d, 0, D3DTSS_COLOROP, cop);
        IDirect3DDevice9_SetTextureStageState(d, 0, D3DTSS_ALPHAOP, aop);
        IDirect3DDevice9_SetRenderState(d, D3DRS_ALPHAREF, ref);
        IDirect3DDevice9_SetRenderState(d, D3DRS_ALPHABLENDENABLE, TRUE);
        return hr;
    }
    if (!isTerrain(d, t, num, prims)) return realDIP(d, t, base, minIdx, num, start, prims);
    if (logged < 6) logStates(d), logged++;
    InterlockedIncrement(&terrainDraws);
    if (tdebug) {
        DWORD fvf = 0;
        IDirect3DDevice9_GetFVF(d, &fvf);
        int isBase = (fvf & D3DFVF_TEXCOUNT_MASK) >= D3DFVF_TEX2;
        if ((tdebug & 1) && isBase) return D3D_OK;
        if ((tdebug & 2) && !isBase) return D3D_OK;
        if ((tdebug & 4) && isBase) {
            DWORD op1 = 0;
            IDirect3DDevice9_GetTextureStageState(d, 1, D3DTSS_COLOROP, &op1);
            IDirect3DDevice9_SetTextureStageState(d, 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
            LONG saved = tdebug;
            tdebug = 0;
            HRESULT hr = hkDIP(d, t, base, minIdx, num, start, prims);
            tdebug = saved;
            InterlockedDecrement(&terrainDraws);
            IDirect3DDevice9_SetTextureStageState(d, 1, D3DTSS_COLOROP, op1);
            return hr;
        }
    }
    if (!unlit) return realDIP(d, t, base, minIdx, num, start, prims);
    /* stage 0 is texture * vertex colour: take the colour from the texture alone, keep the alpha (the fade) */
    DWORD lighting = FALSE, cop = 0, c1 = 0, c2 = 0;
    IDirect3DDevice9_GetRenderState(d, D3DRS_LIGHTING, &lighting);
    IDirect3DDevice9_GetTextureStageState(d, 0, D3DTSS_COLOROP, &cop);
    IDirect3DDevice9_GetTextureStageState(d, 0, D3DTSS_COLORARG1, &c1);
    IDirect3DDevice9_GetTextureStageState(d, 0, D3DTSS_COLORARG2, &c2);
    int texDiffuse = (cop == D3DTOP_MODULATE || cop == D3DTOP_MODULATE2X) &&
                     (c1 & D3DTA_SELECTMASK) == D3DTA_TEXTURE && (c2 & D3DTA_SELECTMASK) == D3DTA_DIFFUSE;
    if (lighting) IDirect3DDevice9_SetRenderState(d, D3DRS_LIGHTING, FALSE);
    if (texDiffuse) IDirect3DDevice9_SetTextureStageState(d, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    HRESULT hr = realDIP(d, t, base, minIdx, num, start, prims);
    if (texDiffuse) IDirect3DDevice9_SetTextureStageState(d, 0, D3DTSS_COLOROP, cop);
    if (lighting) IDirect3DDevice9_SetRenderState(d, D3DRS_LIGHTING, TRUE);
    return hr;
}

/* ---- Remix API ---------------------------------------------------------------------------------------------- */

static void remixInit(void)
{
    if (remixState) return;
    remixState = -1;
    RemixInitFn init = (RemixInitFn)(void *)proc(remixDll, "remixapi_InitializeLibrary");
    if (!init) { logmsg("remix api: no remixapi_InitializeLibrary\n"); return; }
    static void *iface[REMIX_IFACE_SLOTS];
    RemixInitInfo info = { 1, NULL, ((uint64_t)1 << 48) }; /* version 1.0.0 */
    int rc = init(&info, iface);
    if (rc != 0 || !iface[REMIX_SLOT_SETCONFIG]) { logmsg("remix api: init failed (%d)\n", rc); return; }
    remixSetConfig = (RemixSetConfigFn)iface[REMIX_SLOT_SETCONFIG];
    remixState = 1;
    logmsg("remix api: up\n");
}

/* ---- control port ------------------------------------------------------------------------------------------- */

/* One command at a time: the socket thread posts it and waits; the render thread runs it before Present. */
static CRITICAL_SECTION cmdLock;
static HANDLE cmdDone;
static char cmdLine[2048], cmdReply[256];
static volatile LONG cmdPending;

/* Sun follow: the physical sky's sun (rtx.atmosphere.sunElevation / sunRotation) is steered from the game's
 * own sun, the strongest directional light, so it moves with the game's clock. "sunfollow <0|1>",
 * TH_SUNFOLLOW=0 at start; "sunoffset <deg>" turns the azimuth (0 matches: checked against the camera and the
 * shadows). The game's sun rises from about 10 degrees at the dawn start. "camera" prints the view direction. */
static volatile LONG sunFollow = 1;
static volatile LONG sunOffset;
static volatile LONG sunMin = 22; /* lowest daytime sun, degrees; "sunmin <deg>", 0 follows the game exactly */
static float lastElev = 1000, lastAz = 1000;
static D3DMATRIX lastView;
static void followSun(IDirect3DDevice9 *d)
{
    IDirect3DDevice9_GetTransform(d, D3DTS_VIEW, &lastView);
    int best = -1;
    float bestI = -1;
    D3DLIGHT9 sun;
    for (int i = 0; i < 4; i++) {
        D3DLIGHT9 l;
        if (FAILED(IDirect3DDevice9_GetLight(d, i, &l)) || l.Type != D3DLIGHT_DIRECTIONAL) continue;
        float in = l.Diffuse.r + l.Diffuse.g + l.Diffuse.b;
        if (in > bestI) best = i, bestI = in, sun = l;
    }
    if (best < 0) return;
    float x = -sun.Direction.x, y = -sun.Direction.y, z = -sun.Direction.z; /* towards the sun */
    float len = __builtin_sqrtf(x * x + y * y + z * z);
    if (len < 1e-4f) return;
    float elev = __builtin_asinf(y / len) * 57.29578f;
    if (elev < -4) elev = -4; /* below that the physical sky goes black; keep a playable twilight */
    /* The terrain is coarse, flat-faced triangles: under a low sun every facet tilted away from it loses its
     * direct light, which shows as hard-edged patches on the snow. Lift the daytime sun to at least sunMin
     * degrees, scaling the rest of the arc, and ease twilight (-4..0) up to it so there is no jump. */
    if (sunMin > 0) {
        float m = (float)sunMin;
        elev = elev >= 0 ? m + elev * (90 - m) / 90 : -4 + (elev + 4) * (m + 4) / 4;
    }
    float az = __builtin_atan2f(x, z) * 57.29578f + (float)sunOffset;
    while (az < 0) az += 360;
    while (az >= 360) az -= 360;
    float daz = az - lastAz;
    if (daz < 0) daz = -daz;
    if (elev - lastElev < 0.2f && lastElev - elev < 0.2f && daz < 0.5f) return;
    remixInit();
    if (!remixSetConfig) return;
    char v[32];
    snprintf(v, sizeof v, "%.2f", elev);
    remixSetConfig("rtx.atmosphere.sunElevation", v);
    snprintf(v, sizeof v, "%.2f", az);
    remixSetConfig("rtx.atmosphere.sunRotation", v);
    if (lastElev > 999 || (int)(elev * 2) != (int)(lastElev * 2))
        logmsg("sun: light %d dir %.2f %.2f %.2f -> elevation %.1f rotation %.1f\n", best, sun.Direction.x, sun.Direction.y,
               sun.Direction.z, elev, az);
    lastElev = elev, lastAz = az;
}

static void runCommand(void)
{
    char *line = cmdLine, *arg;
    while (*line == ' ') line++;
    if (!strncmp(line, "set ", 4)) {
        char *key = line + 4;
        while (*key == ' ') key++;
        arg = strchr(key, ' ');
        if (!arg) { snprintf(cmdReply, sizeof cmdReply, "err usage: set <rtx.option> <value>"); return; }
        *arg++ = 0;
        while (*arg == ' ') arg++;
        remixInit();
        if (!remixSetConfig) { snprintf(cmdReply, sizeof cmdReply, "err remix api not available"); return; }
        int rc = remixSetConfig(key, arg);
        logmsg("set %s = %s -> %d\n", key, arg, rc);
        if (rc == 0) snprintf(cmdReply, sizeof cmdReply, "ok %s = %s", key, arg);
        else snprintf(cmdReply, sizeof cmdReply, "err remix returned %d for %s", rc, key);
    } else if (!strncmp(line, "unlit ", 6)) {
        InterlockedExchange(&unlit, atoi(line + 6) != 0);
        logmsg("terrain unlit %ld\n", unlit);
        snprintf(cmdReply, sizeof cmdReply, "ok terrain unlit %ld", unlit);
    } else if (!strncmp(line, "tdebug ", 7)) {
        InterlockedExchange(&tdebug, atoi(line + 7));
        logmsg("terrain debug %ld\n", tdebug);
        snprintf(cmdReply, sizeof cmdReply, "ok terrain debug %ld (1 skip base, 2 skip layers, 4 base without detail)", tdebug);
    } else if (!strncmp(line, "trees ", 6)) {
        int v = atoi(line + 6);
        if (v > 3) InterlockedExchange(&treeRef, v);
        else InterlockedExchange(&treeFix, v);
        snprintf(cmdReply, sizeof cmdReply, "ok trees fix %ld ref %ld", treeFix, treeRef);
    } else if (!strncmp(line, "sunfollow ", 10)) {
        InterlockedExchange(&sunFollow, atoi(line + 10) != 0);
        lastElev = lastAz = 1000;
        snprintf(cmdReply, sizeof cmdReply, "ok sun follow %ld offset %ld", sunFollow, sunOffset);
    } else if (!strncmp(line, "sunmin ", 7)) {
        InterlockedExchange(&sunMin, atoi(line + 7));
        lastElev = lastAz = 1000;
        snprintf(cmdReply, sizeof cmdReply, "ok lowest daytime sun %ld degrees", sunMin);
    } else if (!strncmp(line, "sunoffset ", 10)) {
        InterlockedExchange(&sunOffset, atoi(line + 10));
        lastElev = lastAz = 1000;
        snprintf(cmdReply, sizeof cmdReply, "ok sun follow %ld offset %ld", sunFollow, sunOffset);
    } else if (!strcmp(line, "camera")) {
        D3DMATRIX v = lastView;
        snprintf(cmdReply, sizeof cmdReply, "ok camera forward %.2f %.2f %.2f right %.2f %.2f %.2f", v._13, v._23, v._33, v._11, v._21, v._31);
    } else if (!strncmp(line, "bark ", 5)) {
        InterlockedExchange(&barkTint, (LONG)strtoul(line + 5, NULL, 16));
        snprintf(cmdReply, sizeof cmdReply, "ok bark tint %06lx", barkTint);
    } else if (!strncmp(line, "water ", 6)) {
        InterlockedExchange(&waterLift, atoi(line + 6));
        snprintf(cmdReply, sizeof cmdReply, "ok water lifted %ld cm", waterLift);
    } else if (!strcmp(line, "status")) {
        remixInit();
        snprintf(cmdReply, sizeof cmdReply, "ok frames %ld terrain_draws %ld unlit %ld remix_api %s", frames,
                 terrainDraws, unlit, remixState == 1 ? "up" : "down");
    } else {
        snprintf(cmdReply, sizeof cmdReply, "err unknown command (set, unlit, tdebug, trees, status)");
    }
}

static HRESULT STDMETHODCALLTYPE hkPresent(IDirect3DDevice9 *d, const RECT *a, const RECT *b, HWND w, const RGNDATA *r)
{
    InterlockedIncrement(&frames);
    if (sunFollow && frames % 30 == 0) followSun(d);
    if (cmdPending) {
        EnterCriticalSection(&cmdLock);
        if (cmdPending) {
            runCommand();
            cmdPending = 0;
            SetEvent(cmdDone);
        }
        LeaveCriticalSection(&cmdLock);
    }
    return realPresent(d, a, b, w, r);
}

static void sendLine(SOCKET c, const char *s)
{
    send(c, s, (int)strlen(s), 0);
    send(c, "\n", 1, 0);
}

static DWORD WINAPI serverThread(LPVOID param)
{
    int port = (int)(INT_PTR)param;
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) { logmsg("control: WSAStartup failed\n"); return 1; }
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); /* this machine only */
    if (s == INVALID_SOCKET || bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 2)) {
        logmsg("control: can't listen on 127.0.0.1:%d (%d)\n", port, WSAGetLastError());
        return 1;
    }
    logmsg("control: listening on 127.0.0.1:%d\n", port);
    for (;;) {
        SOCKET c = accept(s, NULL, NULL);
        if (c == INVALID_SOCKET) continue;
        char buf[2048];
        int len = 0, n;
        while ((n = recv(c, buf + len, (int)sizeof buf - 1 - len, 0)) > 0) {
            len += n;
            buf[len] = 0;
            char *nl;
            while ((nl = strchr(buf, '\n'))) {
                *nl = 0;
                if (nl > buf && nl[-1] == '\r') nl[-1] = 0;
                if (buf[0]) {
                    EnterCriticalSection(&cmdLock);
                    int busy = cmdPending;
                    if (!busy) {
                        snprintf(cmdLine, sizeof cmdLine, "%s", buf);
                        ResetEvent(cmdDone);
                        cmdPending = 1;
                    }
                    LeaveCriticalSection(&cmdLock);
                    if (busy) sendLine(c, "err an earlier command is still waiting for a frame");
                    else if (WaitForSingleObject(cmdDone, 3000) == WAIT_OBJECT_0) sendLine(c, cmdReply);
                    else sendLine(c, "queued: no frame in 3 s (is the game window in front?); it runs on the next frame");
                }
                len -= (int)(nl + 1 - buf);
                memmove(buf, nl + 1, (size_t)len + 1);
            }
            if (len >= (int)sizeof buf - 1) len = 0; /* overlong line: drop it */
        }
        closesocket(c);
    }
}

/* ---- setup -------------------------------------------------------------------------------------------------- */

static HRESULT STDMETHODCALLTYPE hkCreateDevice(IDirect3D9 *self, UINT ad, D3DDEVTYPE type, HWND w, DWORD flags,
                                                D3DPRESENT_PARAMETERS *pp, IDirect3DDevice9 **out)
{
    HRESULT hr = realCreateDevice(self, ad, type, w, flags, pp, out);
    if (SUCCEEDED(hr) && out && *out) {
        patch(SLOT(*out, IDirect3DDevice9Vtbl, DrawIndexedPrimitive), (void *)hkDIP, (void **)&realDIP);
        patch(SLOT(*out, IDirect3DDevice9Vtbl, Present), (void *)hkPresent, (void **)&realPresent);
        logmsg("device hooked (terrain unlit %ld)\n", unlit);
    }
    return hr;
}

__declspec(dllexport) IDirect3D9 *WINAPI Direct3DCreate9(UINT sdk)
{
    static int started;
    char path[MAX_PATH], lp[MAX_PATH + 16], *slash;
    const char *sf = getenv("TH_SUNFOLLOW");
    if (sf && *sf == '0') sunFollow = 0;
    const char *env = getenv("TH_TERRAINUNLIT");
    if (env && env[0] == '0') unlit = 0;

    /* the real d3d9.dll (Remix) sits next to this DLL */
    HMODULE self = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)Direct3DCreate9, &self);
    GetModuleFileNameA(self, path, sizeof path);
    if ((slash = strrchr(path, '\\'))) slash[1] = 0;
    if (!logf) {
        snprintf(lp, sizeof lp, "%sthshim.log", path);
        logf = fopen(lp, "w");
    }
    strncat(path, "d3d9.dll", sizeof path - strlen(path) - 1);
    remixDll = LoadLibraryA(path);
    if (!remixDll) remixDll = LoadLibraryA("d3d9.dll");
    Create9Fn create = (Create9Fn)(void *)proc(remixDll, "Direct3DCreate9");
    logmsg("loaded %s: %p\n", path, (void *)remixDll);
    if (!create) return NULL;

    if (!started) {
        started = 1;
        int port = 47812;
        env = getenv("TH_SHIM_PORT");
        if (env) port = atoi(env);
        InitializeCriticalSection(&cmdLock);
        cmdDone = CreateEventA(NULL, TRUE, FALSE, NULL);
        if (port > 0) CloseHandle(CreateThread(NULL, 0, serverThread, (LPVOID)(INT_PTR)port, 0, NULL));
    }

    IDirect3D9 *d3d = create(sdk);
    if (d3d) patch(SLOT(d3d, IDirect3D9Vtbl, CreateDevice), (void *)hkCreateDevice, (void **)&realCreateDevice);
    return d3d;
}
