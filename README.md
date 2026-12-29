# TH2003 Steam patch

Online multiplayer for **Trophy Hunter 2003** (v1.1) over **Steam**, now that GameSpy is gone.

The patch is a drop-in `wsock32.dll`. It replaces the game's DirectPlay 8 networking with:

- **Steam** (as Spacewar, appid 480): servers create Steam lobbies, and game traffic goes over Steam's relay network. No port forwarding needed.
- **Plain UDP**: LAN broadcast and direct IP, the same as the original game.

It also:

- blocks the dead GameSpy master-server lookups,
- skips the CD check (no disc needed),
- on Linux, keeps the mouse inside the game window (`th-cursor-lock`).

The game's own files are never modified. **This repo contains no game files**: you need your own copy of the game, updated to v1.1 with the official patch.

## What's in here

| path | what |
|---|---|
| `patch/` | the files that go next to `TH2003.exe` (prebuilt) |
| `install.sh` | Linux installer: copies `patch/` into your game folder |
| `src/` | wrapper source (`wsock32.dll`, 32-bit, MinGW) |
| `tools/th-cursor-lock.c` | Linux mouse-lock helper source |
| `tools/dptest.c` | standalone DirectPlay test harness |
| `RESEARCH.md` | how the game's networking works |

## Requirements

- Trophy Hunter 2003, patched to **v1.1**: `TH2003.exe` sha256 `522f6615…d79`, `Aspen.dll` sha256 `19a32b34…71f`.
- **Steam running**, for Steam multiplayer.
- A **32-bit `steam_api.dll`**. It isn't included here: take `redistributable_bin/steam_api.dll` from the [Steamworks SDK](https://partner.steamgames.com/downloads/steamworks_sdk.zip). Without it, the game still works with LAN and direct IP only.
- Linux: Proton (tested with Proton 11.0).

## Install

### Linux
```sh
./install.sh "/path/to/Trophy Hunter 2003" --max-detail
```
Then copy `steam_api.dll` into the game folder. `--max-detail` is optional: it raises model and texture detail in `Game/Aspen.cfg` (keeping a backup), which stops trees from switching to low-detail models up close.

Start Steam, then run:
```sh
"/path/to/Trophy Hunter 2003/play-proton.sh"
```
`play-proton.sh` uses the newest installed Proton and its own prefix (`../proton-prefix` next to the game folder), and it starts the mouse lock. Arguments are passed to the game. Overrides: `PROTON_DIR`, `TH_PREFIX`, `STEAM_ROOT`, `TH_CURSORLOCK=0`.

**Running from Steam instead:** add `TH2003.exe` as a non-Steam game, force Proton under Compatibility, and set the launch options to `WINEDLLOVERRIDES="wsock32=n,b" %command%`. This route has no mouse lock. You can also add `play-proton.sh` itself as the non-Steam game, without a compatibility tool.

### Windows
Copy `patch/wsock32.dll`, `patch/steam_appid.txt` and `steam_api.dll` next to `TH2003.exe`, start Steam, and run the game. No launch options are needed. Windows uses the `wsock32.dll` in the game folder automatically. Windows support hasn't been tested yet.

## Playing

- **Host:** *Multiplayer → Launch Server*, or run a dedicated server:
  ```
  TH2003.exe -Dedicated -NoGameSpy -GameType:Most -ServerName:MyServer -MaxPlayers:8 -TimeLimit:15
  ```
  Dedicated mode needs all of these arguments; without `-GameType` the normal game starts instead. With Steam running, the server creates a public lobby automatically.
- **Join:** *Multiplayer → Join Local Game* lists LAN servers **and** Steam lobbies. Lobbies refresh every 4 s.
- **Direct:** favorites and `-connect:` take an IP (`1.2.3.4:23456`) or a Steam host as `S<steamid64>`.
- **Steam friends list:** while you host or play on a Steam server, friends get **Join Game** (right-click your name) and you can **Invite to Game**. If their game is already running, clicking it (or accepting an invite) restarts TH2003 with `-connect:S<host>` and drops them straight into the server. If their game isn't running, Steam tries to start Spacewar instead, so start TH2003 first.
- *Join Internet Game with GameSpy* no longer works, because GameSpy is gone.

Every player needs **their own Steam account**. Your own lobbies are hidden from your own list.

## Configuration

Optional: copy `steamnet.ini.example` to `steamnet.ini` next to `TH2003.exe`. It covers Steam/UDP on or off, lobby visibility, port, logging, the no-CD toggle, and cursor clipping on Windows.

Environment overrides: `TH_NET_STEAM`, `TH_NET_UDP`, `TH_NET_LOG`, `TH_NET_PORT`, `TH_NET_LOGFILE`, `TH_CLIPCURSOR`.

Logs: `steamnet.log` (game) and `steamnet-server.log` (dedicated server), next to `TH2003.exe`.

## Linux notes

- Proton picks its built-in `wsock32` unless told otherwise. `play-proton.sh` sets `WINEDLLOVERRIDES=wsock32=n,b` for you.
- The mouse lock uses X11 pointer barriers, so nothing is written to the Wine prefix. Don't use Wine's `GrabFullscreen` option or gamescope instead: the first turns this game's screen black, and the game hangs at startup in the second.
- The prebuilt `th-cursor-lock` needs glibc 2.34+, libX11 and libXfixes. `install.sh` rebuilds it with gcc if it can't run.

## Building

```sh
make          # needs i686-w64-mingw32-gcc, plus gcc with libX11/libXfixes headers for th-cursor-lock
make patch    # copy fresh builds into patch/
```

## Status

| test | result |
|---|---|
| Harness server ↔ client over UDP (enum, info blob, connect, echo, disconnect) | ✅ |
| Game dedicated server + game client over UDP: listed in *Join Local Game*, join, spawn into the hunt | ✅ |
| No-CD | ✅ |
| Steam under Proton: login, lobby created, lobby search finds it | ✅ |
| Full Steam P2P match between two accounts | ⏳ not tested yet |
| Windows | ⏳ not tested yet |

*Not affiliated with Southlogic Studios, Infogrames/Atari or Valve. Trophy Hunter 2003 is © its respective owners.*
