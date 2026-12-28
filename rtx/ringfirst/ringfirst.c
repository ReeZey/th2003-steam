/* ringfirst: d3d9 shim between d3d8to9 and RTX Remix for Trophy Hunter 2003. Experimental; see README.md.
 *
 * The game draws its distant mountain panorama (a 66-vertex ring centred on the camera, material alpha 0.2)
 * after the first terrain patches, and it has no sky: it clears the screen to its time-of-day fog colour,
 * which Remix ignores. This shim skips the ring where the game draws it and, right before the first terrain
 * patch of the next frame, draws (from last frame's state, captured in a state block):
 *   1. the ring's geometry stretched into a tall cylinder, filled with the clear colour (sky fill), then
 *   2. the ring itself.
 * With rtx.skyAutoDetect = 0 and rtx.skyDrawcallIdThreshold = 2, Remix takes those two draws as sky.
 *
 * Install: d3d8.dll (d3d8to9) imports Direct3DCreate9 from "d3d9.dll"; patch that name to "d3dr.dll" and put
 * this as d3dr.dll next to TH2003.exe. It loads the real d3d9.dll (Remix) from the same folder.
 * TH_RINGFIRST=0 passes everything through; TH_RINGFIRST=hide drops the ring. TH_SKYFILL=0 skips the fill.
 *
 * Build: i686-w64-mingw32-gcc -O2 -shared -o d3dr.dll ringfirst.c -Wl,--kill-at -static-libgcc
 */
#define COBJMACROS
#define CINTERFACE
#include <windows.h>
#include <d3d9.h>
#include <stddef.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>

typedef IDirect3D9 *(WINAPI *Create9Fn)(UINT);
typedef HRESULT(STDMETHODCALLTYPE *CreateDeviceFn)(IDirect3D9 *, UINT, D3DDEVTYPE, HWND, DWORD,
                                                   D3DPRESENT_PARAMETERS *, IDirect3DDevice9 **);
typedef HRESULT(STDMETHODCALLTYPE *DIPFn)(IDirect3DDevice9 *, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE *PresentFn)(IDirect3DDevice9 *, const RECT *, const RECT *, HWND, const RGNDATA *);
typedef HRESULT(STDMETHODCALLTYPE *ResetFn)(IDirect3DDevice9 *, D3DPRESENT_PARAMETERS *);
typedef HRESULT(STDMETHODCALLTYPE *ClearFn)(IDirect3DDevice9 *, DWORD, const D3DRECT *, DWORD, D3DCOLOR, float, DWORD);

static CreateDeviceFn realCreateDevice;
static DIPFn realDIP;
static PresentFn realPresent;
static ResetFn realReset;
static ClearFn realClear;

static int mode = 1; /* 0 off, 1 ring first, 2 hide ring */
static IDirect3DStateBlock9 *ringSB, *saveSB;
static int ringValid, insertedThisFrame;
static INT ringBase;
static UINT ringMin, ringNum, ringStart, ringPrims;
static FILE *logf;
static unsigned long frames, inserts;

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

#define SLOT(obj, Vtbl, m) ((void **)(obj)->lpVtbl + offsetof(Vtbl, m) / sizeof(void *))

static int isRing(D3DPRIMITIVETYPE t, UINT num, UINT prims)
{
    return t == D3DPT_TRIANGLELIST && num == 66 && prims == 64;
}
static int isTerrain(D3DPRIMITIVETYPE t, UINT num, UINT prims)
{
    return t == D3DPT_TRIANGLELIST && num == 289 && prims == 512;
}

static void dropBlocks(void)
{
    if (ringSB) IDirect3DStateBlock9_Release(ringSB);
    if (saveSB) IDirect3DStateBlock9_Release(saveSB);
    ringSB = saveSB = NULL;
    ringValid = 0;
}

/* Sky fill: the game has no sky; it clears the screen to its time-of-day fog colour, which Remix ignores.
 * Before the ring, draw the ring's own geometry once more, stretched vertically into a tall cylinder and
 * filled with that colour, so Remix takes it as sky too. It has to be the ring's draw: other geometry
 * (a DrawPrimitiveUP box) ended up as world geometry. TH_SKYFILL=0 turns it off; TH_SKYFILL_SCALE sets
 * the stretch (default 40). */
static int skyFill = 1;
static float skyScale = 40.0f;
static D3DCOLOR clearColor = 0xFFFBDEAE;

static void drawSkyFill(IDirect3DDevice9 *d)
{
    D3DMATRIX w;
    if (FAILED(IDirect3DDevice9_GetTransform(d, D3DTS_WORLD, &w))) return;
    w._21 *= skyScale; w._22 *= skyScale; w._23 *= skyScale; /* local Y is up */
    IDirect3DDevice9_SetTransform(d, D3DTS_WORLD, &w);
    IDirect3DDevice9_SetRenderState(d, D3DRS_TEXTUREFACTOR, clearColor | 0xFF000000);
    IDirect3DDevice9_SetTextureStageState(d, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    IDirect3DDevice9_SetTextureStageState(d, 0, D3DTSS_COLORARG1, D3DTA_TFACTOR);
    IDirect3DDevice9_SetTextureStageState(d, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    IDirect3DDevice9_SetTextureStageState(d, 0, D3DTSS_ALPHAARG1, D3DTA_TFACTOR);
    IDirect3DDevice9_SetTextureStageState(d, 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    IDirect3DDevice9_SetRenderState(d, D3DRS_LIGHTING, FALSE);
    IDirect3DDevice9_SetRenderState(d, D3DRS_FOGENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(d, D3DRS_ALPHABLENDENABLE, FALSE);
    realDIP(d, D3DPT_TRIANGLELIST, ringBase, ringMin, ringNum, ringStart, ringPrims);
}

static HRESULT STDMETHODCALLTYPE hkDIP(IDirect3DDevice9 *d, D3DPRIMITIVETYPE t, INT base, UINT minIdx, UINT num,
                                       UINT start, UINT prims)
{
    if (mode == 0) return realDIP(d, t, base, minIdx, num, start, prims);

    if (isRing(t, num, prims)) {
        if (mode == 2) return D3D_OK;
        if (!ringSB && FAILED(IDirect3DDevice9_CreateStateBlock(d, D3DSBT_ALL, &ringSB))) ringSB = NULL;
        if (!ringSB) return realDIP(d, t, base, minIdx, num, start, prims);
        IDirect3DStateBlock9_Capture(ringSB);
        ringBase = base; ringMin = minIdx; ringNum = num; ringStart = start; ringPrims = prims;
        if (!ringValid) logmsg("ring captured (frame %lu)\n", frames);
        ringValid = 1;
        return D3D_OK; /* drawn at the start of the next frame instead */
    }

    if (mode == 1 && ringValid && !insertedThisFrame && isTerrain(t, num, prims)) {
        insertedThisFrame = 1;
        if (!saveSB && FAILED(IDirect3DDevice9_CreateStateBlock(d, D3DSBT_ALL, &saveSB))) saveSB = NULL;
        if (saveSB) {
            IDirect3DStateBlock9_Capture(saveSB);
            IDirect3DStateBlock9_Apply(ringSB);
            if (skyFill) {
                drawSkyFill(d);
                IDirect3DStateBlock9_Apply(ringSB);
            }
            realDIP(d, D3DPT_TRIANGLELIST, ringBase, ringMin, ringNum, ringStart, ringPrims);
            IDirect3DStateBlock9_Apply(saveSB);
            if (inserts++ == 0) logmsg("ring drawn before terrain (frame %lu, clear colour %08lx)\n", frames, (unsigned long)clearColor);
        }
    }
    return realDIP(d, t, base, minIdx, num, start, prims);
}

static HRESULT STDMETHODCALLTYPE hkPresent(IDirect3DDevice9 *d, const RECT *a, const RECT *b, HWND w, const RGNDATA *r)
{
    frames++;
    insertedThisFrame = 0;
    return realPresent(d, a, b, w, r);
}

static HRESULT STDMETHODCALLTYPE hkClear(IDirect3DDevice9 *d, DWORD n, const D3DRECT *r, DWORD flags, D3DCOLOR c,
                                         float z, DWORD st)
{
    if ((flags & D3DCLEAR_TARGET) && n == 0) clearColor = c;
    return realClear(d, n, r, flags, c, z, st);
}

static HRESULT STDMETHODCALLTYPE hkReset(IDirect3DDevice9 *d, D3DPRESENT_PARAMETERS *pp)
{
    dropBlocks();
    logmsg("reset\n");
    return realReset(d, pp);
}

static HRESULT STDMETHODCALLTYPE hkCreateDevice(IDirect3D9 *self, UINT ad, D3DDEVTYPE type, HWND w, DWORD flags,
                                                D3DPRESENT_PARAMETERS *pp, IDirect3DDevice9 **out)
{
    HRESULT hr = realCreateDevice(self, ad, type, w, flags, pp, out);
    if (SUCCEEDED(hr) && out && *out && mode != 0) {
        IDirect3DDevice9 *d = *out;
        dropBlocks();
        patch(SLOT(d, IDirect3DDevice9Vtbl, DrawIndexedPrimitive), (void *)hkDIP, (void **)&realDIP);
        patch(SLOT(d, IDirect3DDevice9Vtbl, Present), (void *)hkPresent, (void **)&realPresent);
        patch(SLOT(d, IDirect3DDevice9Vtbl, Reset), (void *)hkReset, (void **)&realReset);
        patch(SLOT(d, IDirect3DDevice9Vtbl, Clear), (void *)hkClear, (void **)&realClear);
        logmsg("device hooked (mode %d, sky fill %d)\n", mode, skyFill);
    }
    return hr;
}

__declspec(dllexport) IDirect3D9 *WINAPI Direct3DCreate9(UINT sdk)
{
    char path[MAX_PATH], *slash;
    const char *env = getenv("TH_RINGFIRST");
    if (env && env[0] == '0') mode = 0;
    else if (env && (env[0] == 'h' || env[0] == 'H')) mode = 2;
    env = getenv("TH_SKYFILL");
    if (env && env[0] == '0') skyFill = 0;
    env = getenv("TH_SKYFILL_SCALE");
    if (env && atof(env) > 0) skyScale = (float)atof(env);

    /* the real d3d9.dll (Remix) sits next to this DLL */
    HMODULE self = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)Direct3DCreate9, &self);
    GetModuleFileNameA(self, path, sizeof path);
    if ((slash = strrchr(path, '\\'))) slash[1] = 0;
    if (!logf) {
        char lp[MAX_PATH];
        snprintf(lp, sizeof lp, "%sringfirst.log", path);
        logf = fopen(lp, "w");
    }
    strncat(path, "d3d9.dll", sizeof path - strlen(path) - 1);
    HMODULE real = LoadLibraryA(path);
    if (!real) real = LoadLibraryA("d3d9.dll");
    Create9Fn create = real ? (Create9Fn)GetProcAddress(real, "Direct3DCreate9") : NULL;
    logmsg("loaded %s: %p\n", path, (void *)real);
    if (!create) return NULL;

    IDirect3D9 *d3d = create(sdk);
    if (d3d && mode != 0)
        patch(SLOT(d3d, IDirect3D9Vtbl, CreateDevice), (void *)hkCreateDevice, (void **)&realCreateDevice);
    return d3d;
}
