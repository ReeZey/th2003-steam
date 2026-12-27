/* IDirectPlay8Address replacement. Holds service provider, hostname and port. */
#include "common.h"
#include <stdio.h>

static const GUID IID_DP8Address = {0x83783300,0x4063,0x4c8a,{0x9d,0xb3,0x82,0x83,0x0a,0x7f,0xeb,0x31}};
static const GUID SP_TCPIP = {0xebfe7ba0,0x628d,0x11d2,{0xae,0x0f,0x00,0x60,0x97,0xb0,0x14,0x11}};

#define THIS_ADDR(p) ((DPAddr *)(p))

static HRESULT WINAPI A_QueryInterface(IDirectPlay8Address *p, REFIID riid, void **ppv)
{
    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &IID_DP8Address)) {
        *ppv = p; InterlockedIncrement(&THIS_ADDR(p)->ref); return S_OK;
    }
    *ppv = NULL; return E_NOINTERFACE;
}
static ULONG WINAPI A_AddRef(IDirectPlay8Address *p) { return InterlockedIncrement(&THIS_ADDR(p)->ref); }
static ULONG WINAPI A_Release(IDirectPlay8Address *p)
{
    LONG r = InterlockedDecrement(&THIS_ADDR(p)->ref);
    if (r == 0) HeapFree(GetProcessHeap(), 0, p);
    return r;
}

/* Minimal URL parser: x-directplay:/provider=...;hostname=...;port=... */
static HRESULT parse_url_a(DPAddr *a, const char *url)
{
    const char *s = strstr(url, ":/");
    s = s ? s + 2 : url;
    while (*s) {
        const char *end = strchr(s, ';');
        int len = end ? (int)(end - s) : (int)strlen(s);
        char kv[512];
        if (len >= (int)sizeof kv) len = sizeof kv - 1;
        memcpy(kv, s, len); kv[len] = 0;
        char *eq = strchr(kv, '=');
        if (eq) {
            *eq++ = 0;
            if (!lstrcmpiA(kv, "hostname")) {
                MultiByteToWideChar(CP_ACP, 0, eq, -1, a->host, 256); a->has_host = 1;
            } else if (!lstrcmpiA(kv, "port")) {
                a->port = strtoul(eq, NULL, 10); a->has_port = 1;
            } else if (!lstrcmpiA(kv, "provider")) {
                a->sp = SP_TCPIP; a->has_sp = 1;
            }
        }
        if (!end) break;
        s = end + 1;
    }
    return S_OK;
}

static HRESULT WINAPI A_BuildFromURLW(IDirectPlay8Address *p, WCHAR *url)
{
    char buf[1024];
    WideCharToMultiByte(CP_ACP, 0, url, -1, buf, sizeof buf, NULL, NULL);
    return parse_url_a(THIS_ADDR(p), buf);
}
static HRESULT WINAPI A_BuildFromURLA(IDirectPlay8Address *p, CHAR *url) { return parse_url_a(THIS_ADDR(p), url); }

static HRESULT WINAPI A_Duplicate(IDirectPlay8Address *p, IDirectPlay8Address **out)
{
    DPAddr *n = addr_new();
    if (!n) return E_OUTOFMEMORY;
    LONG ref = n->ref;
    *n = *THIS_ADDR(p);
    n->ref = ref;
    *out = (IDirectPlay8Address *)n;
    return S_OK;
}
static HRESULT WINAPI A_SetEqual(IDirectPlay8Address *p, IDirectPlay8Address *o)
{
    LONG ref = THIS_ADDR(p)->ref;
    *THIS_ADDR(p) = *THIS_ADDR(o);
    THIS_ADDR(p)->ref = ref;
    return S_OK;
}
static HRESULT WINAPI A_IsEqual(IDirectPlay8Address *p, IDirectPlay8Address *o)
{
    DPAddr *a = THIS_ADDR(p), *b = THIS_ADDR(o);
    return (a->has_host == b->has_host && !lstrcmpiW(a->host, b->host) && a->port == b->port) ? DPNSUCCESS_EQUAL : DPNSUCCESS_NOTEQUAL;
}
static HRESULT WINAPI A_Clear(IDirectPlay8Address *p)
{
    DPAddr *a = THIS_ADDR(p);
    LONG ref = a->ref; IDirectPlay8AddressVtbl *vt = a->lpVtbl;
    memset(a, 0, sizeof *a);
    a->ref = ref; a->lpVtbl = vt;
    return S_OK;
}

static int build_url_a(DPAddr *a, char *buf, int cap)
{
    char host[256] = "";
    WideCharToMultiByte(CP_ACP, 0, a->host, -1, host, sizeof host, NULL, NULL);
    int n = snprintf(buf, cap, "x-directplay:/provider=%%7BEBFE7BA0-628D-11D2-AE0F-006097B01411%%7D");
    if (a->has_host) n += snprintf(buf + n, cap > n ? cap - n : 0, ";hostname=%s", host);
    if (a->has_port) n += snprintf(buf + n, cap > n ? cap - n : 0, ";port=%lu", a->port);
    return n;
}

static HRESULT WINAPI A_GetURLA(IDirectPlay8Address *p, CHAR *url, PDWORD num)
{
    char tmp[1024];
    int n = build_url_a(THIS_ADDR(p), tmp, sizeof tmp);
    if (!url || *num < (DWORD)n + 1) { *num = n + 1; return DPNERR_BUFFERTOOSMALL; }
    memcpy(url, tmp, n + 1);
    *num = n + 1;
    return S_OK;
}
static HRESULT WINAPI A_GetURLW(IDirectPlay8Address *p, WCHAR *url, PDWORD num)
{
    char tmp[1024];
    int n = build_url_a(THIS_ADDR(p), tmp, sizeof tmp);
    if (!url || *num < (DWORD)n + 1) { *num = n + 1; return DPNERR_BUFFERTOOSMALL; }
    MultiByteToWideChar(CP_ACP, 0, tmp, -1, url, *num);
    *num = n + 1;
    return S_OK;
}

static HRESULT WINAPI A_GetSP(IDirectPlay8Address *p, GUID *g)
{
    if (!THIS_ADDR(p)->has_sp) return DPNERR_DOESNOTEXIST;
    *g = THIS_ADDR(p)->sp; return S_OK;
}
static HRESULT WINAPI A_GetUserData(IDirectPlay8Address *p, void *d, PDWORD n) { (void)p; (void)d; (void)n; return DPNERR_DOESNOTEXIST; }
static HRESULT WINAPI A_SetSP(IDirectPlay8Address *p, const GUID *const g) { THIS_ADDR(p)->sp = *g; THIS_ADDR(p)->has_sp = 1; return S_OK; }
static HRESULT WINAPI A_SetUserData(IDirectPlay8Address *p, const void *const d, const DWORD n) { (void)p; (void)d; (void)n; return S_OK; }
static HRESULT WINAPI A_GetNumComponents(IDirectPlay8Address *p, PDWORD n)
{
    DPAddr *a = THIS_ADDR(p);
    *n = a->has_sp + a->has_host + a->has_port + a->has_device;
    return S_OK;
}

static HRESULT WINAPI A_GetComponentByName(IDirectPlay8Address *p, const WCHAR *const name, void *buf, PDWORD size, PDWORD type)
{
    DPAddr *a = THIS_ADDR(p);
    if (!lstrcmpiW(name, L"hostname")) {
        if (!a->has_host) return DPNERR_DOESNOTEXIST;
        DWORD need = (lstrlenW(a->host) + 1) * sizeof(WCHAR);
        *type = DPNA_DATATYPE_STRING;
        if (!buf || *size < need) { *size = need; return DPNERR_BUFFERTOOSMALL; }
        memcpy(buf, a->host, need); *size = need;
        return S_OK;
    }
    if (!lstrcmpiW(name, L"port")) {
        if (!a->has_port) return DPNERR_DOESNOTEXIST;
        *type = DPNA_DATATYPE_DWORD;
        if (!buf || *size < 4) { *size = 4; return DPNERR_BUFFERTOOSMALL; }
        *(DWORD *)buf = a->port; *size = 4;
        return S_OK;
    }
    if (!lstrcmpiW(name, L"provider")) {
        if (!a->has_sp) return DPNERR_DOESNOTEXIST;
        *type = DPNA_DATATYPE_GUID;
        if (!buf || *size < sizeof(GUID)) { *size = sizeof(GUID); return DPNERR_BUFFERTOOSMALL; }
        *(GUID *)buf = a->sp; *size = sizeof(GUID);
        return S_OK;
    }
    return DPNERR_DOESNOTEXIST;
}

static HRESULT WINAPI A_GetComponentByIndex(IDirectPlay8Address *p, const DWORD idx, WCHAR *name, PDWORD namelen, void *buf, PDWORD size, PDWORD type)
{
    static const WCHAR *names[] = { L"provider", L"hostname", L"port" };
    DPAddr *a = THIS_ADDR(p);
    int have[3] = { a->has_sp, a->has_host, a->has_port };
    DWORD k = 0;
    for (int i = 0; i < 3; i++) {
        if (!have[i]) continue;
        if (k++ != idx) continue;
        DWORD nl = lstrlenW(names[i]) + 1;
        if (!name || *namelen < nl) { *namelen = nl; return DPNERR_BUFFERTOOSMALL; }
        lstrcpyW(name, names[i]); *namelen = nl;
        return A_GetComponentByName(p, names[i], buf, size, type);
    }
    return DPNERR_DOESNOTEXIST;
}

static HRESULT WINAPI A_AddComponent(IDirectPlay8Address *p, const WCHAR *const name, const void *const data, const DWORD size, const DWORD type)
{
    DPAddr *a = THIS_ADDR(p);
    if (!lstrcmpiW(name, L"hostname")) {
        if (type == DPNA_DATATYPE_STRING) lstrcpynW(a->host, (const WCHAR *)data, 256);
        else if (type == DPNA_DATATYPE_STRING_ANSI) MultiByteToWideChar(CP_ACP, 0, (const char *)data, -1, a->host, 256);
        else return DPNERR_INVALIDPARAM;
        a->has_host = 1;
        return S_OK;
    }
    if (!lstrcmpiW(name, L"port")) {
        if (type != DPNA_DATATYPE_DWORD || size < 4) return DPNERR_INVALIDPARAM;
        a->port = *(const DWORD *)data; a->has_port = 1;
        return S_OK;
    }
    if (!lstrcmpiW(name, L"provider") && type == DPNA_DATATYPE_GUID) { a->sp = *(const GUID *)data; a->has_sp = 1; return S_OK; }
    return S_OK; /* ignore anything else (device, baud, ...) */
}

static HRESULT WINAPI A_GetDevice(IDirectPlay8Address *p, GUID *g)
{
    if (!THIS_ADDR(p)->has_device) return DPNERR_DOESNOTEXIST;
    *g = THIS_ADDR(p)->device; return S_OK;
}
static HRESULT WINAPI A_SetDevice(IDirectPlay8Address *p, const GUID *const g) { THIS_ADDR(p)->device = *g; THIS_ADDR(p)->has_device = 1; return S_OK; }
static HRESULT WINAPI A_BuildFromDirectPlay4Address(IDirectPlay8Address *p, void *d, DWORD n) { (void)p; (void)d; (void)n; return DPNERR_UNSUPPORTED; }

static IDirectPlay8AddressVtbl g_addr_vtbl = {
    A_QueryInterface, A_AddRef, A_Release,
    A_BuildFromURLW, A_BuildFromURLA, A_Duplicate, A_SetEqual, A_IsEqual, A_Clear,
    A_GetURLW, A_GetURLA, A_GetSP, A_GetUserData, A_SetSP, A_SetUserData,
    A_GetNumComponents, A_GetComponentByName, A_GetComponentByIndex, A_AddComponent,
    A_GetDevice, A_SetDevice, A_BuildFromDirectPlay4Address,
};

DPAddr *addr_new(void)
{
    DPAddr *a = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *a);
    if (!a) return NULL;
    a->lpVtbl = &g_addr_vtbl;
    a->ref = 1;
    return a;
}

HRESULT addr_create(REFIID iid, void **ppv)
{
    DPAddr *a = addr_new();
    if (!a) return E_OUTOFMEMORY;
    HRESULT hr = A_QueryInterface((IDirectPlay8Address *)a, iid, ppv);
    A_Release((IDirectPlay8Address *)a);
    return hr;
}

DPAddr *addr_from_peer(const Peer *p, DWORD port)
{
    DPAddr *a = addr_new();
    if (!a) return NULL;
    char host[64];
    peer_host_string(p, host, sizeof host);
    MultiByteToWideChar(CP_ACP, 0, host, -1, a->host, 256);
    a->has_host = 1;
    a->sp = SP_TCPIP; a->has_sp = 1;
    a->port = port; a->has_port = 1;
    return a;
}

bool addr_get_host_a(IDirectPlay8Address *ia, char *buf, int cap)
{
    DPAddr *a = (DPAddr *)ia;
    buf[0] = 0;
    if (!a || a->lpVtbl != &g_addr_vtbl || !a->has_host) return false;
    WideCharToMultiByte(CP_ACP, 0, a->host, -1, buf, cap, NULL, NULL);
    return buf[0] != 0;
}

DWORD addr_get_port(IDirectPlay8Address *ia)
{
    DPAddr *a = (DPAddr *)ia;
    if (!a || a->lpVtbl != &g_addr_vtbl || !a->has_port) return 0;
    return a->port;
}
