/* Steamworks via the flat C API of steam_api.dll, loaded at runtime.
 * Everything except steam_send / the lobby request queue runs on the network worker thread. */
#include "common.h"
#include <stdio.h>

typedef struct { uint32_t hSteamUser; int iCallback; uint8_t *pubParam; int cubParam; } CallbackMsg_t;
typedef struct { _Alignas(8) uint8_t b[136]; } Ident;   /* SteamNetworkingIdentity */

#define FN(ret, name, args) typedef ret (__cdecl *PFN_##name) args; static PFN_##name name;
FN(int,      SteamAPI_InitFlat, (char *err))
FN(bool,     SteamAPI_Init, (void))
FN(int32_t,  SteamAPI_GetHSteamPipe, (void))
FN(void,     SteamAPI_ManualDispatch_Init, (void))
FN(void,     SteamAPI_ManualDispatch_RunFrame, (int32_t))
FN(bool,     SteamAPI_ManualDispatch_GetNextCallback, (int32_t, CallbackMsg_t *))
FN(void,     SteamAPI_ManualDispatch_FreeLastCallback, (int32_t))
FN(bool,     SteamAPI_ManualDispatch_GetAPICallResult, (int32_t, uint64_t, void *, int, int, bool *))
FN(void *,   SteamAPI_SteamUser_v023, (void))
FN(uint64_t, SteamAPI_ISteamUser_GetSteamID, (void *))
FN(void *,   SteamAPI_SteamFriends_v018, (void))
FN(const char *, SteamAPI_ISteamFriends_GetPersonaName, (void *))
FN(void *,   SteamAPI_SteamMatchmaking_v009, (void))
FN(uint64_t, SteamAPI_ISteamMatchmaking_CreateLobby, (void *, int, int))
FN(bool,     SteamAPI_ISteamMatchmaking_SetLobbyData, (void *, uint64_t, const char *, const char *))
FN(const char *, SteamAPI_ISteamMatchmaking_GetLobbyData, (void *, uint64_t, const char *))
FN(void,     SteamAPI_ISteamMatchmaking_LeaveLobby, (void *, uint64_t))
FN(uint64_t, SteamAPI_ISteamMatchmaking_RequestLobbyList, (void *))
FN(void,     SteamAPI_ISteamMatchmaking_AddRequestLobbyListStringFilter, (void *, const char *, const char *, int))
FN(void,     SteamAPI_ISteamMatchmaking_AddRequestLobbyListDistanceFilter, (void *, int))
FN(void,     SteamAPI_ISteamMatchmaking_AddRequestLobbyListResultCountFilter, (void *, int))
FN(uint64_t, SteamAPI_ISteamMatchmaking_GetLobbyByIndex, (void *, int))
FN(void *,   SteamAPI_SteamNetworkingMessages_SteamAPI_v002, (void))
FN(int,      SteamAPI_ISteamNetworkingMessages_SendMessageToUser, (void *, const Ident *, const void *, uint32_t, int, int))
FN(int,      SteamAPI_ISteamNetworkingMessages_ReceiveMessagesOnChannel, (void *, int, void **, int))
FN(bool,     SteamAPI_ISteamNetworkingMessages_AcceptSessionWithUser, (void *, const Ident *))
FN(bool,     SteamAPI_ISteamNetworkingMessages_CloseSessionWithUser, (void *, const Ident *))
FN(void,     SteamAPI_SteamNetworkingIdentity_SetSteamID64, (Ident *, uint64_t))
FN(void,     SteamAPI_SteamNetworkingMessage_t_Release, (void *))
FN(void *,   SteamAPI_SteamNetworkingUtils_SteamAPI_v004, (void))
FN(void,     SteamAPI_ISteamNetworkingUtils_InitRelayNetworkAccess, (void *))
FN(bool,     SteamAPI_ISteamFriends_SetRichPresence, (void *, const char *, const char *))
FN(void,     SteamAPI_ISteamFriends_ClearRichPresence, (void *))
FN(uint64_t, SteamAPI_ISteamMatchmaking_GetLobbyOwner, (void *, uint64_t))
FN(void,     SteamAPI_Shutdown, (void))

#define CB_SessionRequest  1251
#define CB_SessionFailed   1252
#define CB_CallCompleted   703
#define CB_LobbyCreated    513
#define CB_LobbyMatchList  510
#define CB_GameLobbyJoinRequested        333   /* { CSteamID lobby; CSteamID friend; } */
#define CB_GameRichPresenceJoinRequested 337   /* { CSteamID friend; char connect[256]; } */

#define SEND_UNRELIABLE_NONAGLE 1
#define SEND_RELIABLE           8
#define SEND_AUTORESTART        32

static int s_ok;
static int32_t s_pipe;
static void *s_user, *s_mm, *s_msgs, *s_utils, *s_friends;
static uint64_t s_me;
static int s_ident_off = -1;   /* offset of m_identityPeer inside SteamNetworkingMessage_t */

bool steam_ok(void) { return s_ok; }
uint64_t steam_my_id(void) { return s_me; }

static bool load(HMODULE h)
{
#define L(name) name = (PFN_##name)GetProcAddress(h, #name); if (!name) { LOG("steam: missing export " #name); ok = false; }
    bool ok = true;
    SteamAPI_InitFlat = (PFN_SteamAPI_InitFlat)GetProcAddress(h, "SteamAPI_InitFlat");
    SteamAPI_Init = (PFN_SteamAPI_Init)GetProcAddress(h, "SteamAPI_Init");
    L(SteamAPI_GetHSteamPipe) L(SteamAPI_ManualDispatch_Init) L(SteamAPI_ManualDispatch_RunFrame)
    L(SteamAPI_ManualDispatch_GetNextCallback) L(SteamAPI_ManualDispatch_FreeLastCallback)
    L(SteamAPI_ManualDispatch_GetAPICallResult) L(SteamAPI_SteamUser_v023) L(SteamAPI_ISteamUser_GetSteamID)
    L(SteamAPI_SteamFriends_v018) L(SteamAPI_ISteamFriends_GetPersonaName)
    L(SteamAPI_SteamMatchmaking_v009) L(SteamAPI_ISteamMatchmaking_CreateLobby) L(SteamAPI_ISteamMatchmaking_SetLobbyData)
    L(SteamAPI_ISteamMatchmaking_GetLobbyData) L(SteamAPI_ISteamMatchmaking_LeaveLobby) L(SteamAPI_ISteamMatchmaking_RequestLobbyList)
    L(SteamAPI_ISteamMatchmaking_AddRequestLobbyListStringFilter) L(SteamAPI_ISteamMatchmaking_AddRequestLobbyListDistanceFilter)
    L(SteamAPI_ISteamMatchmaking_AddRequestLobbyListResultCountFilter) L(SteamAPI_ISteamMatchmaking_GetLobbyByIndex)
    L(SteamAPI_SteamNetworkingMessages_SteamAPI_v002) L(SteamAPI_ISteamNetworkingMessages_SendMessageToUser)
    L(SteamAPI_ISteamNetworkingMessages_ReceiveMessagesOnChannel) L(SteamAPI_ISteamNetworkingMessages_AcceptSessionWithUser)
    L(SteamAPI_ISteamNetworkingMessages_CloseSessionWithUser) L(SteamAPI_SteamNetworkingIdentity_SetSteamID64)
    L(SteamAPI_SteamNetworkingMessage_t_Release) L(SteamAPI_SteamNetworkingUtils_SteamAPI_v004)
    L(SteamAPI_ISteamNetworkingUtils_InitRelayNetworkAccess)
    if (!SteamAPI_InitFlat && !SteamAPI_Init) { LOG("steam: no SteamAPI_Init export"); ok = false; }
    /* optional: friends-list "Join Game" / invites */
    SteamAPI_ISteamFriends_SetRichPresence = (PFN_SteamAPI_ISteamFriends_SetRichPresence)GetProcAddress(h, "SteamAPI_ISteamFriends_SetRichPresence");
    SteamAPI_ISteamFriends_ClearRichPresence = (PFN_SteamAPI_ISteamFriends_ClearRichPresence)GetProcAddress(h, "SteamAPI_ISteamFriends_ClearRichPresence");
    SteamAPI_ISteamMatchmaking_GetLobbyOwner = (PFN_SteamAPI_ISteamMatchmaking_GetLobbyOwner)GetProcAddress(h, "SteamAPI_ISteamMatchmaking_GetLobbyOwner");
    SteamAPI_Shutdown = (PFN_SteamAPI_Shutdown)GetProcAddress(h, "SteamAPI_Shutdown");
    return ok;
#undef L
}

bool steam_init(void)
{
    char path[MAX_PATH], appid[16];
    snprintf(appid, sizeof appid, "%d", g_cfg.appid);
    /* steam_api.dll looks for steam_appid.txt next to the exe; create it if missing. */
    snprintf(path, sizeof path, "%ssteam_appid.txt", g_dir);
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) {
        FILE *f = fopen(path, "w");
        if (f) { fputs(appid, f); fclose(f); }
    }
    SetEnvironmentVariableA("SteamAppId", appid);
    SetEnvironmentVariableA("SteamGameId", appid);

    snprintf(path, sizeof path, "%ssteam_api.dll", g_dir);
    HMODULE h = LoadLibraryA(path);
    if (!h) { LOG("steam: can't load %s (error %lu)", path, GetLastError()); return false; }
    if (!load(h)) return false;

    if (SteamAPI_InitFlat) {
        char err[1024] = "";
        int r = SteamAPI_InitFlat(err);
        if (r != 0) { LOG("steam: SteamAPI_InitFlat failed (%d): %s", r, err); return false; }
    } else if (!SteamAPI_Init()) {
        LOG("steam: SteamAPI_Init failed (is Steam running?)");
        return false;
    }
    SteamAPI_ManualDispatch_Init();
    s_pipe = SteamAPI_GetHSteamPipe();
    s_user = SteamAPI_SteamUser_v023();
    s_friends = SteamAPI_SteamFriends_v018();
    s_mm = SteamAPI_SteamMatchmaking_v009();
    s_msgs = SteamAPI_SteamNetworkingMessages_SteamAPI_v002();
    s_utils = SteamAPI_SteamNetworkingUtils_SteamAPI_v004();
    if (!s_user || !s_mm || !s_msgs) { LOG("steam: interfaces missing"); return false; }
    s_me = SteamAPI_ISteamUser_GetSteamID(s_user);
    if (s_utils) SteamAPI_ISteamNetworkingUtils_InitRelayNetworkAccess(s_utils);
    LOG("steam: logged in as '%s' (appid %s)", s_friends ? SteamAPI_ISteamFriends_GetPersonaName(s_friends) : "?", appid);
    s_ok = 1;
    return true;
}

static void make_ident(Ident *id, uint64_t sid)
{
    memset(id, 0, sizeof *id);
    SteamAPI_SteamNetworkingIdentity_SetSteamID64(id, sid);
}

bool steam_send(uint64_t to, int channel, bool reliable, const void *data, int len)
{
    if (!s_ok) return false;
    Ident id; make_ident(&id, to);
    int flags = reliable ? (SEND_RELIABLE | SEND_AUTORESTART) : (SEND_UNRELIABLE_NONAGLE | SEND_AUTORESTART);
    int r = SteamAPI_ISteamNetworkingMessages_SendMessageToUser(s_msgs, &id, data, (uint32_t)len, flags, channel);
    if (r != 1) LOGV("steam: send to %llu failed (EResult %d)", (unsigned long long)to, r);
    return r == 1;
}

/* SteamNetworkingIdentity of type SteamID: m_eType == 16, m_cbSize == 8, id at +8.
 * Its offset inside SteamNetworkingMessage_t depends on struct packing; detect it once. */
static uint64_t msg_peer(uint8_t *m)
{
    if (s_ident_off < 0) {
        static const int cand[] = { 16, 12 };
        for (int i = 0; i < 2; i++) {
            int32_t type, cb;
            memcpy(&type, m + cand[i], 4); memcpy(&cb, m + cand[i] + 4, 4);
            if (type == 16 && cb == 8) { s_ident_off = cand[i]; LOG("steam: message identity at offset %d", s_ident_off); break; }
        }
        if (s_ident_off < 0) return 0;
    }
    uint64_t sid; memcpy(&sid, m + s_ident_off + 8, 8);
    return sid;
}

int steam_recv(int channel, uint64_t *from, void *buf, int cap)
{
    void *msg = NULL;
    if (SteamAPI_ISteamNetworkingMessages_ReceiveMessagesOnChannel(s_msgs, channel, &msg, 1) <= 0 || !msg) return -1;
    uint8_t *m = msg;
    void *data; int size;
    memcpy(&data, m, 4); memcpy(&size, m + 4, 4);
    *from = msg_peer(m);
    int n = size < cap ? size : cap;
    memcpy(buf, data, n);
    SteamAPI_SteamNetworkingMessage_t_Release(msg);
    if (!*from) return 0;
    return n;
}

void steam_accept(uint64_t from)
{
    Ident id; make_ident(&id, from);
    SteamAPI_ISteamNetworkingMessages_AcceptSessionWithUser(s_msgs, &id);
}

void steam_shutdown(void)
{
    if (!s_ok) return;
    s_ok = 0;
    if (s_friends && SteamAPI_ISteamFriends_ClearRichPresence) SteamAPI_ISteamFriends_ClearRichPresence(s_friends);
    if (SteamAPI_Shutdown) SteamAPI_Shutdown();
}

/* Rich presence: "connect" makes Steam offer "Join Game" / "Invite to game" in the friends list.
 * host == 0 clears it. Worker thread only; only touches Steam when something changed. */
void steam_set_presence(uint64_t host, const char *status)
{
    static uint64_t cur_host = (uint64_t)-1;
    static char cur_status[128];
    if (!s_ok || !s_friends || !SteamAPI_ISteamFriends_SetRichPresence) return;
    if (!status) status = "";
    if (host == cur_host && !strcmp(status, cur_status)) return;
    cur_host = host;
    lstrcpynA(cur_status, status, sizeof cur_status);
    if (!host) {
        if (SteamAPI_ISteamFriends_ClearRichPresence) SteamAPI_ISteamFriends_ClearRichPresence(s_friends);
        else { SteamAPI_ISteamFriends_SetRichPresence(s_friends, "connect", ""); SteamAPI_ISteamFriends_SetRichPresence(s_friends, "status", ""); }
        LOG("steam: rich presence cleared");
        return;
    }
    char conn[64];
    snprintf(conn, sizeof conn, "-connect:S%llu", (unsigned long long)host);
    SteamAPI_ISteamFriends_SetRichPresence(s_friends, "connect", conn);
    SteamAPI_ISteamFriends_SetRichPresence(s_friends, "status", status);
    LOG("steam: rich presence connect=%s status='%s'", conn, status);
}

/* Pull the host out of a rich-presence connect string: "-connect:S7656...", "+connect S7656..."
 * or a bare host. Only host characters are kept: the string comes from someone else. */
static bool parse_connect(const char *s, char *host, int cap)
{
    const char *p = s ? strstr(s, "connect") : NULL;
    if (p) { p += 7; while (*p == ':' || *p == ' ' || *p == '=') p++; }
    else p = s ? s : "";
    while (*p == ' ') p++;
    int n = 0;
    while (*p && *p != ' ' && n < cap - 1) {
        char c = *p++;
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == ':' || c == '-')) return false;
        host[n++] = c;
    }
    host[n] = 0;
    return n > 0;
}

void steam_close_session(uint64_t peer)
{
    if (!s_ok) return;
    Ident id; make_ident(&id, peer);
    SteamAPI_ISteamNetworkingMessages_CloseSessionWithUser(s_msgs, &id);
}

/* ---------------- lobbies (queued, applied on the worker) ---------------- */

#define MAX_LOBBIES 4
#define MAX_KV 16
typedef struct {
    void *tag;
    int state;              /* 0 free, 1 want create, 2 creating, 3 active, 4 want leave */
    uint64_t call, id;
    int max;
    struct { char key[32]; char *val; int dirty; } kv[MAX_KV];
} Lobby;

static CRITICAL_SECTION s_lcs;
static int s_lcs_init;
static Lobby s_lobbies[MAX_LOBBIES];
static char s_list_app[40];
static int s_list_want;
static uint64_t s_list_call;

static void lcs_enter(void) { if (!s_lcs_init) { InitializeCriticalSection(&s_lcs); s_lcs_init = 1; } EnterCriticalSection(&s_lcs); }
static void lcs_leave(void) { LeaveCriticalSection(&s_lcs); }

static Lobby *lobby_for(void *tag, int create)
{
    for (int i = 0; i < MAX_LOBBIES; i++) if (s_lobbies[i].state && s_lobbies[i].tag == tag) return &s_lobbies[i];
    if (!create) return NULL;
    for (int i = 0; i < MAX_LOBBIES; i++) if (!s_lobbies[i].state) { memset(&s_lobbies[i], 0, sizeof s_lobbies[i]); s_lobbies[i].tag = tag; return &s_lobbies[i]; }
    return NULL;
}

void steam_lobby_create(void *tag, int max_members)
{
    lcs_enter();
    Lobby *l = lobby_for(tag, 1);
    if (l) { l->state = 1; l->max = max_members; }
    lcs_leave();
}

void steam_lobby_set(void *tag, const char *key, const char *val)
{
    lcs_enter();
    Lobby *l = lobby_for(tag, 0);
    if (l) {
        int slot = -1;
        for (int i = 0; i < MAX_KV; i++) if (l->kv[i].key[0] && !strcmp(l->kv[i].key, key)) { slot = i; break; }
        if (slot < 0) for (int i = 0; i < MAX_KV; i++) if (!l->kv[i].key[0]) { slot = i; break; }
        if (slot >= 0) {
            lstrcpynA(l->kv[slot].key, key, sizeof l->kv[slot].key);
            free(l->kv[slot].val);
            l->kv[slot].val = _strdup(val);
            l->kv[slot].dirty = 1;
        }
    }
    lcs_leave();
}

void steam_lobby_leave(void *tag)
{
    lcs_enter();
    Lobby *l = lobby_for(tag, 0);
    if (l) l->state = 4;
    lcs_leave();
}

void steam_lobby_request_list(const char *app_guid)
{
    lcs_enter();
    lstrcpynA(s_list_app, app_guid, sizeof s_list_app);
    s_list_want = 1;
    lcs_leave();
}

static void lobby_work(void)
{
    lcs_enter();
    for (int i = 0; i < MAX_LOBBIES; i++) {
        Lobby *l = &s_lobbies[i];
        if (l->state == 1) {
            /* ELobbyType: 1 friends only, 2 public */
            l->call = SteamAPI_ISteamMatchmaking_CreateLobby(s_mm, g_cfg.lobby_type, l->max > 0 ? l->max : 32);
            l->state = 2;
            LOG("steam: creating lobby (type %d)", g_cfg.lobby_type);
        } else if (l->state == 3) {
            for (int k = 0; k < MAX_KV; k++)
                if (l->kv[k].dirty && l->kv[k].val) {
                    SteamAPI_ISteamMatchmaking_SetLobbyData(s_mm, l->id, l->kv[k].key, l->kv[k].val);
                    l->kv[k].dirty = 0;
                }
        } else if (l->state == 4) {
            if (l->id) { SteamAPI_ISteamMatchmaking_LeaveLobby(s_mm, l->id); LOG("steam: left lobby %llu", (unsigned long long)l->id); }
            if (l->call && !l->id) continue;   /* still creating: leave when it arrives */
            for (int k = 0; k < MAX_KV; k++) free(l->kv[k].val);
            memset(l, 0, sizeof *l);
        }
    }
    if (s_list_want && !s_list_call) {
        s_list_want = 0;
        SteamAPI_ISteamMatchmaking_AddRequestLobbyListStringFilter(s_mm, "th2003", "1", 0 /* equal */);
        if (s_list_app[0] && strcmp(s_list_app, "00000000-0000-0000-0000-000000000000"))
            SteamAPI_ISteamMatchmaking_AddRequestLobbyListStringFilter(s_mm, "app", s_list_app, 0);
        SteamAPI_ISteamMatchmaking_AddRequestLobbyListDistanceFilter(s_mm, 3 /* worldwide */);
        SteamAPI_ISteamMatchmaking_AddRequestLobbyListResultCountFilter(s_mm, 100);
        s_list_call = SteamAPI_ISteamMatchmaking_RequestLobbyList(s_mm);
        LOGV("steam: requesting lobby list");
    }
    lcs_leave();
}

static void on_lobby_created(uint64_t call, const uint8_t *res, int size)
{
    int32_t eresult; memcpy(&eresult, res, 4);
    uint64_t id = 0;
    memcpy(&id, res + (size >= 16 ? 8 : 4), 8);
    lcs_enter();
    for (int i = 0; i < MAX_LOBBIES; i++) {
        Lobby *l = &s_lobbies[i];
        if (l->call != call) continue;
        l->call = 0;
        if (eresult != 1) { LOG("steam: CreateLobby failed (EResult %d)", eresult); l->state = 0; break; }
        l->id = id;
        LOG("steam: lobby %llu created", (unsigned long long)id);
        if (l->state == 4) break;      /* closed meanwhile: lobby_work will leave it */
        l->state = 3;
        for (int k = 0; k < MAX_KV; k++) if (l->kv[k].val) l->kv[k].dirty = 1;
        break;
    }
    lcs_leave();
}

static void on_lobby_list(uint32_t count)
{
    typedef struct { uint64_t id; char app[40], inst[40], name[128]; uint64_t owner; int maxp, curp, port; char *info; } Found;
    Found *list = calloc(count ? count : 1, sizeof *list);
    if (!list) return;
    for (uint32_t i = 0; i < count; i++) {
        Found *f = &list[i];
        f->id = SteamAPI_ISteamMatchmaking_GetLobbyByIndex(s_mm, (int)i);
        lstrcpynA(f->app,  SteamAPI_ISteamMatchmaking_GetLobbyData(s_mm, f->id, "app"), sizeof f->app);
        lstrcpynA(f->inst, SteamAPI_ISteamMatchmaking_GetLobbyData(s_mm, f->id, "inst"), sizeof f->inst);
        lstrcpynA(f->name, SteamAPI_ISteamMatchmaking_GetLobbyData(s_mm, f->id, "name"), sizeof f->name);
        f->owner = _strtoui64(SteamAPI_ISteamMatchmaking_GetLobbyData(s_mm, f->id, "owner"), NULL, 10);
        f->maxp = atoi(SteamAPI_ISteamMatchmaking_GetLobbyData(s_mm, f->id, "max"));
        f->curp = atoi(SteamAPI_ISteamMatchmaking_GetLobbyData(s_mm, f->id, "cur"));
        f->info = _strdup(SteamAPI_ISteamMatchmaking_GetLobbyData(s_mm, f->id, "info"));
    }
    LOGV("steam: lobby list: %u match(es)", count);
    for (uint32_t i = 0; i < count; i++) {
        net_on_lobby_found(list[i].id, list[i].app, list[i].inst, list[i].name, list[i].owner,
                           list[i].maxp, list[i].curp, list[i].info, list[i].port);
        free(list[i].info);
    }
    free(list);
}

void steam_pump(void)
{
    if (!s_ok) return;
    SteamAPI_ManualDispatch_RunFrame(s_pipe);
    CallbackMsg_t cb;
    while (SteamAPI_ManualDispatch_GetNextCallback(s_pipe, &cb)) {
        if (cb.iCallback == CB_CallCompleted) {
            uint64_t call; int32_t which; uint32_t size;
            memcpy(&call, cb.pubParam, 8); memcpy(&which, cb.pubParam + 8, 4); memcpy(&size, cb.pubParam + 12, 4);
            uint8_t res[64] = {0};
            bool failed = false;
            if (size <= sizeof res && SteamAPI_ManualDispatch_GetAPICallResult(s_pipe, call, res, (int)size, which, &failed) && !failed) {
                if (which == CB_LobbyCreated) on_lobby_created(call, res, (int)size);
                else if (which == CB_LobbyMatchList) {
                    uint32_t n; memcpy(&n, res, 4);
                    lcs_enter(); int mine = (call == s_list_call); if (mine) s_list_call = 0; lcs_leave();
                    if (mine) { SteamAPI_ManualDispatch_FreeLastCallback(s_pipe); on_lobby_list(n); continue; }
                }
            } else {
                lcs_enter(); if (call == s_list_call) s_list_call = 0; lcs_leave();
                if (which == CB_LobbyCreated) { uint8_t fail[16] = { 2 }; on_lobby_created(call, fail, 16); }
            }
        } else if (cb.iCallback == CB_GameRichPresenceJoinRequested && cb.cubParam >= 8) {
            uint64_t sid; memcpy(&sid, cb.pubParam, 8);
            char conn[257] = "", host[128];
            memcpy(conn, cb.pubParam + 8, cb.cubParam - 8 < 256 ? cb.cubParam - 8 : 256);
            SteamAPI_ManualDispatch_FreeLastCallback(s_pipe);
            LOG("steam: join request via friend %llu: '%s'", (unsigned long long)sid, conn);
            if (parse_connect(conn, host, sizeof host)) net_on_join_request(host);
            else LOG("steam: can't use that connect string");
            continue;
        } else if (cb.iCallback == CB_GameLobbyJoinRequested && cb.cubParam >= 16) {
            uint64_t lobby, sid, owner = 0;
            memcpy(&lobby, cb.pubParam, 8); memcpy(&sid, cb.pubParam + 8, 8);
            SteamAPI_ManualDispatch_FreeLastCallback(s_pipe);
            /* only servers sit in lobbies, so the friend is normally the owner */
            if (SteamAPI_ISteamMatchmaking_GetLobbyOwner) owner = SteamAPI_ISteamMatchmaking_GetLobbyOwner(s_mm, lobby);
            const char *o = SteamAPI_ISteamMatchmaking_GetLobbyData(s_mm, lobby, "owner");
            if (!owner && o && *o) owner = _strtoui64(o, NULL, 10);
            if (!owner) owner = sid;
            LOG("steam: lobby join request: lobby %llu, friend %llu, owner %llu",
                (unsigned long long)lobby, (unsigned long long)sid, (unsigned long long)owner);
            char host[32]; snprintf(host, sizeof host, "S%llu", (unsigned long long)owner);
            net_on_join_request(host);
            continue;
        } else if (cb.iCallback == CB_SessionRequest) {
            uint64_t sid; memcpy(&sid, cb.pubParam + 8, 8);
            SteamAPI_ManualDispatch_FreeLastCallback(s_pipe);
            net_on_steam_session_request(sid);
            continue;
        } else if (cb.iCallback == CB_SessionFailed) {
            uint64_t sid; memcpy(&sid, cb.pubParam + 8, 8);
            SteamAPI_ManualDispatch_FreeLastCallback(s_pipe);
            net_on_steam_session_failed(sid);
            continue;
        }
        SteamAPI_ManualDispatch_FreeLastCallback(s_pipe);
    }
    lobby_work();
}
