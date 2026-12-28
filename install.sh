#!/usr/bin/env bash
# Install the TH2003 Steam patch into a Trophy Hunter 2003 v1.1 game folder.
#
#   ./install.sh "/path/to/Trophy Hunter 2003" [--max-detail]
#
#   --max-detail   also raise model/texture detail in Game/Aspen.cfg (backup kept as
#                  Aspen.cfg.before-maxdetail). Fixes trees switching to low-detail models up close.
#
# It copies the files from patch/ next to TH2003.exe. It never modifies TH2003.exe or Aspen.dll.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
GAME="${1:-}"
MAX_DETAIL=0
for a in "${@:2}"; do
    case "$a" in
        --max-detail) MAX_DETAIL=1 ;;
        *) echo "unknown option: $a" >&2; exit 2 ;;
    esac
done

if [[ -z "$GAME" || ! -f "$GAME/TH2003.exe" ]]; then
    echo "usage: $0 \"/path/to/Trophy Hunter 2003\" [--max-detail]" >&2
    echo "(the folder that contains TH2003.exe)" >&2
    exit 2
fi

# v1.1 (Nov 25, 2002) hashes
EXE_V11=522f66156a51cc70f625f3b41072c47f950ea3cf125917248b46fcdf66ae5d79
ASPEN_V11=19a32b34b048e7836e06bef6b10375b61d74967cfe1b3f00087bf3175a61371f
exe_sum="$(sha256sum "$GAME/TH2003.exe" | cut -d' ' -f1)"
aspen_sum="$(sha256sum "$GAME/Aspen.dll" 2>/dev/null | cut -d' ' -f1 || true)"
if [[ "$exe_sum" != "$EXE_V11" || "$aspen_sum" != "$ASPEN_V11" ]]; then
    echo "Warning: TH2003.exe / Aspen.dll are not the v1.1 files this patch was made for." >&2
    echo "         Install the official 1.1 patch first. Continuing anyway." >&2
fi

echo "Installing into: $GAME"
for f in wsock32.dll th-cursor-lock play-proton.sh steam_appid.txt steamnet.ini.example; do
    cp -f "$HERE/patch/$f" "$GAME/$f"
    echo "  + $f"
done
chmod +x "$GAME/play-proton.sh" "$GAME/th-cursor-lock"

# th-cursor-lock is a native Linux binary; rebuild it if the prebuilt one can't run here.
if ! ldd "$GAME/th-cursor-lock" >/dev/null 2>&1 || ldd "$GAME/th-cursor-lock" | grep -q 'not found'; then
    if command -v gcc >/dev/null; then
        echo "  rebuilding th-cursor-lock for this system..."
        gcc -O2 -o "$GAME/th-cursor-lock" "$HERE/tools/th-cursor-lock.c" -lX11 -lXfixes -lXi || \
            echo "  Warning: rebuild failed (needs libx11, libxfixes and libxi dev packages); the mouse lock won't work." >&2
    else
        echo "  Warning: th-cursor-lock can't run here (libX11/libXfixes/libXi missing?); the mouse lock won't work." >&2
    fi
fi

if [[ ! -f "$GAME/steam_api.dll" ]]; then
    echo
    echo "NOTE: steam_api.dll is not included. Put a 32-bit steam_api.dll next to TH2003.exe"
    echo "      (from the Steamworks SDK, redistributable/steam_api.dll). Without it the game"
    echo "      still runs, with LAN and direct-IP multiplayer only."
fi

if (( MAX_DETAIL )); then
    cfg="$GAME/Game/Aspen.cfg"
    if [[ -f "$cfg" ]]; then
        cp -n "$cfg" "$cfg.before-maxdetail"
        sed -i -e 's/^-TextureBits:16/-TextureBits:32/' -e '/^-CompressTextures/d' \
               -e 's/^-FirstMipLevel:[0-9]*/-FirstMipLevel:0/' -e 's/^-TexMaxSize:[0-9]*/-TexMaxSize:1024/' \
               -e 's/^-FirstMipModel:[0-9]*/-FirstMipModel:0/' -e 's/^-ShadowMapMaxSize:[0-9]*/-ShadowMapMaxSize:256/' "$cfg"
        echo "  raised detail settings in Game/Aspen.cfg (backup: Aspen.cfg.before-maxdetail)"
    else
        echo "  Game/Aspen.cfg doesn't exist yet - start the game once, then run this again with --max-detail."
    fi
fi

echo
echo "Done. Start Steam, then run:  \"$GAME/play-proton.sh\""
