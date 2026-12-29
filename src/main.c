/* Proxy WSOCK32.dll: entry point, config, log, CoCreateInstance hook, helpers. */
#include "common.h"
#include <stdio.h>
#include <stdarg.h>
#include <share.h>
#include <shellapi.h>

Config g_cfg = { 1, 1, 2, 23456, 1, 480, 1, 1 };
char g_dir[MAX_PATH];

static CRITICAL_SECTION g_log_cs;
static FILE *g_log;

/* DirectPlay 8 class ids (dplay8.h / dpaddr.h values). */
static const GUID CLSID_DP8Client  = {0x743f1dc6,0x5aba,0x429f,{0x8b,0xdf,0xc5,0x4d,0x03,0x25,0x3d,0xc2}};
static const GUID CLSID_DP8Server  = {0xda825e1b,0x6830,0x43d7,{0x83,0x5d,0x0b,0x5a,0xd8,0x29,0x56,0xa2}};
static const GUID CLSID_DP8Address = {0x934a9523,0xa3ca,0x4bc5,{0xad,0xa0,0xd6,0xd9,0x5d,0x97,0x94,0x21}};

void th_log(int level, const char *fmt, ...)
{
    if (!g_log || level > g_cfg.log) return;
    SYSTEMTIME t; GetLocalTime(&t);
    va_list ap; va_start(ap, fmt);
    EnterCriticalSection(&g_log_cs);
    fprintf(g_log, "%02d:%02d:%02d.%03d [%04lx] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
            GetCurrentThreadId() & 0xffff);
    vfprintf(g_log, fmt, ap);
    fputc('\n', g_log);
    fflush(g_log);
    LeaveCriticalSection(&g_log_cs);
    va_end(ap);
}

static void load_config(void)
{
    char ini[MAX_PATH];
    snprintf(ini, sizeof ini, "%ssteamnet.ini", g_dir);
    g_cfg.steam      = GetPrivateProfileIntA("net", "steam", g_cfg.steam, ini);
    g_cfg.udp        = GetPrivateProfileIntA("net", "udp", g_cfg.udp, ini);
    g_cfg.lobby_type = GetPrivateProfileIntA("net", "lobby_type", g_cfg.lobby_type, ini);
    g_cfg.port       = GetPrivateProfileIntA("net", "port", g_cfg.port, ini);
    g_cfg.log        = GetPrivateProfileIntA("net", "log", g_cfg.log, ini);
    g_cfg.appid      = GetPrivateProfileIntA("net", "appid", g_cfg.appid, ini);
    g_cfg.nocd       = GetPrivateProfileIntA("game", "nocd", g_cfg.nocd, ini);
    g_cfg.clipcursor = GetPrivateProfileIntA("game", "clipcursor", g_cfg.clipcursor, ini);
    char env[32];
    if (GetEnvironmentVariableA("TH_NET_STEAM", env, sizeof env)) g_cfg.steam = atoi(env);
    if (GetEnvironmentVariableA("TH_NET_UDP", env, sizeof env))   g_cfg.udp = atoi(env);
    if (GetEnvironmentVariableA("TH_NET_LOG", env, sizeof env))   g_cfg.log = atoi(env);
    if (GetEnvironmentVariableA("TH_NET_PORT", env, sizeof env))  g_cfg.port = atoi(env);
    if (GetEnvironmentVariableA("TH_CLIPCURSOR", env, sizeof env)) g_cfg.clipcursor = atoi(env);
}

/* ---------------- CoCreateInstance hook ---------------- */

typedef HRESULT (WINAPI *PFN_CoCreateInstance)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID *);
static PFN_CoCreateInstance real_CoCreateInstance;

static HRESULT WINAPI hook_CoCreateInstance(REFCLSID clsid, LPUNKNOWN outer, DWORD ctx, REFIID iid, LPVOID *ppv)
{
    if (IsEqualGUID(clsid, &CLSID_DP8Client))  { LOG("CoCreateInstance(DirectPlay8Client)");  return client_create(iid, ppv); }
    if (IsEqualGUID(clsid, &CLSID_DP8Server))  { LOG("CoCreateInstance(DirectPlay8Server)");  return server_create(iid, ppv); }
    if (IsEqualGUID(clsid, &CLSID_DP8Address)) { LOGV("CoCreateInstance(DirectPlay8Address)"); return addr_create(iid, ppv); }
    if (!real_CoCreateInstance) return REGDB_E_CLASSNOTREG;
    return real_CoCreateInstance(clsid, outer, ctx, iid, ppv);
}

/* Exported for the test harness, so it can create our objects without the game. */
__declspec(dllexport) HRESULT WINAPI THNet_CoCreateInstance(REFCLSID clsid, LPUNKNOWN outer, DWORD ctx, REFIID iid, LPVOID *ppv)
{
    return hook_CoCreateInstance(clsid, outer, ctx, iid, ppv);
}

static bool patch_iat(HMODULE mod, const char *dll, const char *func, void *repl, void **orig)
{
    BYTE *base = (BYTE *)mod;
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    IMAGE_DATA_DIRECTORY *dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir->VirtualAddress) return false;
    for (IMAGE_IMPORT_DESCRIPTOR *imp = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir->VirtualAddress); imp->Name; imp++) {
        if (lstrcmpiA((char *)(base + imp->Name), dll) != 0) continue;
        IMAGE_THUNK_DATA *names = (IMAGE_THUNK_DATA *)(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        IMAGE_THUNK_DATA *iat = (IMAGE_THUNK_DATA *)(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; names++, iat++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            IMAGE_IMPORT_BY_NAME *ibn = (IMAGE_IMPORT_BY_NAME *)(base + names->u1.AddressOfData);
            if (strcmp((char *)ibn->Name, func) != 0) continue;
            DWORD old;
            VirtualProtect(&iat->u1.Function, sizeof(void *), PAGE_READWRITE, &old);
            if (orig) *orig = (void *)iat->u1.Function;
            iat->u1.Function = (ULONG_PTR)repl;
            VirtualProtect(&iat->u1.Function, sizeof(void *), old, &old);
            return true;
        }
    }
    return false;
}

/* No-CD: the exe's only GetDriveTypeA call is the CD-ROM check in WinMain. The game data
 * comes from Game\\Data.spk either way, so reporting a CD drive is all that's needed. */
static UINT WINAPI hook_GetDriveTypeA(LPCSTR root)
{
    LOG("GetDriveTypeA(%s) -> DRIVE_CDROM (no-CD)", root ? root : "NULL");
    return DRIVE_CDROM;
}

static void install_hooks(void)
{
    if (g_cfg.nocd) {
        if (patch_iat(GetModuleHandleA(NULL), "KERNEL32.dll", "GetDriveTypeA", (void *)hook_GetDriveTypeA, NULL))
            LOG("No-CD hook installed");
    }
    HMODULE ole = GetModuleHandleA("ole32.dll");
    if (!ole) ole = LoadLibraryA("ole32.dll");
    real_CoCreateInstance = (PFN_CoCreateInstance)GetProcAddress(ole, "CoCreateInstance");

    HMODULE aspen = GetModuleHandleA("Aspen.dll");
    if (!aspen) { LOG("Aspen.dll not loaded - DirectPlay hook not installed (test harness?)"); return; }
    void *orig = NULL;
    if (patch_iat(aspen, "ole32.dll", "CoCreateInstance", (void *)hook_CoCreateInstance, &orig)) {
        if (orig) real_CoCreateInstance = (PFN_CoCreateInstance)orig;
        LOG("Hooked Aspen.dll!CoCreateInstance");
    } else {
        LOG("ERROR: could not find CoCreateInstance import in Aspen.dll");
    }
}

/* ---------------- cursor lock ----------------
 * The game reads the mouse through DirectInput and draws its own cursor, but never confines the OS
 * cursor. Under Wine that lets the real pointer wander onto other monitors and click other windows.
 * While one of our big windows is in front, clip the cursor to its client area; release it otherwise
 * (alt-tab, minimised, message boxes). The rect is inset by one pixel because Wine ignores a clip
 * rect that covers the whole screen unless its GrabFullscreen option is on, and that option turns
 * this game's screen black. */
bool th_is_dedicated(void)
{
    const char *cmd = GetCommandLineA();
    return cmd && (strstr(cmd, "-dedicated") || strstr(cmd, "-Dedicated") || strstr(cmd, "-DEDICATED"));
}

static DWORD WINAPI cursor_lock_thread(LPVOID arg)
{
    (void)arg;
    int clipped = 0;
    RECT last = {0};
    for (;;) {
        Sleep(100);
        HWND fg = GetForegroundWindow();
        DWORD pid = 0;
        RECT rc;
        int want = 0;
        if (fg && GetWindowThreadProcessId(fg, &pid) && pid == GetCurrentProcessId() && !IsIconic(fg) &&
            GetClientRect(fg, &rc) && rc.right - rc.left >= 640 && rc.bottom - rc.top >= 480) {
            POINT tl = { rc.left, rc.top }, br = { rc.right, rc.bottom };
            ClientToScreen(fg, &tl); ClientToScreen(fg, &br);
            rc.left = tl.x; rc.top = tl.y; rc.right = br.x - 1; rc.bottom = br.y - 1;
            want = 1;
        }
        if (want) {
            RECT cur;
            /* re-apply if our clip was dropped (focus changes, mode switches) or the window moved */
            if (!clipped || !EqualRect(&rc, &last) || (GetClipCursor(&cur) && !EqualRect(&cur, &rc))) {
                if (ClipCursor(&rc)) {
                    if (!clipped) LOG("cursor: locked to game window (%ld,%ld)-(%ld,%ld)", rc.left, rc.top, rc.right, rc.bottom);
                    clipped = 1; last = rc;
                }
            }
        } else if (clipped) {
            ClipCursor(NULL);
            clipped = 0;
            LOG("cursor: released");
        }
    }
    return 0;
}

static void start_cursor_lock(void)
{
    if (!g_cfg.clipcursor || th_is_dedicated() || !GetModuleHandleA("Aspen.dll")) return;
    /* Under Wine, ClipCursor doesn't hold for this game; play-proton.sh's th-cursor-lock does the job. */
    if (GetProcAddress(GetModuleHandleA("ntdll.dll"), "wine_get_version")) { LOG("cursor: Wine detected, leaving cursor lock to th-cursor-lock"); return; }
    HANDLE t = CreateThread(NULL, 0, cursor_lock_thread, NULL, 0, NULL);
    if (t) CloseHandle(t);
}

/* ---------------- restart into a server ----------------
 * A friend clicked "Join Game" (or accepted an invite) while the game is running. The game only
 * connects to a server given on the command line, so start a fresh copy with the same arguments
 * plus -connect:<host>, and end this one. The new process waits for this one to be gone first
 * (TH_RELAUNCH_WAIT, see DllMain), so the two never hold the screen or Steam at the same time. */
static void append_arg(WCHAR *cmd, size_t cap, const WCHAR *arg)
{
    int quote = !*arg || wcschr(arg, L' ') || wcschr(arg, L'\t');
    size_t len = wcslen(cmd);
    _snwprintf(cmd + len, cap - len, quote ? L" \"%ls\"" : L" %ls", arg);
    cmd[cap - 1] = 0;
}

void th_relaunch_connect(const char *host)
{
    static WCHAR cmd[8192];
    WCHAR exe[MAX_PATH], dir[MAX_PATH], whost[128], tmp[160];
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    MultiByteToWideChar(CP_ACP, 0, g_dir, -1, dir, MAX_PATH);
    MultiByteToWideChar(CP_UTF8, 0, host, -1, whost, 128);

    _snwprintf(cmd, 8192, L"\"%ls\"", exe);
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; argv && i < argc; i++)
        if (_wcsnicmp(argv[i], L"-connect:", 9) != 0) append_arg(cmd, 8192, argv[i]);
    if (argv) LocalFree(argv);
    _snwprintf(tmp, 160, L"-connect:%ls", whost);
    append_arg(cmd, 8192, tmp);

    char pid[16]; snprintf(pid, sizeof pid, "%lu", GetCurrentProcessId());
    SetEnvironmentVariableA("TH_RELAUNCH_WAIT", pid);
    STARTUPINFOW si; memset(&si, 0, sizeof si); si.cb = sizeof si;
    PROCESS_INFORMATION pi;
    BOOL ok = CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, dir, &si, &pi);
    SetEnvironmentVariableA("TH_RELAUNCH_WAIT", NULL);
    if (!ok) { LOG("join: could not restart the game (error %lu)", GetLastError()); return; }
    LOG("join: restarting as pid %lu to join %s", pi.dwProcessId, host);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    ClipCursor(NULL);
    steam_shutdown();
    if (g_log) fflush(g_log);
    TerminateProcess(GetCurrentProcess(), 0);
}

/* We are the new process th_relaunch_connect started: wait (briefly) for the old one to exit. */
static void wait_for_old_instance(void)
{
    char pid[16];
    if (!GetEnvironmentVariableA("TH_RELAUNCH_WAIT", pid, sizeof pid)) return;
    SetEnvironmentVariableA("TH_RELAUNCH_WAIT", NULL);
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, strtoul(pid, NULL, 10));
    if (!h) return;
    DWORD r = WaitForSingleObject(h, 15000);
    CloseHandle(h);
    LOG("join: previous instance %s (pid %s)", r == WAIT_OBJECT_0 ? "exited" : "still running after 15 s", pid);
}

/* ---------------- wsock32 exports we override ---------------- */

__declspec(dllexport) struct hostent *WINAPI th_gethostbyname(const char *name)
{
    if (name && strstr(name, "gamespy")) {
        LOG("gethostbyname(%s) -> blocked (GameSpy is gone)", name);
        WSASetLastError(WSAHOST_NOT_FOUND);
        return NULL;
    }
    return gethostbyname(name);
}

__declspec(dllexport) int WINAPI th_WSAStartup(WORD ver, LPWSADATA data)
{
    return WSAStartup(ver, data);
}

/* ---------------- helpers ---------------- */

void guid_to_str(const GUID *g, char *out)
{
    sprintf(out, "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
            g->Data1, g->Data2, g->Data3, g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3],
            g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
}

bool guid_from_str(const char *s, GUID *g)
{
    unsigned long d1; unsigned d2, d3, b[8];
    if (!s || sscanf(s, "%8lx-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x", &d1, &d2, &d3,
                     &b[0], &b[1], &b[2], &b[3], &b[4], &b[5], &b[6], &b[7]) != 11) return false;
    g->Data1 = d1; g->Data2 = (WORD)d2; g->Data3 = (WORD)d3;
    for (int i = 0; i < 8; i++) g->Data4[i] = (BYTE)b[i];
    return true;
}

void hex_encode(const uint8_t *d, int n, char *out)
{
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < n; i++) { out[2*i] = hx[d[i] >> 4]; out[2*i+1] = hx[d[i] & 15]; }
    out[2*n] = 0;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int hex_decode(const char *s, uint8_t *out, int cap)
{
    int n = 0;
    if (!s) return 0;
    while (s[0] && s[1] && n < cap) {
        int a = hexval(s[0]), b = hexval(s[1]);
        if (a < 0 || b < 0) break;
        out[n++] = (uint8_t)(a * 16 + b);
        s += 2;
    }
    return n;
}

bool peer_eq(const Peer *a, const Peer *b)
{
    if (a->kind != b->kind) return false;
    if (a->kind == PEER_STEAM) return a->sid == b->sid;
    if (a->kind == PEER_UDP) return a->sin.sin_addr.s_addr == b->sin.sin_addr.s_addr && a->sin.sin_port == b->sin.sin_port;
    return false;
}

void peer_host_string(const Peer *p, char *buf, int cap)
{
    if (p->kind == PEER_STEAM) snprintf(buf, cap, "S%llu", (unsigned long long)p->sid);
    else if (p->kind == PEER_UDP) {
        const uint8_t *ip = (const uint8_t *)&p->sin.sin_addr.s_addr;
        snprintf(buf, cap, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
    } else snprintf(buf, cap, "?");
}

bool peer_from_host(const char *host, DWORD port, Peer *out)
{
    memset(out, 0, sizeof *out);
    if (!host || !*host) return false;
    if ((host[0] == 'S' || host[0] == 's') && host[1] >= '0' && host[1] <= '9') {
        out->kind = PEER_STEAM;
        out->sid = _strtoui64(host + 1, NULL, 10);
        return out->sid != 0;
    }
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return false;
    out->kind = PEER_UDP;
    out->sin = *(struct sockaddr_in *)res->ai_addr;
    out->sin.sin_port = htons((u_short)(port ? port : (DWORD)g_cfg.port));
    freeaddrinfo(res);
    return true;
}

/* ---------------- entry point ---------------- */

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        InitializeCriticalSection(&g_log_cs);
        GetModuleFileNameA(NULL, g_dir, MAX_PATH);
        char *slash = strrchr(g_dir, '\\');
        if (slash) slash[1] = 0; else g_dir[0] = 0;
        load_config();
        if (g_cfg.log) {
            /* a dedicated server and a client often run side by side: separate logs */
            char path[MAX_PATH];
            const char *cmd = GetCommandLineA();
            int ded = cmd && (strstr(cmd, "-dedicated") || strstr(cmd, "-Dedicated") || strstr(cmd, "-DEDICATED"));
            if (!GetEnvironmentVariableA("TH_NET_LOGFILE", path, sizeof path))
                snprintf(path, sizeof path, "%s%s", g_dir, ded ? "steamnet-server.log" : "steamnet.log");
            /* after a "Join Game" restart, keep the old instance's log */
            g_log = _fsopen(path, GetEnvironmentVariableA("TH_RELAUNCH_WAIT", NULL, 0) ? "a" : "w", _SH_DENYNO);
        }
        LOG("TH2003 steamnet loaded (steam=%d udp=%d lobby_type=%d port=%d appid=%d)",
            g_cfg.steam, g_cfg.udp, g_cfg.lobby_type, g_cfg.port, g_cfg.appid);
        wait_for_old_instance();
        install_hooks();
        start_cursor_lock();
        net_start();
    }
    return TRUE;
}
