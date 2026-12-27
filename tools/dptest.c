/* Test harness for the DirectPlay replacement.
 *   dptest server            host a session, echo every packet back, publish server info
 *   dptest client [host]     search (LAN/Steam, or the given host), connect to the first
 *                            server found, send packets, report what comes back
 * Loads thnet.dll (a copy of build/wsock32.dll) from its own folder. */
#define COBJMACROS
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <dplay8.h>
#include <dpaddr.h>
#include <stdio.h>

static const GUID CLSID_DP8Client  = {0x743f1dc6,0x5aba,0x429f,{0x8b,0xdf,0xc5,0x4d,0x03,0x25,0x3d,0xc2}};
static const GUID CLSID_DP8Server  = {0xda825e1b,0x6830,0x43d7,{0x83,0x5d,0x0b,0x5a,0xd8,0x29,0x56,0xa2}};
static const GUID CLSID_DP8Address = {0x934a9523,0xa3ca,0x4bc5,{0xad,0xa0,0xd6,0xd9,0x5d,0x97,0x94,0x21}};
static const GUID IID_DP8Client    = {0x5102dacd,0x241b,0x11d3,{0xae,0xa7,0x00,0x60,0x97,0xb0,0x14,0x11}};
static const GUID IID_DP8Server    = {0x5102dace,0x241b,0x11d3,{0xae,0xa7,0x00,0x60,0x97,0xb0,0x14,0x11}};
static const GUID IID_DP8Address   = {0x83783300,0x4063,0x4c8a,{0x9d,0xb3,0x82,0x83,0x0a,0x7f,0xeb,0x31}};
static const GUID SP_TCPIP         = {0xebfe7ba0,0x628d,0x11d2,{0xae,0x0f,0x00,0x60,0x97,0xb0,0x14,0x11}};
static const GUID TEST_APP         = {0x12345678,0x1111,0x2222,{1,2,3,4,5,6,7,8}};

typedef HRESULT (WINAPI *PFN_Create)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID *);
static PFN_Create Create;
static IDirectPlay8Server *g_srv;
static IDirectPlay8Client *g_cli;
static volatile LONG g_found, g_connected = -1, g_rx, g_rx_bytes, g_players;
static char g_found_host[256];
static DWORD g_found_port;
static GUID g_found_app;
static int g_quiet;

static void hexdump(const BYTE *d, DWORD n)
{
    for (DWORD i = 0; i < n && i < 48; i++) printf("%02x", d[i]);
    if (n > 48) printf("...");
}

static HRESULT WINAPI server_cb(PVOID ctx, DWORD id, PVOID msg)
{
    (void)ctx;
    switch (id) {
    case DPN_MSGID_INDICATE_CONNECT: {
        DPNMSG_INDICATE_CONNECT *m = msg;
        char url[256]; DWORD n = sizeof url;
        IDirectPlay8Address_GetURLA(m->pAddressPlayer, url, &n);
        printf("[server] INDICATE_CONNECT from %s, %lu bytes connect data '%.*s'\n", url, m->dwUserConnectDataSize,
               (int)m->dwUserConnectDataSize, (char *)m->pvUserConnectData);
        m->pvPlayerContext = (void *)0x1234;
        return S_OK;
    }
    case DPN_MSGID_CREATE_PLAYER: {
        DPNMSG_CREATE_PLAYER *m = msg;
        printf("[server] CREATE_PLAYER %08lx ctx %p\n", m->dpnidPlayer, m->pvPlayerContext);
        InterlockedIncrement(&g_players);
        return S_OK;
    }
    case DPN_MSGID_DESTROY_PLAYER: {
        DPNMSG_DESTROY_PLAYER *m = msg;
        printf("[server] DESTROY_PLAYER %08lx reason %lu\n", m->dpnidPlayer, m->dwReason);
        InterlockedDecrement(&g_players);
        return S_OK;
    }
    case DPN_MSGID_RECEIVE: {
        DPNMSG_RECEIVE *m = msg;
        InterlockedIncrement(&g_rx);
        DPN_BUFFER_DESC b = { m->dwReceiveDataSize, m->pReceiveData };
        DPNHANDLE h;
        IDirectPlay8Server_SendTo(g_srv, m->dpnidSender, &b, 1, 8000, NULL, &h, 0xb2);
        return S_OK;
    }
    }
    return S_OK;
}

static HRESULT WINAPI client_cb(PVOID ctx, DWORD id, PVOID msg)
{
    (void)ctx;
    switch (id) {
    case DPN_MSGID_ENUM_HOSTS_RESPONSE: {
        DPNMSG_ENUM_HOSTS_RESPONSE *m = msg;
        WCHAR host[256]; DWORD sz = sizeof host, type; DWORD port = 0, psz = 4;
        IDirectPlay8Address_GetComponentByName(m->pAddressSender, L"hostname", host, &sz, &type);
        IDirectPlay8Address_GetComponentByName(m->pAddressSender, L"port", &port, &psz, &type);
        if (!InterlockedExchange(&g_found, 1)) {
            WideCharToMultiByte(CP_ACP, 0, host, -1, g_found_host, sizeof g_found_host, NULL, NULL);
            g_found_port = port;
            g_found_app = m->pApplicationDescription->guidApplication;
            printf("[client] found '%ls' at %ls:%lu players %lu/%lu rtt %lums, %lu bytes info: ",
                   m->pApplicationDescription->pwszSessionName, host, port,
                   m->pApplicationDescription->dwCurrentPlayers, m->pApplicationDescription->dwMaxPlayers,
                   m->dwRoundTripLatencyMS, m->dwResponseDataSize);
            hexdump(m->pvResponseData, m->dwResponseDataSize);
            printf("\n");
        }
        return S_OK;
    }
    case DPN_MSGID_CONNECT_COMPLETE: {
        DPNMSG_CONNECT_COMPLETE *m = msg;
        printf("[client] CONNECT_COMPLETE hr=%08lx local=%08lx\n", m->hResultCode, m->dpnidLocal);
        g_connected = SUCCEEDED(m->hResultCode) ? 1 : 0;
        return S_OK;
    }
    case DPN_MSGID_RECEIVE: {
        DPNMSG_RECEIVE *m = msg;
        LONG n = InterlockedIncrement(&g_rx);
        InterlockedExchangeAdd(&g_rx_bytes, m->dwReceiveDataSize);
        if (!g_quiet && n <= 5) { printf("[client] RECEIVE %lu bytes from %08lx: ", m->dwReceiveDataSize, m->dpnidSender); hexdump(m->pReceiveData, m->dwReceiveDataSize); printf("\n"); }
        return S_OK;
    }
    case DPN_MSGID_TERMINATE_SESSION: {
        DPNMSG_TERMINATE_SESSION *m = msg;
        printf("[client] TERMINATE_SESSION hr=%08lx\n", m->hResultCode);
        g_connected = 0;
        return S_OK;
    }
    }
    return S_OK;
}

static IDirectPlay8Address *new_addr(void)
{
    IDirectPlay8Address *a = NULL;
    Create(&CLSID_DP8Address, NULL, 1, &IID_DP8Address, (void **)&a);
    IDirectPlay8Address_SetSP(a, &SP_TCPIP);
    return a;
}

static int run_server(void)
{
    HRESULT hr = Create(&CLSID_DP8Server, NULL, 1, &IID_DP8Server, (void **)&g_srv);
    if (FAILED(hr)) { printf("create server failed %08lx\n", hr); return 1; }
    IDirectPlay8Server_Initialize(g_srv, NULL, server_cb, 0);
    IDirectPlay8Address *dev = new_addr();
    DPN_APPLICATION_DESC ad = {0};
    ad.dwSize = sizeof ad; ad.dwFlags = DPNSESSION_CLIENT_SERVER;
    ad.guidApplication = TEST_APP; ad.dwMaxPlayers = 8; ad.pwszSessionName = L"dptest server";
    hr = IDirectPlay8Server_Host(g_srv, &ad, &dev, 1, NULL, NULL, NULL, 0);
    printf("[server] Host hr=%08lx\n", hr);
    DPN_PLAYER_INFO pi = {0};
    pi.dwSize = sizeof pi; pi.dwInfoFlags = DPNINFO_DATA; pi.pvData = "hello-info"; pi.dwDataSize = 10;
    DPNHANDLE h;
    IDirectPlay8Server_SetServerInfo(g_srv, &pi, NULL, &h, 0);
    for (int s = 0; s < 120; s++) {
        Sleep(1000);
        if (s % 5 == 4) printf("[server] t=%ds players=%ld rx=%ld\n", s + 1, g_players, g_rx);
    }
    IDirectPlay8Server_Close(g_srv, 0);
    IDirectPlay8Server_Release(g_srv);
    return 0;
}

static int run_client(const char *host, int seconds)
{
    HRESULT hr = Create(&CLSID_DP8Client, NULL, 1, &IID_DP8Client, (void **)&g_cli);
    if (FAILED(hr)) { printf("create client failed %08lx\n", hr); return 1; }
    IDirectPlay8Client_Initialize(g_cli, NULL, client_cb, 0);
    IDirectPlay8Address *hosta = new_addr(), *dev = new_addr();
    if (host && *host) {
        WCHAR w[256]; MultiByteToWideChar(CP_ACP, 0, host, -1, w, 256);
        IDirectPlay8Address_AddComponent(hosta, L"hostname", w, (lstrlenW(w) + 1) * 2, DPNA_DATATYPE_STRING);
    }
    DPN_APPLICATION_DESC ad = {0};
    ad.dwSize = sizeof ad;
    DPNHANDLE eh;
    hr = IDirectPlay8Client_EnumHosts(g_cli, &ad, hosta, dev, NULL, 0, INFINITE, 0, INFINITE, NULL, &eh, 0);
    printf("[client] EnumHosts hr=%08lx\n", hr);
    for (int i = 0; i < 100 && !g_found; i++) Sleep(100);
    IDirectPlay8Client_CancelAsyncOperation(g_cli, eh, 0);
    if (!g_found) { printf("[client] no server found\n"); return 2; }

    IDirectPlay8Address *srv = new_addr();
    WCHAR w[256]; MultiByteToWideChar(CP_ACP, 0, g_found_host, -1, w, 256);
    IDirectPlay8Address_AddComponent(srv, L"hostname", w, (lstrlenW(w) + 1) * 2, DPNA_DATATYPE_STRING);
    IDirectPlay8Address_AddComponent(srv, L"port", &g_found_port, 4, DPNA_DATATYPE_DWORD);
    ad.guidApplication = g_found_app;
    DPNHANDLE ch;
    const char *cdata = "dptest-connect";
    hr = IDirectPlay8Client_Connect(g_cli, &ad, srv, dev, NULL, NULL, cdata, (DWORD)strlen(cdata), NULL, &ch, 0);
    printf("[client] Connect hr=%08lx\n", hr);
    for (int i = 0; i < 200 && g_connected < 0; i++) Sleep(100);
    if (g_connected != 1) { printf("[client] connect failed\n"); return 3; }

    BYTE info[1024]; DWORD isz = sizeof info;
    hr = IDirectPlay8Client_GetServerInfo(g_cli, (DPN_PLAYER_INFO *)info, &isz, 0);
    if (SUCCEEDED(hr)) {
        DPN_PLAYER_INFO *pi = (DPN_PLAYER_INFO *)info;
        printf("[client] GetServerInfo: %lu bytes: ", pi->dwDataSize); hexdump(pi->pvData, pi->dwDataSize); printf("\n");
    } else printf("[client] GetServerInfo hr=%08lx\n", hr);

    int sent = 0;
    for (int t = 0; t < seconds * 10 && g_connected == 1; t++) {
        char pkt[64]; int n = sprintf(pkt, "ping %d", sent++);
        DPN_BUFFER_DESC b = { (DWORD)n, (BYTE *)pkt };
        DPNHANDLE h;
        IDirectPlay8Client_Send(g_cli, &b, 1, 8000, NULL, &h, 0xb2);
        Sleep(100);
    }
    printf("[client] sent %d, received %ld packets (%ld bytes), still connected=%ld\n", sent, g_rx, g_rx_bytes, g_connected);
    IDirectPlay8Client_Close(g_cli, 0);
    IDirectPlay8Client_Release(g_cli);
    Sleep(500);
    return g_rx > 0 ? 0 : 4;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, MAX_PATH);
    *strrchr(path, '\\') = 0;
    strcat(path, "\\thnet.dll");
    HMODULE h = LoadLibraryA(path);
    if (!h) { printf("can't load %s (%lu)\n", path, GetLastError()); return 1; }
    Create = (PFN_Create)GetProcAddress(h, "THNet_CoCreateInstance");
    if (!Create) { printf("no THNet_CoCreateInstance export\n"); return 1; }
    Sleep(300);  /* let the worker init Steam */
    if (argc >= 2 && !strcmp(argv[1], "server")) return run_server();
    if (argc >= 2 && !strcmp(argv[1], "client")) {
        int secs = argc >= 4 ? atoi(argv[3]) : 5;
        g_quiet = 0;
        return run_client(argc >= 3 ? argv[2] : "", secs);
    }
    printf("usage: dptest server | dptest client [host] [seconds]\n");
    return 1;
}
