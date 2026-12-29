/* IDirectPlay8Client / IDirectPlay8Server replacement, wire protocol and network worker.
 *
 * Transports: Steam (ISteamNetworkingMessages, peers named "S<steamid64>") and plain UDP
 * (IPv4 peers, LAN broadcast discovery). Server discovery over Steam uses lobbies.
 *
 * Threading: callbacks into the game are only made from the worker thread (or from Close on
 * the caller's thread, as DirectPlay does). No lock of ours is held while calling the game,
 * except cb_cs, which only exists so Close can wait for an in-flight callback to finish. */
#include "common.h"
#include <stdio.h>

static const GUID IID_DP8Client = {0x5102dacd,0x241b,0x11d3,{0xae,0xa7,0x00,0x60,0x97,0xb0,0x14,0x11}};
static const GUID IID_DP8Server = {0x5102dace,0x241b,0x11d3,{0xae,0xa7,0x00,0x60,0x97,0xb0,0x14,0x11}};

#define MAX_PLAYERS     64
#define DPNID_SERVER    0x00200001
#define PING_MS         1000
#define TIMEOUT_MS      20000
#define CONNECT_TIMEOUT 15000
#define ENUM_UDP_MS     1000
#define ENUM_STEAM_MS   4000
#define LOBBY_SET_MS    1000
#define CH_CTRL 0
#define CH_DATA 1

enum { M_ENUM_Q = 1, M_ENUM_R, M_CONN_REQ, M_CONN_ACK, M_DATA, M_BYE, M_PING, M_INFO };

/* ------------------------------------------------------------------ */
/* object                                                              */

typedef struct Player {
    int used;
    DPNID id;
    Peer peer;
    void *ctx;
    DWORD nonce;
    DWORD last_rx, last_ping;
    int destroy_reason;      /* nonzero: worker must fire DESTROY_PLAYER and free */
} Player;

typedef struct Obj {
    void *vtbl;
    LONG ref;                /* internal: game holder + registry + worker snapshots */
    LONG ext;                /* COM references held by the game */
    int is_server;
    PFNDPNMESSAGEHANDLER cb;
    void *cb_ctx;
    volatile LONG closing;
    CRITICAL_SECTION lock;   /* state */
    CRITICAL_SECTION cb_cs;  /* held while a callback runs */
    SOCKET sock;
    struct Obj *next;

    /* server */
    int hosting;
    GUID app, inst;
    WCHAR session[128];
    DWORD max_players;
    uint8_t *info; int info_len; DWORD info_ver;
    DWORD lobby_info_ver; DWORD lobby_last_set; int lobby_made;
    Player players[MAX_PLAYERS];
    DPNID next_id;
    int udp_port;

    /* client: enumeration */
    int enum_active;
    DPNHANDLE enum_handle;
    void *enum_ctx;
    GUID enum_app;
    int enum_broadcast;
    Peer enum_target;
    DWORD enum_last_udp, enum_last_steam, enum_sent_at;

    /* client: connection */
    int conn_state;          /* 0 idle, 1 connecting, 2 connected, 3 dead */
    Peer server;
    DWORD conn_nonce;
    DPNHANDLE conn_handle;
    void *conn_ctx;
    uint8_t *conn_data; int conn_len;
    GUID conn_app;
    DWORD conn_start, conn_last_send;
    DPNID local_id;
    DWORD srv_last_rx, srv_last_ping;
    uint8_t *srv_info; int srv_info_len; DWORD srv_info_ver;
} Obj;

static CRITICAL_SECTION g_reg;
static Obj *g_objs;
static LONG g_next_handle = 0x100;
static DWORD g_worker_tid;
static HANDLE g_worker;

DWORD net_worker_thread_id(void) { return g_worker_tid; }

static DPNHANDLE new_handle(void) { return (DPNHANDLE)InterlockedIncrement(&g_next_handle); }

static void obj_addref(Obj *o) { InterlockedIncrement(&o->ref); }
static ULONG obj_ext_addref(Obj *o);
static ULONG obj_ext_release(Obj *o);
static void obj_free(Obj *o)
{
    LOG("%s %p freed", o->is_server ? "server" : "client", (void *)o);
    if (o->sock != INVALID_SOCKET) closesocket(o->sock);
    free(o->info); free(o->conn_data); free(o->srv_info);
    DeleteCriticalSection(&o->lock);
    DeleteCriticalSection(&o->cb_cs);
    HeapFree(GetProcessHeap(), 0, o);
}
static ULONG obj_release(Obj *o)
{
    LONG r = InterlockedDecrement(&o->ref);
    if (r == 0) obj_free(o);
    return r;
}

static void reg_add(Obj *o)
{
    EnterCriticalSection(&g_reg);
    o->next = g_objs; g_objs = o;
    obj_addref(o);
    LeaveCriticalSection(&g_reg);
}
static void reg_remove(Obj *o)
{
    int found = 0;
    EnterCriticalSection(&g_reg);
    for (Obj **pp = &g_objs; *pp; pp = &(*pp)->next)
        if (*pp == o) { *pp = o->next; found = 1; break; }
    LeaveCriticalSection(&g_reg);
    if (found) obj_release(o);
}

static HRESULT fire(Obj *o, DWORD id, void *msg)
{
    HRESULT hr = S_OK;
    EnterCriticalSection(&o->cb_cs);
    if (!o->closing && o->cb) hr = o->cb(o->cb_ctx, id, msg);
    LeaveCriticalSection(&o->cb_cs);
    return hr;
}

/* ------------------------------------------------------------------ */
/* packets                                                             */

typedef struct { uint8_t *p; int n, cap; } W;
static void w_init(W *w, uint8_t *buf, int cap, int type) { w->p = buf; w->cap = cap; w->n = 0; buf[0] = 'T'; buf[1] = 'H'; buf[2] = (uint8_t)type; w->n = 3; }
static void w_bytes(W *w, const void *d, int n) { if (w->n + n <= w->cap) { memcpy(w->p + w->n, d, n); } w->n += n; }
static void w_u32(W *w, uint32_t v) { w_bytes(w, &v, 4); }
static void w_u16(W *w, uint16_t v) { w_bytes(w, &v, 2); }
static void w_guid(W *w, const GUID *g) { w_bytes(w, g, 16); }

typedef struct { const uint8_t *p; int n, off; int ok; } R;
static void r_init(R *r, const uint8_t *p, int n) { r->p = p; r->n = n; r->off = 3; r->ok = 1; }
static const uint8_t *r_bytes(R *r, int n) { if (n < 0 || r->off + n > r->n) { r->ok = 0; return NULL; } const uint8_t *q = r->p + r->off; r->off += n; return q; }
static uint32_t r_u32(R *r) { const uint8_t *q = r_bytes(r, 4); uint32_t v = 0; if (q) memcpy(&v, q, 4); return v; }
static uint16_t r_u16(R *r) { const uint8_t *q = r_bytes(r, 2); uint16_t v = 0; if (q) memcpy(&v, q, 2); return v; }
static void r_guid(R *r, GUID *g) { const uint8_t *q = r_bytes(r, 16); if (q) memcpy(g, q, 16); else memset(g, 0, 16); }

static bool send_to(Obj *o, const Peer *to, int ch, bool reliable, const uint8_t *buf, int len)
{
    if (to->kind == PEER_UDP) {
        if (o->sock == INVALID_SOCKET) return false;
        return sendto(o->sock, (const char *)buf, len, 0, (const struct sockaddr *)&to->sin, sizeof to->sin) == len;
    }
    if (to->kind == PEER_STEAM) return steam_send(to->sid, ch, reliable, buf, len);
    return false;
}

static void send_simple(Obj *o, const Peer *to, int type, uint32_t v, bool reliable)
{
    uint8_t buf[16]; W w; w_init(&w, buf, sizeof buf, type); w_u32(&w, v);
    send_to(o, to, reliable ? CH_CTRL : CH_DATA, reliable, buf, w.n);
}

static SOCKET make_udp_socket(int port, int tries, int *bound_port)
{
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return s;
    BOOL yes = TRUE;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char *)&yes, sizeof yes);
    u_long nb = 1; ioctlsocket(s, FIONBIO, &nb);
    int bufsz = 1 << 20;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&bufsz, sizeof bufsz);
    for (int i = 0; i < tries; i++) {
        struct sockaddr_in a = {0};
        a.sin_family = AF_INET;
        a.sin_port = htons((u_short)(port ? port + i : 0));
        if (bind(s, (struct sockaddr *)&a, sizeof a) == 0) {
            int len = sizeof a;
            getsockname(s, (struct sockaddr *)&a, &len);
            if (bound_port) *bound_port = ntohs(a.sin_port);
            return s;
        }
        if (!port) break;
    }
    closesocket(s);
    return INVALID_SOCKET;
}

/* ------------------------------------------------------------------ */
/* server side                                                         */

static Player *find_player_by_peer(Obj *o, const Peer *p)
{
    for (int i = 0; i < MAX_PLAYERS; i++)
        if (o->players[i].used && !o->players[i].destroy_reason && peer_eq(&o->players[i].peer, p)) return &o->players[i];
    return NULL;
}
static Player *find_player_by_id(Obj *o, DPNID id)
{
    for (int i = 0; i < MAX_PLAYERS; i++)
        if (o->players[i].used && !o->players[i].destroy_reason && o->players[i].id == id) return &o->players[i];
    return NULL;
}
static int player_count(Obj *o)
{
    int n = 0;
    for (int i = 0; i < MAX_PLAYERS; i++) if (o->players[i].used && !o->players[i].destroy_reason) n++;
    return n;
}

static int build_enum_response(Obj *o, uint8_t *buf, int cap)
{
    W w; w_init(&w, buf, cap, M_ENUM_R);
    EnterCriticalSection(&o->lock);
    w_guid(&w, &o->app);
    w_guid(&w, &o->inst);
    w_u32(&w, o->max_players);
    w_u32(&w, player_count(o) + 1);
    int nl = lstrlenW(o->session);
    w_u16(&w, (uint16_t)nl);
    w_bytes(&w, o->session, nl * 2);
    w_u32(&w, o->info_len);
    w_bytes(&w, o->info, o->info_len);
    w_u32(&w, o->udp_port);
    LeaveCriticalSection(&o->lock);
    return w.n <= cap ? w.n : 0;
}

static void send_info(Obj *o, const Peer *to)
{
    static uint8_t buf[65536];   /* worker thread only */
    W w; w_init(&w, buf, sizeof buf, M_INFO);
    EnterCriticalSection(&o->lock);
    w_u32(&w, o->info_ver);
    w_u32(&w, o->info_len);
    w_bytes(&w, o->info, o->info_len);
    LeaveCriticalSection(&o->lock);
    if (w.n <= (int)sizeof buf) send_to(o, to, CH_CTRL, true, buf, w.n);
}

static void server_send_ack(Obj *o, const Peer *to, DWORD nonce, HRESULT hr, DPNID id)
{
    static uint8_t buf[65536];
    W w; w_init(&w, buf, sizeof buf, M_CONN_ACK);
    w_u32(&w, nonce); w_u32(&w, (uint32_t)hr); w_u32(&w, id);
    EnterCriticalSection(&o->lock);
    w_u32(&w, o->info_ver);
    w_u32(&w, o->info_len);
    w_bytes(&w, o->info, o->info_len);
    LeaveCriticalSection(&o->lock);
    if (w.n <= (int)sizeof buf) send_to(o, to, CH_CTRL, true, buf, w.n);
}

static void server_handle_conn_req(Obj *o, const Peer *from, R *r)
{
    GUID app; r_guid(r, &app);
    DWORD nonce = r_u32(r);
    DWORD dlen = r_u32(r);
    const uint8_t *data = r_bytes(r, dlen);
    if (!r->ok) return;
    char host[64]; peer_host_string(from, host, sizeof host);

    EnterCriticalSection(&o->lock);
    Player *existing = find_player_by_peer(o, from);
    if (existing && existing->nonce == nonce) {          /* retransmit: ack again */
        DPNID id = existing->id;
        existing->last_rx = GetTickCount();
        LeaveCriticalSection(&o->lock);
        server_send_ack(o, from, nonce, S_OK, id);
        return;
    }
    if (existing) existing->destroy_reason = DPNDESTROYPLAYERREASON_CONNECTIONLOST; /* reconnect */
    int hosting = o->hosting;
    int same_app = IsEqualGUID(&app, &o->app);
    int full = o->max_players && (DWORD)(player_count(o) + 1) >= o->max_players;
    LeaveCriticalSection(&o->lock);

    if (!hosting || !same_app || full) {
        LOG("server: rejecting %s (hosting=%d same_app=%d full=%d)", host, hosting, same_app, full);
        server_send_ack(o, from, nonce, full ? DPNERR_SESSIONFULL : DPNERR_INVALIDAPPLICATION, 0);
        return;
    }

    DPAddr *paddr = addr_from_peer(from, from->kind == PEER_UDP ? ntohs(from->sin.sin_port) : (DWORD)g_cfg.port);
    DPAddr *daddr = addr_new();
    DPNMSG_INDICATE_CONNECT ic = {0};
    ic.dwSize = sizeof ic;
    ic.pvUserConnectData = (void *)data;
    ic.dwUserConnectDataSize = dlen;
    ic.pAddressPlayer = (IDirectPlay8Address *)paddr;
    ic.pAddressDevice = (IDirectPlay8Address *)daddr;
    HRESULT hr = fire(o, DPN_MSGID_INDICATE_CONNECT, &ic);
    IDirectPlay8Address_Release((IDirectPlay8Address *)paddr);
    IDirectPlay8Address_Release((IDirectPlay8Address *)daddr);
    if (FAILED(hr)) {
        LOG("server: game rejected %s (hr=%08lx)", host, hr);
        server_send_ack(o, from, nonce, DPNERR_HOSTREJECTEDCONNECTION, 0);
        return;
    }

    EnterCriticalSection(&o->lock);
    Player *p = NULL;
    for (int i = 0; i < MAX_PLAYERS; i++) if (!o->players[i].used) { p = &o->players[i]; break; }
    if (!p) {
        LeaveCriticalSection(&o->lock);
        DPNMSG_INDICATED_CONNECT_ABORTED ab = { sizeof ab, ic.pvPlayerContext };
        fire(o, DPN_MSGID_INDICATED_CONNECT_ABORTED, &ab);
        server_send_ack(o, from, nonce, DPNERR_SESSIONFULL, 0);
        return;
    }
    memset(p, 0, sizeof *p);
    p->used = 1;
    p->id = o->next_id++;
    p->peer = *from;
    p->ctx = ic.pvPlayerContext;
    p->nonce = nonce;
    p->last_rx = p->last_ping = GetTickCount();
    DPNID id = p->id;
    LeaveCriticalSection(&o->lock);

    DPNMSG_CREATE_PLAYER cp = { sizeof cp, id, ic.pvPlayerContext };
    fire(o, DPN_MSGID_CREATE_PLAYER, &cp);
    EnterCriticalSection(&o->lock);
    if (p->used && p->id == id) p->ctx = cp.pvPlayerContext;
    LeaveCriticalSection(&o->lock);
    LOG("server: player %08lx connected from %s", id, host);
    server_send_ack(o, from, nonce, S_OK, id);
}

static void server_handle(Obj *o, const Peer *from, const uint8_t *buf, int len)
{
    R r; r_init(&r, buf, len);
    int type = buf[2];
    char host[64];

    if (type == M_ENUM_Q) {
        GUID app; r_guid(&r, &app);
        uint8_t out[65536];
        if (!o->hosting || (r.ok && !IsEqualGUID(&app, &GUID_NULL) && !IsEqualGUID(&app, &o->app))) return;
        int n = build_enum_response(o, out, sizeof out);
        if (n) send_to(o, from, CH_CTRL, from->kind == PEER_STEAM, out, n);
        peer_host_string(from, host, sizeof host);
        LOGV("server: enum query from %s answered", host);
        return;
    }
    if (type == M_CONN_REQ) { server_handle_conn_req(o, from, &r); return; }

    EnterCriticalSection(&o->lock);
    Player *p = find_player_by_peer(o, from);
    if (!p) { LeaveCriticalSection(&o->lock); return; }
    p->last_rx = GetTickCount();
    DPNID id = p->id; void *ctx = p->ctx;
    if (type == M_BYE) p->destroy_reason = DPNDESTROYPLAYERREASON_NORMAL;
    int need_info = 0;
    if (type == M_PING) { DWORD v = r_u32(&r); need_info = r.ok && v != o->info_ver; }
    LeaveCriticalSection(&o->lock);

    if (type == M_DATA) {
        DPNMSG_RECEIVE rc = {0};
        rc.dwSize = sizeof rc;
        rc.dpnidSender = id;
        rc.pvPlayerContext = ctx;
        rc.pReceiveData = (PBYTE)buf + 3;
        rc.dwReceiveDataSize = len - 3;
        rc.hBufferHandle = 0;
        fire(o, DPN_MSGID_RECEIVE, &rc);
    } else if (need_info) {
        send_info(o, from);
    }
}

static void server_tick(Obj *o, DWORD now)
{
    Player dead[MAX_PLAYERS]; int ndead = 0;
    Peer ping_to[MAX_PLAYERS]; int nping = 0;
    DWORD ver;

    EnterCriticalSection(&o->lock);
    ver = o->info_ver;
    for (int i = 0; i < MAX_PLAYERS; i++) {
        Player *p = &o->players[i];
        if (!p->used) continue;
        if (!p->destroy_reason && now - p->last_rx > TIMEOUT_MS) {
            p->destroy_reason = DPNDESTROYPLAYERREASON_CONNECTIONLOST;
            LOG("server: player %08lx timed out", p->id);
        }
        if (p->destroy_reason) { dead[ndead++] = *p; p->used = 0; continue; }
        if (now - p->last_ping >= PING_MS) { p->last_ping = now; ping_to[nping++] = p->peer; }
    }
    LeaveCriticalSection(&o->lock);

    for (int i = 0; i < nping; i++) send_simple(o, &ping_to[i], M_PING, ver, false);
    for (int i = 0; i < ndead; i++) {
        if (dead[i].destroy_reason != DPNDESTROYPLAYERREASON_NORMAL) {
            send_simple(o, &dead[i].peer, M_BYE, dead[i].destroy_reason, true);
        }
        if (dead[i].peer.kind == PEER_STEAM) steam_close_session(dead[i].peer.sid);
        DPNMSG_DESTROY_PLAYER dp = { sizeof dp, dead[i].id, dead[i].ctx, (DWORD)dead[i].destroy_reason };
        LOG("server: player %08lx destroyed (reason %d)", dead[i].id, dead[i].destroy_reason);
        fire(o, DPN_MSGID_DESTROY_PLAYER, &dp);
    }

    /* Steam lobby: advertise the server */
    if (o->hosting && steam_ok() && g_cfg.lobby_type > 0) {
        if (!o->lobby_made) {
            o->lobby_made = 1;
            char s[64], name[256];
            steam_lobby_create(o, o->max_players ? (int)o->max_players : 32);
            guid_to_str(&o->app, s);  steam_lobby_set(o, "app", s);
            guid_to_str(&o->inst, s); steam_lobby_set(o, "inst", s);
            snprintf(s, sizeof s, "%llu", (unsigned long long)steam_my_id()); steam_lobby_set(o, "owner", s);
            WideCharToMultiByte(CP_UTF8, 0, o->session, -1, name, sizeof name, NULL, NULL);
            steam_lobby_set(o, "name", name);
            snprintf(s, sizeof s, "%lu", o->max_players); steam_lobby_set(o, "max", s);
            steam_lobby_set(o, "th2003", "1");
            o->lobby_info_ver = (DWORD)-1;
        }
        if (o->lobby_info_ver != ver && now - o->lobby_last_set >= LOBBY_SET_MS) {
            char *hex; char s[32];
            EnterCriticalSection(&o->lock);
            hex = malloc(o->info_len * 2 + 1);
            if (hex) hex_encode(o->info, o->info_len, hex);
            int cur = player_count(o) + 1;
            LeaveCriticalSection(&o->lock);
            if (hex) { steam_lobby_set(o, "info", hex); free(hex); }
            snprintf(s, sizeof s, "%d", cur); steam_lobby_set(o, "cur", s);
            o->lobby_info_ver = ver;
            o->lobby_last_set = now;
        }
    }
}

/* ------------------------------------------------------------------ */
/* client side                                                         */

static void fire_enum_response(Obj *o, const Peer *from, DWORD port, const GUID *app, const GUID *inst,
                               DWORD maxp, DWORD curp, const WCHAR *name, const void *data, DWORD dlen, DWORD rtt)
{
    DPN_APPLICATION_DESC ad = {0};
    WCHAR namebuf[128];
    lstrcpynW(namebuf, name, 128);
    ad.dwSize = sizeof ad;
    ad.dwFlags = DPNSESSION_CLIENT_SERVER;
    ad.guidInstance = *inst;
    ad.guidApplication = *app;
    ad.dwMaxPlayers = maxp;
    ad.dwCurrentPlayers = curp;
    ad.pwszSessionName = namebuf;

    DPAddr *sender = addr_from_peer(from, port);
    DPAddr *device = addr_new();
    DPNMSG_ENUM_HOSTS_RESPONSE m = {0};
    m.dwSize = sizeof m;
    m.pAddressSender = (IDirectPlay8Address *)sender;
    m.pAddressDevice = (IDirectPlay8Address *)device;
    m.pApplicationDescription = &ad;
    m.pvResponseData = (void *)data;
    m.dwResponseDataSize = dlen;
    m.pvUserContext = o->enum_ctx;
    m.dwRoundTripLatencyMS = rtt;
    fire(o, DPN_MSGID_ENUM_HOSTS_RESPONSE, &m);
    IDirectPlay8Address_Release((IDirectPlay8Address *)sender);
    IDirectPlay8Address_Release((IDirectPlay8Address *)device);
}

static void client_handle(Obj *o, const Peer *from, const uint8_t *buf, int len)
{
    R r; r_init(&r, buf, len);
    int type = buf[2];

    if (type == M_ENUM_R) {
        if (!o->enum_active) return;
        GUID app, inst; r_guid(&r, &app); r_guid(&r, &inst);
        DWORD maxp = r_u32(&r), curp = r_u32(&r);
        int nl = r_u16(&r);
        const uint8_t *nm = r_bytes(&r, nl * 2);
        DWORD dlen = r_u32(&r);
        const uint8_t *data = r_bytes(&r, dlen);
        DWORD port = r_u32(&r);
        if (!r.ok) return;
        if (!IsEqualGUID(&o->enum_app, &GUID_NULL) && !IsEqualGUID(&app, &o->enum_app)) return;
        WCHAR name[128];
        if (nl > 127) nl = 127;
        memcpy(name, nm, nl * 2); name[nl] = 0;
        if (from->kind == PEER_STEAM) port = g_cfg.port;
        else if (!port) port = ntohs(from->sin.sin_port);
        Peer src = *from;
        DWORD rtt = GetTickCount() - o->enum_sent_at;
        fire_enum_response(o, &src, port, &app, &inst, maxp, curp, name, data, dlen, rtt);
        return;
    }

    if (!peer_eq(from, &o->server)) return;

    EnterCriticalSection(&o->lock);
    int state = o->conn_state;
    o->srv_last_rx = GetTickCount();
    LeaveCriticalSection(&o->lock);

    if (type == M_CONN_ACK && state == 1) {
        DWORD nonce = r_u32(&r);
        HRESULT hr = (HRESULT)r_u32(&r);
        DPNID id = r_u32(&r);
        DWORD ver = r_u32(&r);
        DWORD ilen = r_u32(&r);
        const uint8_t *info = r_bytes(&r, ilen);
        if (!r.ok || nonce != o->conn_nonce) return;
        EnterCriticalSection(&o->lock);
        if (SUCCEEDED(hr)) {
            o->conn_state = 2;
            o->local_id = id;
            free(o->srv_info);
            o->srv_info = malloc(ilen ? ilen : 1);
            if (o->srv_info) { memcpy(o->srv_info, info, ilen); o->srv_info_len = ilen; o->srv_info_ver = ver; }
        } else {
            o->conn_state = 3;
        }
        DPNHANDLE h = o->conn_handle; void *ctx = o->conn_ctx;
        LeaveCriticalSection(&o->lock);
        LOG("client: connect result %08lx (local id %08lx)", hr, id);
        DPNMSG_CONNECT_COMPLETE cc = {0};
        cc.dwSize = sizeof cc;
        cc.hAsyncOp = h;
        cc.pvUserContext = ctx;
        cc.hResultCode = hr;
        cc.dpnidLocal = id;
        fire(o, DPN_MSGID_CONNECT_COMPLETE, &cc);
        return;
    }
    if (state != 2) return;

    if (type == M_DATA) {
        DPNMSG_RECEIVE rc = {0};
        rc.dwSize = sizeof rc;
        rc.dpnidSender = DPNID_SERVER;
        rc.pReceiveData = (PBYTE)buf + 3;
        rc.dwReceiveDataSize = len - 3;
        fire(o, DPN_MSGID_RECEIVE, &rc);
    } else if (type == M_INFO) {
        DWORD ver = r_u32(&r);
        DWORD ilen = r_u32(&r);
        const uint8_t *info = r_bytes(&r, ilen);
        if (!r.ok) return;
        uint8_t *copy = malloc(ilen ? ilen : 1);
        if (!copy) return;
        memcpy(copy, info, ilen);
        EnterCriticalSection(&o->lock);
        free(o->srv_info);
        o->srv_info = copy; o->srv_info_len = ilen; o->srv_info_ver = ver;
        LeaveCriticalSection(&o->lock);
    } else if (type == M_BYE) {
        EnterCriticalSection(&o->lock);
        o->conn_state = 3;
        LeaveCriticalSection(&o->lock);
        LOG("client: server closed the connection");
        DPNMSG_TERMINATE_SESSION ts = { sizeof ts, DPNERR_HOSTTERMINATEDSESSION, NULL, 0 };
        fire(o, DPN_MSGID_TERMINATE_SESSION, &ts);
    }
}

static void send_conn_req(Obj *o)
{
    uint8_t buf[65536];
    W w; w_init(&w, buf, sizeof buf, M_CONN_REQ);
    EnterCriticalSection(&o->lock);
    w_guid(&w, &o->conn_app);
    w_u32(&w, o->conn_nonce);
    w_u32(&w, o->conn_len);
    w_bytes(&w, o->conn_data, o->conn_len);
    Peer to = o->server;
    LeaveCriticalSection(&o->lock);
    if (w.n <= (int)sizeof buf) send_to(o, &to, CH_CTRL, true, buf, w.n);
}

static void send_enum_query(Obj *o, const Peer *to)
{
    uint8_t buf[32]; W w; w_init(&w, buf, sizeof buf, M_ENUM_Q);
    w_guid(&w, &o->enum_app);
    send_to(o, to, CH_CTRL, to->kind == PEER_STEAM, buf, w.n);
}

static void client_tick(Obj *o, DWORD now)
{
    /* enumeration */
    if (o->enum_active) {
        if (now - o->enum_last_udp >= ENUM_UDP_MS) {
            o->enum_last_udp = now;
            o->enum_sent_at = now;
            if (o->enum_broadcast) {
                if (g_cfg.udp && o->sock != INVALID_SOCKET) {
                    static const char *targets[] = { "255.255.255.255", "127.0.0.1" };
                    for (int t = 0; t < 2; t++)
                        for (int k = 0; k < 4; k++) {
                            Peer p = {0};
                            p.kind = PEER_UDP;
                            p.sin.sin_family = AF_INET;
                            p.sin.sin_addr.s_addr = inet_addr(targets[t]);
                            p.sin.sin_port = htons((u_short)(g_cfg.port + k));
                            send_enum_query(o, &p);
                        }
                }
            } else {
                send_enum_query(o, &o->enum_target);
            }
        }
        if (o->enum_broadcast && steam_ok() && now - o->enum_last_steam >= ENUM_STEAM_MS) {
            o->enum_last_steam = now;
            char s[40]; guid_to_str(&o->enum_app, s);
            steam_lobby_request_list(s);
        }
    }

    /* connection */
    EnterCriticalSection(&o->lock);
    int state = o->conn_state;
    Peer srv = o->server;
    DWORD ver = o->srv_info_ver;
    LeaveCriticalSection(&o->lock);

    if (state == 1) {
        if (now - o->conn_start > CONNECT_TIMEOUT) {
            EnterCriticalSection(&o->lock);
            o->conn_state = 3;
            LeaveCriticalSection(&o->lock);
            LOG("client: connect timed out");
            DPNMSG_CONNECT_COMPLETE cc = {0};
            cc.dwSize = sizeof cc;
            cc.hAsyncOp = o->conn_handle;
            cc.pvUserContext = o->conn_ctx;
            cc.hResultCode = DPNERR_TIMEDOUT;
            fire(o, DPN_MSGID_CONNECT_COMPLETE, &cc);
        } else if (now - o->conn_last_send >= (srv.kind == PEER_STEAM ? 3000u : 500u)) {
            o->conn_last_send = now;
            send_conn_req(o);
        }
    } else if (state == 2) {
        if (now - o->srv_last_ping >= PING_MS) {
            o->srv_last_ping = now;
            send_simple(o, &srv, M_PING, ver, false);
        }
        if (now - o->srv_last_rx > TIMEOUT_MS) {
            EnterCriticalSection(&o->lock);
            o->conn_state = 3;
            LeaveCriticalSection(&o->lock);
            LOG("client: lost connection to server");
            DPNMSG_TERMINATE_SESSION ts = { sizeof ts, DPNERR_CONNECTIONLOST, NULL, 0 };
            fire(o, DPN_MSGID_TERMINATE_SESSION, &ts);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Steam -> objects                                                    */

void net_on_lobby_found(uint64_t lobby, const char *app, const char *inst, const char *name,
                        uint64_t owner, int maxp, int curp, const char *info_hex, int port)
{
    (void)lobby; (void)port;
    GUID g_app, g_inst;
    if (!guid_from_str(app, &g_app) || !guid_from_str(inst, &g_inst) || !owner) return;
    if (owner == steam_my_id()) return;   /* our own server */
    int ilen = info_hex ? (int)strlen(info_hex) / 2 : 0;
    uint8_t *info = malloc(ilen ? ilen : 1);
    if (!info) return;
    ilen = hex_decode(info_hex, info, ilen);
    WCHAR wname[128];
    MultiByteToWideChar(CP_UTF8, 0, name ? name : "", -1, wname, 128);
    Peer from = {0}; from.kind = PEER_STEAM; from.sid = owner;

    Obj *targets[16]; int n = 0;
    EnterCriticalSection(&g_reg);
    for (Obj *o = g_objs; o && n < 16; o = o->next)
        if (!o->is_server && !o->closing && o->enum_active && o->enum_broadcast &&
            (IsEqualGUID(&o->enum_app, &GUID_NULL) || IsEqualGUID(&o->enum_app, &g_app))) {
            obj_addref(o); targets[n++] = o;
        }
    LeaveCriticalSection(&g_reg);
    for (int i = 0; i < n; i++) {
        fire_enum_response(targets[i], &from, g_cfg.port, &g_app, &g_inst, maxp, curp, wname, info, ilen, 0);
        obj_release(targets[i]);
    }
    free(info);
}

void net_on_steam_session_request(uint64_t from)
{
    Peer p = {0}; p.kind = PEER_STEAM; p.sid = from;
    int ok = 0;
    EnterCriticalSection(&g_reg);
    for (Obj *o = g_objs; o; o = o->next) {
        if (o->closing) continue;
        if (o->is_server && o->hosting) ok = 1;
        if (!o->is_server && (o->conn_state == 1 || o->conn_state == 2) && peer_eq(&o->server, &p)) ok = 1;
        if (!o->is_server && o->enum_active) ok = 1;
    }
    LeaveCriticalSection(&g_reg);
    LOG("steam: session request from %llu -> %s", (unsigned long long)from, ok ? "accepted" : "ignored");
    if (ok) steam_accept(from);
}

void net_on_steam_session_failed(uint64_t from)
{
    LOG("steam: session with %llu failed", (unsigned long long)from);
}

void net_on_join_request(const char *host)
{
    if (th_is_dedicated()) { LOG("join request ignored: dedicated server"); return; }
    Peer want;
    if (!peer_from_host(host, 0, &want)) { LOG("join request: can't resolve '%s'", host); return; }
    if (want.kind == PEER_STEAM && want.sid == steam_my_id()) { LOG("join request for our own server - ignored"); return; }
    int already = 0;
    EnterCriticalSection(&g_reg);
    for (Obj *o = g_objs; o; o = o->next) {
        if (o->closing || o->is_server) continue;
        EnterCriticalSection(&o->lock);
        if ((o->conn_state == 1 || o->conn_state == 2) && peer_eq(&o->server, &want)) already = 1;
        LeaveCriticalSection(&o->lock);
    }
    LeaveCriticalSection(&g_reg);
    if (already) { LOG("join request: already on %s", host); return; }
    th_relaunch_connect(host);   /* returns only if the restart failed */
}

/* Friends-list "Join Game": advertise the server we host or play on (Steam servers only). */
static void update_presence(Obj **objs, int n)
{
    uint64_t host = 0;
    char status[128] = "";
    for (int i = 0; i < n && !host; i++) {
        Obj *o = objs[i];
        if (o->closing) continue;
        EnterCriticalSection(&o->lock);
        if (o->is_server && o->hosting) {
            char name[96];
            WideCharToMultiByte(CP_UTF8, 0, o->session, -1, name, sizeof name, NULL, NULL);
            host = steam_my_id();
            snprintf(status, sizeof status, "Hosting %s", name);
        } else if (!o->is_server && o->conn_state == 2 && o->server.kind == PEER_STEAM) {
            host = o->server.sid;
            snprintf(status, sizeof status, "Hunting online");
        }
        LeaveCriticalSection(&o->lock);
    }
    steam_set_presence(host, status);
}

static void route_steam_packet(uint64_t from, const uint8_t *buf, int len)
{
    if (len < 3 || buf[0] != 'T' || buf[1] != 'H') return;
    int type = buf[2];
    Peer p = {0}; p.kind = PEER_STEAM; p.sid = from;
    Obj *targets[16]; int n = 0;
    EnterCriticalSection(&g_reg);
    for (Obj *o = g_objs; o && n < 16; o = o->next) {
        if (o->closing) continue;
        int take = 0;
        if (o->is_server) {
            if (o->hosting && (type == M_ENUM_Q || type == M_CONN_REQ)) take = 1;
            else {
                EnterCriticalSection(&o->lock);
                take = find_player_by_peer(o, &p) != NULL;
                LeaveCriticalSection(&o->lock);
            }
        } else {
            if (type == M_ENUM_R) take = o->enum_active;
            else take = (o->conn_state == 1 || o->conn_state == 2) && peer_eq(&o->server, &p);
        }
        if (take) { obj_addref(o); targets[n++] = o; }
    }
    LeaveCriticalSection(&g_reg);
    for (int i = 0; i < n; i++) {
        if (targets[i]->is_server) server_handle(targets[i], &p, buf, len);
        else client_handle(targets[i], &p, buf, len);
        obj_release(targets[i]);
    }
}

/* ------------------------------------------------------------------ */
/* worker                                                              */

static DWORD WINAPI worker(LPVOID arg)
{
    (void)arg;
    WSADATA wd; WSAStartup(MAKEWORD(2, 2), &wd);
    if (g_cfg.steam) {
        if (steam_init()) LOG("steam: ready, my id %llu", (unsigned long long)steam_my_id());
        else LOG("steam: not available - only LAN/direct IP (UDP) will work");
    }
    static uint8_t buf[65536];
    DWORD last_presence = 0;
    for (;;) {
        if (steam_ok()) steam_pump();

        Obj *objs[32]; int n = 0;
        EnterCriticalSection(&g_reg);
        for (Obj *o = g_objs; o && n < 32; o = o->next) { obj_addref(o); objs[n++] = o; }
        LeaveCriticalSection(&g_reg);

        fd_set rd; FD_ZERO(&rd);
        int nsock = 0;
        for (int i = 0; i < n; i++)
            if (!objs[i]->closing && objs[i]->sock != INVALID_SOCKET) { FD_SET(objs[i]->sock, &rd); nsock++; }
        if (nsock) {
            struct timeval tv = { 0, 2000 };
            select(0, &rd, NULL, NULL, &tv);
        } else {
            Sleep(2);
        }

        for (int i = 0; i < n; i++) {
            Obj *o = objs[i];
            if (o->closing || o->sock == INVALID_SOCKET || !FD_ISSET(o->sock, &rd)) continue;
            for (int k = 0; k < 256; k++) {
                struct sockaddr_in sa; int sl = sizeof sa;
                int len = recvfrom(o->sock, (char *)buf, sizeof buf, 0, (struct sockaddr *)&sa, &sl);
                if (len < 0) break;   /* WSAEWOULDBLOCK or ICMP error */
                if (len < 3 || buf[0] != 'T' || buf[1] != 'H') continue;
                Peer p = {0}; p.kind = PEER_UDP; p.sin = sa;
                if (o->is_server) server_handle(o, &p, buf, len);
                else client_handle(o, &p, buf, len);
            }
        }

        if (steam_ok()) {
            for (int ch = 0; ch < 2; ch++)
                for (int k = 0; k < 512; k++) {
                    uint64_t from;
                    int len = steam_recv(ch, &from, buf, sizeof buf);
                    if (len < 0) break;
                    route_steam_packet(from, buf, len);
                }
        }

        DWORD now = GetTickCount();
        if (steam_ok() && now - last_presence >= 1000) { last_presence = now; update_presence(objs, n); }
        for (int i = 0; i < n; i++) {
            if (!objs[i]->closing) {
                if (objs[i]->is_server) server_tick(objs[i], now);
                else client_tick(objs[i], now);
            }
            obj_release(objs[i]);
        }
    }
    return 0;
}

void net_start(void)
{
    InitializeCriticalSection(&g_reg);
    g_worker = CreateThread(NULL, 0, worker, NULL, 0, &g_worker_tid);
}

/* ------------------------------------------------------------------ */
/* common COM bits                                                     */

static Obj *obj_new(int server, void *vtbl)
{
    Obj *o = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *o);
    if (!o) return NULL;
    o->vtbl = vtbl;
    o->ref = 1;
    o->is_server = server;
    o->sock = INVALID_SOCKET;
    o->next_id = 0x00300001;
    InitializeCriticalSection(&o->lock);
    InitializeCriticalSection(&o->cb_cs);
    return o;
}

#define OBJ(p) ((Obj *)(p))

static HRESULT obj_initialize(Obj *o, PVOID ctx, PFNDPNMESSAGEHANDLER pfn)
{
    if (o->cb) return DPNERR_ALREADYINITIALIZED;
    o->cb = pfn; o->cb_ctx = ctx;
    reg_add(o);
    LOG("%s %p initialized", o->is_server ? "server" : "client", (void *)o);
    return S_OK;
}

static void obj_close(Obj *o)
{
    if (InterlockedExchange(&o->closing, 1)) return;
    LOG("%s %p closing", o->is_server ? "server" : "client", (void *)o);
    EnterCriticalSection(&o->cb_cs);     /* wait for a callback in progress */

    if (o->is_server) {
        Player list[MAX_PLAYERS]; int n = 0;
        EnterCriticalSection(&o->lock);
        for (int i = 0; i < MAX_PLAYERS; i++) if (o->players[i].used) { list[n++] = o->players[i]; o->players[i].used = 0; }
        o->hosting = 0;
        LeaveCriticalSection(&o->lock);
        for (int i = 0; i < n; i++) {
            send_simple(o, &list[i].peer, M_BYE, DPNDESTROYPLAYERREASON_SESSIONTERMINATED, true);
            DPNMSG_DESTROY_PLAYER dp = { sizeof dp, list[i].id, list[i].ctx, DPNDESTROYPLAYERREASON_SESSIONTERMINATED };
            if (o->cb) o->cb(o->cb_ctx, DPN_MSGID_DESTROY_PLAYER, &dp);
        }
        if (o->lobby_made) steam_lobby_leave(o);
    } else {
        EnterCriticalSection(&o->lock);
        int state = o->conn_state;
        o->conn_state = 0;
        o->enum_active = 0;
        Peer srv = o->server;
        LeaveCriticalSection(&o->lock);
        if (state == 2 || state == 1) send_simple(o, &srv, M_BYE, 0, true);
    }
    LeaveCriticalSection(&o->cb_cs);
    reg_remove(o);
}

/* ------------------------------------------------------------------ */
/* IDirectPlay8Client                                                  */

static HRESULT WINAPI C_QueryInterface(IDirectPlay8Client *p, REFIID riid, void **ppv)
{
    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &IID_DP8Client)) { *ppv = p; obj_ext_addref(OBJ(p)); return S_OK; }
    *ppv = NULL; return E_NOINTERFACE;
}
static ULONG obj_ext_addref(Obj *o) { return InterlockedIncrement(&o->ext); }
static ULONG obj_ext_release(Obj *o)
{
    LONG r = InterlockedDecrement(&o->ext);
    if (r == 0) {
        if (o->cb && !o->closing) obj_close(o);   /* released without Close */
        obj_release(o);
    }
    return r;
}
static ULONG WINAPI C_AddRef(IDirectPlay8Client *p) { return obj_ext_addref(OBJ(p)); }
static ULONG WINAPI C_Release(IDirectPlay8Client *p) { return obj_ext_release(OBJ(p)); }
static HRESULT WINAPI C_Initialize(IDirectPlay8Client *p, PVOID ctx, PFNDPNMESSAGEHANDLER pfn, DWORD flags)
{ (void)flags; return obj_initialize(OBJ(p), ctx, pfn); }
static HRESULT WINAPI C_EnumServiceProviders(IDirectPlay8Client *p, const GUID *sp, const GUID *app, DPN_SERVICE_PROVIDER_INFO *buf, PDWORD cb, PDWORD n, DWORD f)
{ (void)p; (void)sp; (void)app; (void)buf; (void)f; *cb = 0; *n = 0; return S_OK; }

static HRESULT WINAPI C_EnumHosts(IDirectPlay8Client *p, PDPN_APPLICATION_DESC desc, IDirectPlay8Address *host, IDirectPlay8Address *dev,
                                  PVOID ud, DWORD uds, DWORD count, DWORD retry, DWORD timeout, PVOID ctx, DPNHANDLE *h, DWORD flags)
{
    (void)dev; (void)ud; (void)uds; (void)count; (void)retry; (void)timeout; (void)flags;
    Obj *o = OBJ(p);
    if (!o->cb) return DPNERR_UNINITIALIZED;
    char hs[256] = "";
    DWORD port = 0;
    if (host) { addr_get_host_a(host, hs, sizeof hs); port = addr_get_port(host); }
    Peer target = {0};
    int broadcast = hs[0] == 0;
    if (!broadcast && !peer_from_host(hs, port, &target)) { LOG("client: EnumHosts bad host '%s'", hs); return DPNERR_INVALIDHOSTADDRESS; }
    if ((broadcast && g_cfg.udp) || target.kind == PEER_UDP) {
        if (o->sock == INVALID_SOCKET) o->sock = make_udp_socket(0, 1, NULL);
    }
    EnterCriticalSection(&o->lock);
    o->enum_app = desc ? desc->guidApplication : GUID_NULL;
    o->enum_broadcast = broadcast;
    o->enum_target = target;
    o->enum_ctx = ctx;
    o->enum_handle = new_handle();
    o->enum_last_udp = o->enum_last_steam = GetTickCount() - 100000;
    o->enum_active = 1;
    if (h) *h = o->enum_handle;
    LeaveCriticalSection(&o->lock);
    LOG("client: EnumHosts %s%s", broadcast ? "(LAN broadcast + Steam lobbies)" : "host ", hs);
    return DPNSUCCESS_PENDING;
}

static HRESULT WINAPI C_CancelAsyncOperation(IDirectPlay8Client *p, DPNHANDLE h, DWORD flags)
{
    Obj *o = OBJ(p);
    EnterCriticalSection(&o->lock);
    int all = (flags & DPNCANCEL_ALL_OPERATIONS) != 0;
    if ((h == 0 && (all || (flags & DPNCANCEL_ENUM))) || (h && h == o->enum_handle)) o->enum_active = 0;
    if (((h == 0 && (all || (flags & DPNCANCEL_CONNECT))) || (h && h == o->conn_handle)) && o->conn_state == 1) o->conn_state = 3;
    LeaveCriticalSection(&o->lock);
    return S_OK;
}

static HRESULT WINAPI C_Connect(IDirectPlay8Client *p, const DPN_APPLICATION_DESC *desc, IDirectPlay8Address *host, IDirectPlay8Address *dev,
                                const DPN_SECURITY_DESC *sec, const DPN_SECURITY_CREDENTIALS *cred, const void *data, DWORD dlen,
                                void *ctx, DPNHANDLE *h, DWORD flags)
{
    (void)dev; (void)sec; (void)cred; (void)flags;
    Obj *o = OBJ(p);
    if (!o->cb) return DPNERR_UNINITIALIZED;
    if (o->conn_state == 1 || o->conn_state == 2) return DPNERR_ALREADYCONNECTED;
    char hs[256] = "";
    if (!host || !addr_get_host_a(host, hs, sizeof hs)) return DPNERR_INVALIDHOSTADDRESS;
    Peer srv;
    if (!peer_from_host(hs, addr_get_port(host), &srv)) { LOG("client: Connect: can't resolve '%s'", hs); return DPNERR_INVALIDHOSTADDRESS; }
    if (srv.kind == PEER_STEAM && !steam_ok()) { LOG("client: Connect to %s but Steam is not running", hs); return DPNERR_INVALIDHOSTADDRESS; }
    if (srv.kind == PEER_UDP && o->sock == INVALID_SOCKET) {
        o->sock = make_udp_socket(0, 1, NULL);
        if (o->sock == INVALID_SOCKET) return DPNERR_GENERIC;
    }
    uint8_t *copy = malloc(dlen ? dlen : 1);
    if (!copy) return E_OUTOFMEMORY;
    if (dlen) memcpy(copy, data, dlen);
    EnterCriticalSection(&o->lock);
    free(o->conn_data);
    o->conn_data = copy; o->conn_len = dlen;
    o->conn_app = desc ? desc->guidApplication : GUID_NULL;
    o->server = srv;
    o->conn_nonce = GetTickCount() ^ (DWORD)(uintptr_t)o ^ 0x5a5a1234;
    o->conn_handle = new_handle();
    o->conn_ctx = ctx;
    o->conn_start = GetTickCount();
    o->conn_last_send = o->conn_start - 100000;
    o->srv_last_rx = o->srv_last_ping = o->conn_start;
    o->conn_state = 1;
    if (h) *h = o->conn_handle;
    LeaveCriticalSection(&o->lock);
    LOG("client: Connect to %s (port %lu)", hs, addr_get_port(host));
    return DPNSUCCESS_PENDING;
}

static int gather(const DPN_BUFFER_DESC *bufs, DWORD n, uint8_t *out, int cap)
{
    int len = 3;
    for (DWORD i = 0; i < n; i++) {
        if (len + (int)bufs[i].dwBufferSize > cap) return -1;
        memcpy(out + len, bufs[i].pBufferData, bufs[i].dwBufferSize);
        len += bufs[i].dwBufferSize;
    }
    out[0] = 'T'; out[1] = 'H'; out[2] = M_DATA;
    return len;
}

static HRESULT WINAPI C_Send(IDirectPlay8Client *p, const DPN_BUFFER_DESC *bufs, DWORD n, DWORD timeout, void *ctx, DPNHANDLE *h, DWORD flags)
{
    (void)timeout; (void)ctx;
    Obj *o = OBJ(p);
    uint8_t pkt[65536];
    EnterCriticalSection(&o->lock);
    int state = o->conn_state; Peer srv = o->server;
    LeaveCriticalSection(&o->lock);
    if (state != 2) return DPNERR_NOCONNECTION;
    int len = gather(bufs, n, pkt, sizeof pkt);
    if (len < 0) return DPNERR_DATATOOLARGE;
    bool rel = (flags & DPNSEND_GUARANTEED) != 0;
    send_to(o, &srv, rel ? CH_CTRL : CH_DATA, rel, pkt, len);
    LOGV("client: send %d bytes", len - 3);
    if (h) *h = 0;
    return S_OK;
}

static HRESULT WINAPI C_GetSendQueueInfo(IDirectPlay8Client *p, DWORD *msgs, DWORD *bytes, DWORD f)
{ (void)p; (void)f; if (msgs) *msgs = 0; if (bytes) *bytes = 0; return S_OK; }
static HRESULT WINAPI C_GetApplicationDesc(IDirectPlay8Client *p, DPN_APPLICATION_DESC *d, DWORD *cb, DWORD f)
{ (void)p; (void)d; (void)cb; (void)f; return DPNERR_UNSUPPORTED; }
static HRESULT WINAPI C_SetClientInfo(IDirectPlay8Client *p, const DPN_PLAYER_INFO *i, PVOID ctx, DPNHANDLE *h, DWORD f)
{ (void)p; (void)i; (void)ctx; (void)f; if (h) *h = 0; return S_OK; }

static HRESULT WINAPI C_GetServerInfo(IDirectPlay8Client *p, DPN_PLAYER_INFO *info, DWORD *size, DWORD f)
{
    (void)f;
    Obj *o = OBJ(p);
    EnterCriticalSection(&o->lock);
    if (o->conn_state != 2) { LeaveCriticalSection(&o->lock); return DPNERR_NOCONNECTION; }
    DWORD need = sizeof(DPN_PLAYER_INFO) + o->srv_info_len;
    if (!info || *size < need) { *size = need; LeaveCriticalSection(&o->lock); return DPNERR_BUFFERTOOSMALL; }
    info->dwSize = sizeof(DPN_PLAYER_INFO);
    info->dwInfoFlags = o->srv_info_len ? DPNINFO_DATA : 0;
    info->pwszName = NULL;
    info->pvData = (BYTE *)info + sizeof(DPN_PLAYER_INFO);
    info->dwDataSize = o->srv_info_len;
    info->dwPlayerFlags = DPNPLAYER_HOST;
    if (o->srv_info_len) memcpy(info->pvData, o->srv_info, o->srv_info_len);
    *size = need;
    LeaveCriticalSection(&o->lock);
    return S_OK;
}

static HRESULT WINAPI C_GetServerAddress(IDirectPlay8Client *p, IDirectPlay8Address **a, DWORD f)
{
    (void)f;
    Obj *o = OBJ(p);
    if (o->conn_state != 2) return DPNERR_NOCONNECTION;
    *a = (IDirectPlay8Address *)addr_from_peer(&o->server, o->server.kind == PEER_UDP ? ntohs(o->server.sin.sin_port) : (DWORD)g_cfg.port);
    return *a ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI C_Close(IDirectPlay8Client *p, DWORD f) { (void)f; obj_close(OBJ(p)); return S_OK; }
static HRESULT WINAPI C_ReturnBuffer(IDirectPlay8Client *p, DPNHANDLE h, DWORD f) { (void)p; (void)h; (void)f; return S_OK; }
static HRESULT WINAPI C_GetCaps(IDirectPlay8Client *p, DPN_CAPS *c, DWORD f) { (void)p; (void)c; (void)f; return DPNERR_UNSUPPORTED; }
static HRESULT WINAPI C_SetCaps(IDirectPlay8Client *p, const DPN_CAPS *c, DWORD f) { (void)p; (void)c; (void)f; return S_OK; }
static HRESULT WINAPI C_SetSPCaps(IDirectPlay8Client *p, const GUID *sp, const DPN_SP_CAPS *c, DWORD f) { (void)p; (void)sp; (void)c; (void)f; return S_OK; }
static HRESULT WINAPI C_GetSPCaps(IDirectPlay8Client *p, const GUID *sp, DPN_SP_CAPS *c, DWORD f) { (void)p; (void)sp; (void)c; (void)f; return DPNERR_UNSUPPORTED; }
static HRESULT WINAPI C_GetConnectionInfo(IDirectPlay8Client *p, DPN_CONNECTION_INFO *c, DWORD f) { (void)p; (void)c; (void)f; return DPNERR_UNSUPPORTED; }
static HRESULT WINAPI C_RegisterLobby(IDirectPlay8Client *p, DPNHANDLE h, struct IDirectPlay8LobbiedApplication *l, DWORD f) { (void)p; (void)h; (void)l; (void)f; return S_OK; }

static IDirectPlay8ClientVtbl g_client_vtbl = {
    C_QueryInterface, C_AddRef, C_Release,
    C_Initialize, C_EnumServiceProviders, C_EnumHosts, C_CancelAsyncOperation, C_Connect, C_Send,
    C_GetSendQueueInfo, C_GetApplicationDesc, C_SetClientInfo, C_GetServerInfo, C_GetServerAddress,
    C_Close, C_ReturnBuffer, C_GetCaps, C_SetCaps, C_SetSPCaps, C_GetSPCaps, C_GetConnectionInfo, C_RegisterLobby,
};

HRESULT client_create(REFIID iid, void **ppv)
{
    Obj *o = obj_new(0, &g_client_vtbl);
    if (!o) return E_OUTOFMEMORY;
    HRESULT hr = C_QueryInterface((IDirectPlay8Client *)o, iid, ppv);
    if (FAILED(hr)) obj_release(o);
    return hr;
}

/* ------------------------------------------------------------------ */
/* IDirectPlay8Server                                                  */

static HRESULT WINAPI S_QueryInterface(IDirectPlay8Server *p, REFIID riid, void **ppv)
{
    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &IID_DP8Server)) { *ppv = p; obj_ext_addref(OBJ(p)); return S_OK; }
    *ppv = NULL; return E_NOINTERFACE;
}
static ULONG WINAPI S_AddRef(IDirectPlay8Server *p) { return obj_ext_addref(OBJ(p)); }
static ULONG WINAPI S_Release(IDirectPlay8Server *p) { return obj_ext_release(OBJ(p)); }
static HRESULT WINAPI S_Initialize(IDirectPlay8Server *p, PVOID ctx, PFNDPNMESSAGEHANDLER pfn, DWORD f) { (void)f; return obj_initialize(OBJ(p), ctx, pfn); }
static HRESULT WINAPI S_EnumServiceProviders(IDirectPlay8Server *p, const GUID *sp, const GUID *app, DPN_SERVICE_PROVIDER_INFO *buf, PDWORD cb, PDWORD n, DWORD f)
{ (void)p; (void)sp; (void)app; (void)buf; (void)f; *cb = 0; *n = 0; return S_OK; }
static HRESULT WINAPI S_CancelAsyncOperation(IDirectPlay8Server *p, DPNHANDLE h, DWORD f) { (void)p; (void)h; (void)f; return S_OK; }
static HRESULT WINAPI S_GetSendQueueInfo(IDirectPlay8Server *p, DPNID id, DWORD *msgs, DWORD *bytes, DWORD f)
{ (void)p; (void)id; (void)f; if (msgs) *msgs = 0; if (bytes) *bytes = 0; return S_OK; }

static HRESULT WINAPI S_GetApplicationDesc(IDirectPlay8Server *p, DPN_APPLICATION_DESC *d, DWORD *cb, DWORD f)
{
    (void)f;
    Obj *o = OBJ(p);
    DWORD nl = (lstrlenW(o->session) + 1) * 2;
    DWORD need = sizeof(DPN_APPLICATION_DESC) + nl;
    if (!d || *cb < need) { *cb = need; return DPNERR_BUFFERTOOSMALL; }
    memset(d, 0, sizeof *d);
    d->dwSize = sizeof *d;
    d->dwFlags = DPNSESSION_CLIENT_SERVER;
    d->guidInstance = o->inst;
    d->guidApplication = o->app;
    d->dwMaxPlayers = o->max_players;
    d->dwCurrentPlayers = player_count(o) + 1;
    d->pwszSessionName = (WCHAR *)((BYTE *)d + sizeof *d);
    memcpy(d->pwszSessionName, o->session, nl);
    *cb = need;
    return S_OK;
}

static HRESULT WINAPI S_SetServerInfo(IDirectPlay8Server *p, const DPN_PLAYER_INFO *info, PVOID ctx, DPNHANDLE *h, DWORD f)
{
    (void)ctx; (void)f;
    Obj *o = OBJ(p);
    if (h) *h = 0;
    if (!info || !(info->dwInfoFlags & DPNINFO_DATA)) return S_OK;
    uint8_t *copy = malloc(info->dwDataSize ? info->dwDataSize : 1);
    if (!copy) return E_OUTOFMEMORY;
    if (info->dwDataSize) memcpy(copy, info->pvData, info->dwDataSize);
    EnterCriticalSection(&o->lock);
    free(o->info);
    o->info = copy; o->info_len = info->dwDataSize;
    o->info_ver++;
    LeaveCriticalSection(&o->lock);
    LOGV("server: server info set (%lu bytes)", info->dwDataSize);
    return S_OK;
}

static HRESULT WINAPI S_GetClientInfo(IDirectPlay8Server *p, DPNID id, DPN_PLAYER_INFO *info, DWORD *size, DWORD f)
{
    (void)p; (void)id; (void)f;
    if (!info || *size < sizeof *info) { *size = sizeof *info; return DPNERR_BUFFERTOOSMALL; }
    memset(info, 0, sizeof *info);
    info->dwSize = sizeof *info;
    *size = sizeof *info;
    return S_OK;
}

static HRESULT WINAPI S_GetClientAddress(IDirectPlay8Server *p, DPNID id, IDirectPlay8Address **a, DWORD f)
{
    (void)f;
    Obj *o = OBJ(p);
    EnterCriticalSection(&o->lock);
    Player *pl = find_player_by_id(o, id);
    Peer peer = pl ? pl->peer : (Peer){0};
    LeaveCriticalSection(&o->lock);
    if (!pl) return DPNERR_INVALIDPLAYER;
    *a = (IDirectPlay8Address *)addr_from_peer(&peer, peer.kind == PEER_UDP ? ntohs(peer.sin.sin_port) : (DWORD)g_cfg.port);
    return *a ? S_OK : E_OUTOFMEMORY;
}

static HRESULT WINAPI S_GetLocalHostAddresses(IDirectPlay8Server *p, IDirectPlay8Address **a, DWORD *n, DWORD f)
{
    (void)f;
    Obj *o = OBJ(p);
    if (!a || *n < 1) { *n = 1; return DPNERR_BUFFERTOOSMALL; }
    Peer me = {0};
    if (steam_ok()) { me.kind = PEER_STEAM; me.sid = steam_my_id(); }
    else { me.kind = PEER_UDP; me.sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK); }
    a[0] = (IDirectPlay8Address *)addr_from_peer(&me, o->udp_port ? (DWORD)o->udp_port : (DWORD)g_cfg.port);
    *n = 1;
    return S_OK;
}

static HRESULT WINAPI S_SetApplicationDesc(IDirectPlay8Server *p, const DPN_APPLICATION_DESC *d, DWORD f)
{
    (void)f;
    Obj *o = OBJ(p);
    EnterCriticalSection(&o->lock);
    if (d->pwszSessionName) lstrcpynW(o->session, d->pwszSessionName, 128);
    o->max_players = d->dwMaxPlayers;
    o->info_ver++;   /* forces a lobby refresh */
    LeaveCriticalSection(&o->lock);
    return S_OK;
}

static HRESULT WINAPI S_Host(IDirectPlay8Server *p, const DPN_APPLICATION_DESC *d, IDirectPlay8Address **dev, DWORD ndev,
                             const DPN_SECURITY_DESC *sec, const DPN_SECURITY_CREDENTIALS *cred, void *pctx, DWORD f)
{
    (void)sec; (void)cred; (void)pctx; (void)f;
    Obj *o = OBJ(p);
    if (!o->cb) return DPNERR_UNINITIALIZED;
    if (o->hosting) return DPNERR_HOSTING;
    DWORD port = (ndev && dev && dev[0]) ? addr_get_port(dev[0]) : 0;
    if (!port) port = g_cfg.port;
    if (g_cfg.udp) {
        o->sock = make_udp_socket((int)port, 20, &o->udp_port);
        if (o->sock == INVALID_SOCKET) LOG("server: could not bind UDP port %lu-%lu (LAN/direct IP disabled)", port, port + 19);
    }
    EnterCriticalSection(&o->lock);
    o->app = d->guidApplication;
    CoCreateGuid(&o->inst);
    if (d->pwszSessionName) lstrcpynW(o->session, d->pwszSessionName, 128);
    o->max_players = d->dwMaxPlayers;
    o->hosting = 1;
    LeaveCriticalSection(&o->lock);
    char name[256], app[40];
    WideCharToMultiByte(CP_UTF8, 0, o->session, -1, name, sizeof name, NULL, NULL);
    guid_to_str(&o->app, app);
    LOG("server: hosting '%s' (app %s, max %lu, udp port %d, steam %s)", name, app, o->max_players, o->udp_port,
        steam_ok() ? "yes" : "no");
    return S_OK;
}

static HRESULT WINAPI S_SendTo(IDirectPlay8Server *p, DPNID id, const DPN_BUFFER_DESC *bufs, DWORD n, DWORD timeout, void *ctx, DPNHANDLE *h, DWORD flags)
{
    (void)timeout; (void)ctx;
    Obj *o = OBJ(p);
    uint8_t pkt[65536];
    int len = gather(bufs, n, pkt, sizeof pkt);
    if (len < 0) return DPNERR_DATATOOLARGE;
    bool rel = (flags & DPNSEND_GUARANTEED) != 0;
    Peer to[MAX_PLAYERS]; int nto = 0;
    EnterCriticalSection(&o->lock);
    if (id == DPNID_ALL_PLAYERS_GROUP) {
        for (int i = 0; i < MAX_PLAYERS; i++) if (o->players[i].used && !o->players[i].destroy_reason) to[nto++] = o->players[i].peer;
    } else {
        Player *pl = find_player_by_id(o, id);
        if (pl) to[nto++] = pl->peer;
    }
    LeaveCriticalSection(&o->lock);
    if (!nto && id != DPNID_ALL_PLAYERS_GROUP) return DPNERR_INVALIDPLAYER;
    for (int i = 0; i < nto; i++) send_to(o, &to[i], rel ? CH_CTRL : CH_DATA, rel, pkt, len);
    LOGV("server: sendto %08lx %d bytes", id, len - 3);
    if (h) *h = 0;
    return S_OK;
}

static HRESULT WINAPI S_CreateGroup(IDirectPlay8Server *p, const DPN_GROUP_INFO *g, void *gc, void *ac, DPNHANDLE *h, DWORD f)
{ (void)p; (void)g; (void)gc; (void)ac; (void)h; (void)f; return DPNERR_UNSUPPORTED; }
static HRESULT WINAPI S_DestroyGroup(IDirectPlay8Server *p, DPNID g, PVOID ac, DPNHANDLE *h, DWORD f)
{ (void)p; (void)g; (void)ac; (void)h; (void)f; return DPNERR_UNSUPPORTED; }
static HRESULT WINAPI S_AddPlayerToGroup(IDirectPlay8Server *p, DPNID g, DPNID c, PVOID ac, DPNHANDLE *h, DWORD f)
{ (void)p; (void)g; (void)c; (void)ac; (void)h; (void)f; return DPNERR_UNSUPPORTED; }
static HRESULT WINAPI S_RemovePlayerFromGroup(IDirectPlay8Server *p, DPNID g, DPNID c, PVOID ac, DPNHANDLE *h, DWORD f)
{ (void)p; (void)g; (void)c; (void)ac; (void)h; (void)f; return DPNERR_UNSUPPORTED; }
static HRESULT WINAPI S_SetGroupInfo(IDirectPlay8Server *p, DPNID g, DPN_GROUP_INFO *i, PVOID ac, DPNHANDLE *h, DWORD f)
{ (void)p; (void)g; (void)i; (void)ac; (void)h; (void)f; return DPNERR_UNSUPPORTED; }
static HRESULT WINAPI S_GetGroupInfo(IDirectPlay8Server *p, DPNID g, DPN_GROUP_INFO *i, DWORD *s, DWORD f)
{ (void)p; (void)g; (void)i; (void)s; (void)f; return DPNERR_UNSUPPORTED; }

static HRESULT WINAPI S_EnumPlayersAndGroups(IDirectPlay8Server *p, DPNID *ids, DWORD *n, DWORD f)
{
    (void)f;
    Obj *o = OBJ(p);
    EnterCriticalSection(&o->lock);
    DWORD cnt = player_count(o);
    if (!ids || *n < cnt) { *n = cnt; LeaveCriticalSection(&o->lock); return DPNERR_BUFFERTOOSMALL; }
    DWORD k = 0;
    for (int i = 0; i < MAX_PLAYERS; i++) if (o->players[i].used && !o->players[i].destroy_reason) ids[k++] = o->players[i].id;
    *n = k;
    LeaveCriticalSection(&o->lock);
    return S_OK;
}
static HRESULT WINAPI S_EnumGroupMembers(IDirectPlay8Server *p, DPNID g, DPNID *ids, DWORD *n, DWORD f)
{ (void)p; (void)g; (void)ids; (void)f; *n = 0; return DPNERR_UNSUPPORTED; }
static HRESULT WINAPI S_Close(IDirectPlay8Server *p, DWORD f) { (void)f; obj_close(OBJ(p)); return S_OK; }

static HRESULT WINAPI S_DestroyClient(IDirectPlay8Server *p, DPNID id, const void *d, DWORD dl, DWORD f)
{
    (void)d; (void)dl; (void)f;
    Obj *o = OBJ(p);
    EnterCriticalSection(&o->lock);
    Player *pl = find_player_by_id(o, id);
    if (pl) pl->destroy_reason = DPNDESTROYPLAYERREASON_HOSTDESTROYEDPLAYER;
    LeaveCriticalSection(&o->lock);
    LOG("server: DestroyClient %08lx%s", id, pl ? "" : " (unknown)");
    return pl ? S_OK : DPNERR_INVALIDPLAYER;
}
static HRESULT WINAPI S_ReturnBuffer(IDirectPlay8Server *p, DPNHANDLE h, DWORD f) { (void)p; (void)h; (void)f; return S_OK; }
static HRESULT WINAPI S_GetPlayerContext(IDirectPlay8Server *p, DPNID id, PVOID *ctx, DWORD f)
{
    (void)f;
    Obj *o = OBJ(p);
    EnterCriticalSection(&o->lock);
    Player *pl = find_player_by_id(o, id);
    if (pl) *ctx = pl->ctx;
    LeaveCriticalSection(&o->lock);
    return pl ? S_OK : DPNERR_INVALIDPLAYER;
}
static HRESULT WINAPI S_GetGroupContext(IDirectPlay8Server *p, DPNID g, PVOID *ctx, DWORD f) { (void)p; (void)g; (void)ctx; (void)f; return DPNERR_UNSUPPORTED; }
static HRESULT WINAPI S_GetCaps(IDirectPlay8Server *p, DPN_CAPS *c, DWORD f) { (void)p; (void)c; (void)f; return DPNERR_UNSUPPORTED; }
static HRESULT WINAPI S_SetCaps(IDirectPlay8Server *p, const DPN_CAPS *c, DWORD f) { (void)p; (void)c; (void)f; return S_OK; }
static HRESULT WINAPI S_SetSPCaps(IDirectPlay8Server *p, const GUID *sp, const DPN_SP_CAPS *c, DWORD f) { (void)p; (void)sp; (void)c; (void)f; return S_OK; }
static HRESULT WINAPI S_GetSPCaps(IDirectPlay8Server *p, const GUID *sp, DPN_SP_CAPS *c, DWORD f) { (void)p; (void)sp; (void)c; (void)f; return DPNERR_UNSUPPORTED; }
static HRESULT WINAPI S_GetConnectionInfo(IDirectPlay8Server *p, DPNID id, DPN_CONNECTION_INFO *c, DWORD f) { (void)p; (void)id; (void)c; (void)f; return DPNERR_UNSUPPORTED; }
static HRESULT WINAPI S_RegisterLobby(IDirectPlay8Server *p, DPNHANDLE h, struct IDirectPlay8LobbiedApplication *l, DWORD f) { (void)p; (void)h; (void)l; (void)f; return S_OK; }

static IDirectPlay8ServerVtbl g_server_vtbl = {
    S_QueryInterface, S_AddRef, S_Release,
    S_Initialize, S_EnumServiceProviders, S_CancelAsyncOperation, S_GetSendQueueInfo, S_GetApplicationDesc,
    S_SetServerInfo, S_GetClientInfo, S_GetClientAddress, S_GetLocalHostAddresses, S_SetApplicationDesc,
    S_Host, S_SendTo, S_CreateGroup, S_DestroyGroup, S_AddPlayerToGroup, S_RemovePlayerFromGroup,
    S_SetGroupInfo, S_GetGroupInfo, S_EnumPlayersAndGroups, S_EnumGroupMembers, S_Close, S_DestroyClient,
    S_ReturnBuffer, S_GetPlayerContext, S_GetGroupContext, S_GetCaps, S_SetCaps, S_SetSPCaps, S_GetSPCaps,
    S_GetConnectionInfo, S_RegisterLobby,
};

HRESULT server_create(REFIID iid, void **ppv)
{
    Obj *o = obj_new(1, &g_server_vtbl);
    if (!o) return E_OUTOFMEMORY;
    HRESULT hr = S_QueryInterface((IDirectPlay8Server *)o, iid, ppv);
    if (FAILED(hr)) obj_release(o);
    return hr;
}
