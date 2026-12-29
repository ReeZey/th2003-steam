/* Trophy Hunter 2003 - DirectPlay 8 replacement over Steam (and plain UDP).
 * Shared declarations. */
#ifndef TH_COMMON_H
#define TH_COMMON_H

#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <objbase.h>
#include <dplay8.h>
#include <dpaddr.h>
#include <stdint.h>
#include <stdbool.h>

/* ---- config / log (main.c) ---- */
typedef struct {
    int steam;          /* use Steam (lobbies + P2P) */
    int udp;            /* use plain UDP (LAN broadcast + direct IP) */
    int lobby_type;     /* 0 private, 1 friends only, 2 public */
    int port;           /* default UDP host port */
    int log;            /* 0 off, 1 events, 2 verbose (every packet) */
    int appid;          /* Steam app id to init with */
    int nocd;           /* skip the CD-ROM check */
    int clipcursor;     /* keep the OS cursor inside the game window while it's in front */
} Config;
extern Config g_cfg;
extern char g_dir[MAX_PATH]; /* folder of the game exe, with trailing backslash */

void th_log(int level, const char *fmt, ...);
#define LOG(...)  th_log(1, __VA_ARGS__)
#define LOGV(...) th_log(2, __VA_ARGS__)

/* ---- peers ---- */
enum { PEER_NONE = 0, PEER_UDP = 1, PEER_STEAM = 2 };
typedef struct {
    int kind;
    uint64_t sid;               /* PEER_STEAM */
    struct sockaddr_in sin;     /* PEER_UDP */
} Peer;

bool peer_eq(const Peer *a, const Peer *b);
/* "S7656119..." for Steam, dotted IP for UDP. buf >= 64 chars. */
void peer_host_string(const Peer *p, char *buf, int cap);
/* Parse a DirectPlay hostname (+port) into a peer. Resolves DNS for UDP. */
bool peer_from_host(const char *host, DWORD port, Peer *out);

/* ---- address object (addr.c) ---- */
typedef struct DPAddr {
    IDirectPlay8AddressVtbl *lpVtbl;
    LONG ref;
    GUID sp;     int has_sp;
    GUID device; int has_device;
    WCHAR host[256]; int has_host;
    DWORD port;  int has_port;
} DPAddr;

HRESULT addr_create(REFIID iid, void **ppv);
DPAddr *addr_new(void);
DPAddr *addr_from_peer(const Peer *p, DWORD port);
/* Read hostname/port out of an address that came from our own CoCreateInstance. */
bool addr_get_host_a(IDirectPlay8Address *a, char *buf, int cap);
DWORD addr_get_port(IDirectPlay8Address *a);

/* ---- DirectPlay objects (dplay.c) ---- */
HRESULT client_create(REFIID iid, void **ppv);
HRESULT server_create(REFIID iid, void **ppv);

/* ---- network core (net.c) ---- */
void net_start(void);              /* starts the worker thread (from DllMain) */
DWORD net_worker_thread_id(void);

/* ---- Steam (steam.c) ---- */
bool steam_init(void);             /* worker thread only */
bool steam_ok(void);
uint64_t steam_my_id(void);
void steam_pump(void);             /* worker thread: run callbacks */
bool steam_send(uint64_t to, int channel, bool reliable, const void *data, int len);
/* Receive one message on channel. Returns length, -1 if none. */
int  steam_recv(int channel, uint64_t *from, void *buf, int cap);
void steam_accept(uint64_t from);
void steam_close_session(uint64_t peer);
void steam_shutdown(void);
/* rich presence for friends-list "Join Game"; host 0 clears it */
void steam_set_presence(uint64_t host, const char *status);

/* lobbies */
void steam_lobby_create(void *owner_tag, int max_members);
void steam_lobby_set(void *owner_tag, const char *key, const char *val);
void steam_lobby_leave(void *owner_tag);
void steam_lobby_request_list(const char *app_guid);

/* Hooks the Steam layer calls back into net.c (worker thread). */
void net_on_lobby_found(uint64_t lobby, const char *app, const char *inst, const char *name,
                        uint64_t owner, int maxp, int curp, const char *info_hex, int port);
void net_on_steam_session_request(uint64_t from);
void net_on_steam_session_failed(uint64_t from);
/* A friend clicked "Join Game" / accepted an invite: host is "S<steamid>" or an IP[:port]. */
void net_on_join_request(const char *host);

/* ---- restart into a server (main.c) ---- */
bool th_is_dedicated(void);
/* Starts a fresh TH2003.exe with -connect:<host> and ends this process. Returns only on failure. */
void th_relaunch_connect(const char *host);

/* ---- helpers ---- */
void guid_to_str(const GUID *g, char *out); /* 37 bytes */
bool guid_from_str(const char *s, GUID *g);
void hex_encode(const uint8_t *d, int n, char *out);
int  hex_decode(const char *s, uint8_t *out, int cap);

#endif
