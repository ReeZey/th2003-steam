#!/usr/bin/env bash
# Launch Trophy Hunter 2003 through Proton with the steamnet wrapper (Steam multiplayer via Spacewar/480).
# Any arguments are passed to the game, e.g.:
#   ./play-proton.sh
#   ./play-proton.sh -connect:S76561198000000000
#   ./play-proton.sh -Dedicated -NoGameSpy -GameType:Most -ServerName:MyServer -MaxPlayers:8 -TimeLimit:15
#
# Overridable via environment:
#   PROTON_DIR   Proton install to use       (default: newest "Proton *" in Steam's common folder)
#   TH_PREFIX    Proton prefix for the game  (default: ../proton-prefix next to the game folder)
#   STEAM_ROOT   Steam install               (default: ~/.local/share/Steam)
#   TH_CURSORLOCK=0  don't keep the mouse inside the game window
set -euo pipefail

GAME_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
STEAM_ROOT="${STEAM_ROOT:-$HOME/.local/share/Steam}"
TH_PREFIX="${TH_PREFIX:-$(dirname "$GAME_DIR")/proton-prefix}"

if [[ -z "${PROTON_DIR:-}" ]]; then
    PROTON_DIR="$(ls -d "$STEAM_ROOT"/steamapps/common/Proton\ [0-9]* 2>/dev/null | sort -V | tail -1 || true)"
fi
if [[ ! -x "$PROTON_DIR/proton" ]]; then
    echo "Proton not found (looked in $STEAM_ROOT/steamapps/common). Set PROTON_DIR=/path/to/Proton." >&2
    exit 1
fi

if ! pgrep -x steam >/dev/null && ! pgrep -f 'ubuntu12_32/steam' >/dev/null; then
    echo "Warning: Steam doesn't seem to be running - Steam multiplayer won't work (LAN/IP still will)." >&2
fi

for f in wsock32.dll steam_api.dll; do
    [[ -f "$GAME_DIR/$f" ]] || echo "Warning: $f missing from $GAME_DIR" >&2
done
[[ -f "$GAME_DIR/steam_appid.txt" ]] || echo 480 > "$GAME_DIR/steam_appid.txt"

mkdir -p "$TH_PREFIX"
export STEAM_COMPAT_CLIENT_INSTALL_PATH="$STEAM_ROOT"
export STEAM_COMPAT_DATA_PATH="$TH_PREFIX"
export STEAM_COMPAT_INSTALL_PATH="$GAME_DIR"
export SteamAppId=480 SteamGameId=480
export WINEDLLOVERRIDES="wsock32=n,b${WINEDLLOVERRIDES:+;$WINEDLLOVERRIDES}"

# Keep the mouse pointer inside the game window while it's focused, so it can't wander onto another
# monitor and click other windows. Done from here (X11 pointer barriers via th-cursor-lock) rather than
# with Wine settings in the prefix. TH_CURSORLOCK=0 turns it off.
if [[ "${TH_CURSORLOCK:-1}" != 0 && -n "${DISPLAY:-}" && " $* " != *" -Dedicated "* ]]; then
    if [[ -x "$GAME_DIR/th-cursor-lock" ]]; then
        "$GAME_DIR/th-cursor-lock" -p $$ &
    else
        echo "Warning: th-cursor-lock missing - the mouse can leave the game window." >&2
    fi
fi

echo "Proton: $PROTON_DIR"
echo "Prefix: $TH_PREFIX"
cd "$GAME_DIR"
rc=0
"$PROTON_DIR/proton" run "$GAME_DIR/TH2003.exe" "$@" || rc=$?
# Steam "Join Game" restarts the game with -connect:. In case Proton returns when the first copy
# exits, wait until every process in the prefix is gone, so the mouse lock stays up meanwhile.
WINESERVER="$PROTON_DIR/files/bin/wineserver"
[[ -x "$WINESERVER" ]] || WINESERVER="$PROTON_DIR/dist/bin/wineserver"
if [[ -x "$WINESERVER" ]]; then
    WINEPREFIX="$TH_PREFIX/pfx" "$WINESERVER" -w || true
fi
exit "$rc"
