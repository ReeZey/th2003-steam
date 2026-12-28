#!/usr/bin/env bash
# Set up RTX Remix (Remix Plus) for Trophy Hunter 2003 v1.1 on Linux/Proton.
#
#   rtx/install-rtx.sh "/path/to/Trophy Hunter 2003 RTX" /path/to/Remix_Plus_v2.2.1_for_x86_games.zip
#
# Use a COPY of your game folder: this replaces d3d8.dll, adds Remix next to TH2003.exe and patches
# Aspen.dll (backups are kept). The Steam patch is installed into it first if it isn't there yet.
#
# What it does:
#   - installs the Steam patch (../install.sh) if play-proton.sh is missing
#   - unpacks Remix Plus (the zip you downloaded from github.com/RemixPlus/remix-plus, x86 build)
#   - downloads crosire's d3d8to9 (Direct3D 8 -> 9, which Remix needs) and checks its sha256
#   - writes the Remix settings this game needs: Game/rtx.conf, Game/dxvk.conf, .trex/bridge.conf
#   - installs the water material mod (rtx-remix/mods/th2003-water)
#   - turns off the engine's own shadow maps and reflections in Game/Aspen.cfg (Remix replaces them)
#   - sets full texture detail in Game/Aspen.cfg (sharper textures; Remix texture tags depend on it)
#   - sets the game to the monitor's current resolution, so Remix needs no display mode switch
#   - patches Aspen.dll so mouse movement isn't lost at Remix frame rates (rtx/patch-aspen-mouse.py)
#
# play-proton.sh notices the Remix install by itself (d3d9.dll + .trex/) and sets the DLL
# overrides and th-cursor-lock flags it needs. See rtx/README.md.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
GAME="${1:-}"
ZIP="${2:-}"
if [[ -z "$GAME" || ! -f "$GAME/TH2003.exe" || -z "$ZIP" || ! -f "$ZIP" ]]; then
    echo "usage: $0 \"/path/to/game copy\" /path/to/Remix_Plus_vX_for_x86_games.zip" >&2
    exit 2
fi

D3D8TO9_URL=https://github.com/crosire/d3d8to9/releases/download/v1.17.0/d3d8.dll
D3D8TO9_SHA=900b33cd1cca7b0eefbc5915c3a7c5561946d5e087a5825263a8990e4f3cd706
REMIX_TESTED_SHA=bb128b68d47cf9932137e807698ca0f62bb2544ff02644bc36707303fa608e9a   # Remix Plus 2.2.1 x86

for tool in unzip curl python3 sha256sum; do
    command -v "$tool" >/dev/null || { echo "missing: $tool" >&2; exit 1; }
done

if [[ ! -f "$GAME/play-proton.sh" ]]; then
    "$HERE/../install.sh" "$GAME"
else
    # keep the launcher and mouse helper current (they know about Remix)
    cp -f "$HERE/../patch/play-proton.sh" "$HERE/../patch/th-cursor-lock" "$GAME/"
    chmod +x "$GAME/play-proton.sh" "$GAME/th-cursor-lock"
fi

echo "Remix: $ZIP"
if [[ "$(sha256sum "$ZIP" | cut -d' ' -f1)" != "$REMIX_TESTED_SHA" ]]; then
    echo "  Note: not the Remix Plus 2.2.1 x86 build this was tested with. Continuing."
fi
if unzip -l "$ZIP" | grep -q ' bin/'; then
    echo "  Warning: this looks like a 64-bit/other layout; TH2003 needs the *_for_x86_games* zip." >&2
fi
[[ -d "$GAME/.trex" ]] && rm -rf "$GAME/.trex"
unzip -oq "$ZIP" -d "$GAME"
echo "  + d3d9.dll, .trex/"

# d3d8to9: the game is Direct3D 8; Remix only hooks Direct3D 9.
if [[ -f "$GAME/d3d8.dll" ]] && ! cmp -s <(sha256sum < "$GAME/d3d8.dll" | cut -d' ' -f1) <(echo "$D3D8TO9_SHA"); then
    mv -f "$GAME/d3d8.dll" "$GAME/d3d8.dll.before-rtx"
    echo "  kept the old d3d8.dll as d3d8.dll.before-rtx"
fi
if [[ ! -f "$GAME/d3d8.dll" ]]; then
    tmp="$(mktemp)"
    curl -fsSL -o "$tmp" "$D3D8TO9_URL"
    if [[ "$(sha256sum "$tmp" | cut -d' ' -f1)" != "$D3D8TO9_SHA" ]]; then
        rm -f "$tmp"; echo "d3d8to9 download doesn't match the expected sha256; stopping." >&2; exit 1
    fi
    mv "$tmp" "$GAME/d3d8.dll"
    echo "  + d3d8.dll (d3d8to9 v1.17.0)"
fi

# Settings. Remix reads rtx.conf/dxvk.conf from Game/, because the game switches into that folder.
mkdir -p "$GAME/Game"
for f in rtx.conf dxvk.conf; do
    [[ -f "$GAME/Game/$f" ]] && ! cmp -s "$GAME/Game/$f" "$HERE/$f" && cp -f "$GAME/Game/$f" "$GAME/Game/$f.before-rtx"
    cp -f "$HERE/$f" "$GAME/Game/$f"
    echo "  + Game/$f"
done
cp -f "$HERE/bridge.conf" "$GAME/.trex/bridge.conf"
echo "  + .trex/bridge.conf"

# Replacement materials (Remix loads rtx-remix/mods/*/mod.usda): the river and lake water.
mkdir -p "$GAME/rtx-remix/mods"
cp -rf "$HERE/mods/th2003-water" "$GAME/rtx-remix/mods/"
echo "  + rtx-remix/mods/th2003-water"

cfg="$GAME/Game/Aspen.cfg"
if [[ -f "$cfg" ]]; then
    for opt in -NoShadows -NoReflections; do
        grep -qx -- "$opt" "$cfg" || echo "$opt" >> "$cfg"
    done
    echo "  Game/Aspen.cfg: engine shadow maps and reflections off"

    # Remix tags textures by a hash of their data, and the texture detail settings change that data.
    # Full detail, as install.sh --max-detail, so texture tags (rtx/TESTED.md) match every install.
    if ! cmp -s "$cfg" <(sed -e 's/^-TextureBits:16/-TextureBits:32/' -e '/^-CompressTextures/d' \
            -e 's/^-FirstMipLevel:[0-9]*/-FirstMipLevel:0/' -e 's/^-TexMaxSize:[0-9]*/-TexMaxSize:1024/' \
            -e 's/^-FirstMipModel:[0-9]*/-FirstMipModel:0/' "$cfg"); then
        cp -n "$cfg" "$cfg.before-maxdetail"
        sed -i -e 's/^-TextureBits:16/-TextureBits:32/' -e '/^-CompressTextures/d' \
               -e 's/^-FirstMipLevel:[0-9]*/-FirstMipLevel:0/' -e 's/^-TexMaxSize:[0-9]*/-TexMaxSize:1024/' \
               -e 's/^-FirstMipModel:[0-9]*/-FirstMipModel:0/' "$cfg"
    fi
    echo "  Game/Aspen.cfg: full texture detail (Remix texture tags depend on it)"

    # Remix switches the display to the game's resolution. Under Wine that crashes (winex11's
    # xvidmode fallback: "xf86vm_free_modes: Assertion ... failed") when the monitor doesn't offer
    # that mode, e.g. 1920x1080 on a 1920x1200 laptop panel. Use the monitor's current resolution,
    # so no mode switch is needed. TH_RES=WxH picks another one; TH_RES=keep leaves -Res alone.
    res="${TH_RES:-}"
    why="from TH_RES"
    [[ -n "$res" ]] || why="the monitor's current mode, so Remix doesn't switch modes"
    if [[ -z "$res" ]] && command -v xrandr >/dev/null && [[ -n "${DISPLAY:-}" ]]; then
        res="$(xrandr --query 2>/dev/null | awk '
            $2 == "connected" {
                g = ($3 == "primary") ? $4 : $3; sub(/\+.*/, "", g)
                if (g !~ /^[0-9]+x[0-9]+$/) next
                if ($3 == "primary") { print g; found = 1; exit }
                if (first == "") first = g
            }
            END { if (!found && first != "") print first }')"
    fi
    if [[ "$res" == keep ]]; then
        :
    elif [[ ! "$res" =~ ^[0-9]+x[0-9]+$ ]]; then
        echo "  Couldn't read the monitor's resolution; check that -Res in Game/Aspen.cfg is a mode"
        echo "  your monitor offers (xrandr), or the game may crash at start. TH_RES=WxH sets it."
    elif grep -q '^-Res:' "$cfg"; then
        if ! grep -q "^-Res:${res}x" "$cfg"; then
            cp -n "$cfg" "$cfg.before-res"
            sed -i -E "s/^-Res:[0-9]+x[0-9]+/-Res:${res}/" "$cfg"
        fi
        echo "  Game/Aspen.cfg: resolution $res ($why)"
    else
        echo "-Res:${res}x32" >> "$cfg"
        echo "  Game/Aspen.cfg: resolution $res ($why)"
    fi
else
    echo "  Game/Aspen.cfg doesn't exist yet: start the game once, then run this again."
fi

python3 -I "$HERE/patch-aspen-mouse.py" "$GAME/Aspen.dll" || \
    echo "  Warning: Aspen.dll not patched; the mouse will feel slow under Remix." >&2

echo
echo "Done. Start Steam, then run:  \"$GAME/play-proton.sh\""
echo "The first start compiles Remix shaders for a few minutes. Alt+X opens the Remix menu."
