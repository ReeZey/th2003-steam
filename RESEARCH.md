# Trophy Hunter 2003 — networking research for a Steam wrapper

Analysed in Ghidra (TH2003.exe + Aspen.dll from v1.1;
key functions renamed with `NETSEARCH_`, `NETSTART_`, `NETMEDIA_`, `JOINUI_` prefixes).

## The big picture

| Layer | Where | What it does |
|---|---|---|
| GameSpy | `TH2003.exe`, its only `WSOCK32.dll` imports (code at 0x4bdf00–0x4bf050) | Query & Reporting SDK: heartbeats to `master.gamespy.com:27900`, answers GameSpy browser queries. **Not used for gameplay.** |
| Gameplay | `Aspen.dll`, **DirectPlay 8** via `CoCreateInstance` (its only ole32 import) | Client/server sessions, server search, all game packets. |

So a WSOCK32 proxy alone would **not** carry gameplay. The traffic to replace is DirectPlay 8.

## DirectPlay 8 surface the engine actually uses

COM objects (GUIDs at Aspen.dll 0x10123e64..0x10123ed4): `CLSID_DirectPlay8Client`,
`CLSID_DirectPlay8Server`, `CLSID_DirectPlay8Address`, service provider `CLSID_DP8SP_TCPIP`.
No Peer, no Lobby.

**IDirectPlay8Address**: `SetSP`, `AddComponent("hostname"|"port")`,
`GetComponentByName("hostname"|"port")`, `GetURLA` (server stores it per player, for bans), `Release`.

**IDirectPlay8Client**: `Initialize`, `EnumHosts`, `CancelAsyncOperation`, `Connect`, `Send`,
`GetSendQueueInfo`, `GetServerInfo`, `Close`, `Release`.

**IDirectPlay8Server**: `Initialize`, `CancelAsyncOperation`, `GetSendQueueInfo`, `SetServerInfo`,
`Host`, `SendTo`, `Close`, `DestroyClient`, `Release`.

Messages the callbacks handle:
- Client (`NETSTART_HandleDPlayMessage` 0x10082fa9 with `0xd4 != 0`): `CONNECT_COMPLETE`, `RECEIVE`, `TERMINATE_SESSION`.
- Server (same function): `CREATE_PLAYER`, `DESTROY_PLAYER`, `ENUM_HOSTS_QUERY`, `INDICATE_CONNECT`,
  `INDICATED_CONNECT_ABORTED`, `RECEIVE`, `TERMINATE_SESSION`.
- Search (`NETSEARCH_HandleDPlayMessage` 0x10085671): `ENUM_HOSTS_RESPONSE` only.

### Sending (`NETMEDIA_SendPacketUnreliable` 0x100803cf)
`SendTo(dpnid, 1 buffer, timeout 8000, flags 0xb2)` / `Send(...same...)`.
`0xb2` = `PRIORITY_HIGH | NOLOOPBACK | NONSEQUENTIAL | NOCOMPLETE`, **not GUARANTEED**.
Every game packet is an unreliable, unordered datagram; the game does its own reliability.
→ maps 1:1 onto Steam unreliable messages. No send-complete callbacks are expected.

### Hosting / connecting (`NETSTART_HostOrConnect` 0x10081a88)
- App GUID = base GUID at 0x1013e134 with bytes 8..11 mixed with a hash of the string `"TH2003"`.
- `Host`: `DPN_APPLICATION_DESC` (size 0x48, flags `CLIENT_SERVER`, session name = server name), optional port.
- `Connect`: async, host address from a `"host[:port]"` string, plus connect data (player info). Accepts `S_OK` or `DPNSUCCESS_PENDING`.

### Server info blob (`NETSTART_SetServerInfoBlob` / `GetServerInfoBlob`)
The server pushes a game-state blob with `SetServerInfo`. The same blob is returned as the
`ENUM_HOSTS_QUERY` response data, so it's what the server list displays. Clients read it with `GetServerInfo`.

## How the server lists are filled

Join screen (`JOINUI_BuildJoinScreen` 0x48a451) has two modes:

- **Join Local Game** → `JOINUI_StartLocalSearch` 0x48c2ed → engine search with game id `"TH2003"`
  and an **empty host** → `EnumHosts` without a `hostname` = DirectPlay LAN broadcast, repeating forever
  until cancelled. Results go into `L_SERVERS`.
- **Join Internet Game** → `JOINUI_LoadFavoritesList` 0x48c01b → reads `Profiles\Favorites.txt`
  (one `host[:port]` per line) into `L_FAVORITES`. These get enumerated by address.
- `-connect:<host[:port]>` on the command line (parsed at 0x414adc) connects directly.

Each `ENUM_HOSTS_RESPONSE` becomes a list entry: `"hostname:port"` taken from the sender address,
the session name, and the response-data blob. Duplicates are dropped by instance GUID.
The `"hostname"` is just a string the game hands back to `Connect` later. **It doesn't have to be an IP**,
so a SteamID or lobby ID works as-is.

## Recommended wrapper design

Replace DirectPlay 8 rather than tunnel it:

1. **One proxy `WSOCK32.dll`** next to `TH2003.exe` (32-bit mingw). It forwards Winsock to the real DLL,
   makes `gethostbyname("master.gamespy.com")` fail (GameSpy goes quiet), and in `DllMain` patches
   `Aspen.dll`'s IAT entry for `CoCreateInstance` (Aspen is already mapped because the exe imports it).
2. The `CoCreateInstance` hook returns **our own** Client/Server/Address objects for the three CLSIDs
   and passes everything else to ole32.
3. Steam mapping (Steamworks flat API, appid 480):
   - `Server::Host` → `CreateLobby` with metadata `game=TH2003`, the session name and the server-info
     blob (hex). Update it on `SetServerInfo`.
   - `Client::EnumHosts` (empty host) → `RequestLobbyList` filtered on `game=TH2003` → one
     `ENUM_HOSTS_RESPONSE` per lobby, with hostname = owner SteamID as text. Repeat until cancelled.
     The servers show up in the game's own "Join Local Game" list.
   - `Client::Connect` → handshake over `ISteamNetworkingMessages` (reliable control channel) →
     server raises `INDICATE_CONNECT` + `CREATE_PLAYER`, client gets `CONNECT_COMPLETE`.
   - `Send` / `SendTo` → `SendMessageToUser` unreliable on the data channel. Receives → `RECEIVE`.
   - `DestroyClient` / `Close` / session failures → `DESTROY_PLAYER` / `TERMINATE_SESSION`.
   - Steam invites (`GameLobbyJoinRequested`, `+connect_lobby` on launch) → connect to the lobby owner.
4. Ship `steam_api.dll` (32-bit) + `steam_appid.txt` = `480`.

This also removes the dependency on Wine's `dpnet`, which is incomplete. Multiplayer may not work
under Wine/Proton even on a LAN today, and with this replacement it doesn't matter.

## Open questions for the build
- Size and layout of the connect data and server-info blob (only needed for display/debugging; we pass them through untouched).
- Whether the game calls `GetSendQueueInfo` for throttling. Returning 0/0 should be fine.
- The engine expects callbacks on DirectPlay worker threads and takes its own critical sections. Our
  objects should deliver callbacks from one worker thread, never from inside the game's own call.
