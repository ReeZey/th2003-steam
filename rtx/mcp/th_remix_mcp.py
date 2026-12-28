#!/usr/bin/env python3
"""MCP server for live RTX Remix tuning of Trophy Hunter 2003 (Linux/Proton, the rtx/ setup).

Talks to rtx/shim (d3dt.dll in the game folder) over 127.0.0.1:47812 and reads the game folder's Remix files.
No dependencies beyond Python 3 and, for screenshots, ffmpeg + xdotool + xwininfo (X11).

    th_remix_mcp.py "/path/to/Trophy Hunter 2003 RTX"      (or TH_GAME_DIR=...)

Register with Claude Code, for example:
    claude mcp add th-remix -- python3 /path/to/rtx/mcp/th_remix_mcp.py "/path/to/Trophy Hunter 2003 RTX"

Tools:
    remix_status          is the game running, frames, terrain draws, Remix API up
    remix_set_option      set any rtx.* option live (Remix's user layer, like the Alt+X menu)
    remix_terrain_unlit   turn the shim's terrain fix on or off live
    remix_terrain_debug   skip terrain passes live, to find what a terrain artefact comes from
    remix_trees           the shim's tree fix on or off live
    remix_sun             make the physical sky's sun follow the game's sun, or hold it to test a time of day
    remix_screenshot      capture the game window (it has to be visible) as an image
    remix_texture_tags    the texture tags set in the Alt+X menu, from the Remix log
    remix_persist_option  write an option into Game/rtx.conf, keeping its comments (applies at next start)
"""
import base64
import json
import os
import re
import socket
import subprocess
import sys
import tempfile

PORT = int(os.environ.get("TH_SHIM_PORT", "47812"))
GAME_DIR = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.environ.get("TH_GAME_DIR", "."))
PROTOCOL = "2025-06-18"
OPTION_RE = re.compile(r"^rtx\.[A-Za-z0-9_.]+$")


def shim(cmd, timeout=6.0):
    try:
        with socket.create_connection(("127.0.0.1", PORT), timeout=timeout) as s:
            s.sendall((cmd + "\n").encode())
            data = b""
            while not data.endswith(b"\n"):
                chunk = s.recv(4096)
                if not chunk:
                    break
                data += chunk
            return data.decode(errors="replace").strip() or "err no reply"
    except OSError as e:
        return f"err can't reach the game's control port 127.0.0.1:{PORT} ({e}); is the RTX copy running with thshim?"


def text(s, error=False):
    return {"content": [{"type": "text", "text": s}], "isError": error}


def run(args, **kw):
    return subprocess.run(args, capture_output=True, text=True, timeout=20, **kw)


def game_geometry():
    """x, y, w, h of the game's window, from xdotool + xwininfo."""
    r = run(["xdotool", "search", "--name", "^TH2003$"])
    for wid in r.stdout.split():
        info = run(["xwininfo", "-id", wid]).stdout
        vals = {k: int(v) for k, v in re.findall(r"(Absolute upper-left [XY]|Width|Height):\s+(-?\d+)", info)}
        if "Map State: IsViewable" in info and vals.get("Width", 0) >= 640:
            return vals["Absolute upper-left X"], vals["Absolute upper-left Y"], vals["Width"], vals["Height"]
    return None


def tool_status(_):
    reply = shim("status")
    return text(reply, reply.startswith("err"))


def tool_set_option(a):
    key, value = str(a.get("key", "")).strip(), str(a.get("value", "")).strip()
    if not OPTION_RE.match(key) or not value or "\n" in value:
        return text("key must look like rtx.some.option and value must be one line", True)
    reply = shim(f"set {key} {value}")
    note = ("" if not reply.startswith("ok") else
            "\n(The 32-bit bridge reports success even for unknown keys: check the result on screen. "
            "Options documented as needing a restart don't change live.)")
    return text(reply + note, reply.startswith("err"))


def tool_terrain_unlit(a):
    reply = shim(f"unlit {1 if a.get('enabled', True) else 0}")
    return text(reply, reply.startswith("err"))


def tool_terrain_debug(a):
    reply = shim(f"tdebug {int(a.get('mode', 0))}")
    return text(reply, reply.startswith("err"))


def tool_trees(a):
    reply = shim(f"trees {int(a.get('mode', 3))}")
    return text(reply, reply.startswith("err"))


def tool_sun(a):
    if "elevation" in a:
        reply = shim("sunfollow 0")
        if not reply.startswith("err"):
            reply = shim(f"set rtx.atmosphere.sunElevation {float(a['elevation'])}")
        return text(reply + " (follow off: set follow true to hand the sun back to the game)", reply.startswith("err"))
    reply = shim(f"sunfollow {1 if a.get('follow', True) else 0}")
    if "offset" in a and not reply.startswith("err"):
        reply = shim(f"sunoffset {int(a['offset'])}")
    return text(reply, reply.startswith("err"))


def tool_screenshot(a):
    g = game_geometry()
    if not g:
        return text("the game window isn't visible", True)
    x, y, w, h = g
    width = int(a.get("width", 1280))
    with tempfile.TemporaryDirectory() as tmp:
        out = os.path.join(tmp, "shot.png")
        r = run(["ffmpeg", "-loglevel", "error", "-y", "-f", "x11grab", "-video_size", f"{w}x{h}",
                 "-i", f"{os.environ.get('DISPLAY', ':0')}+{x},{y}", "-frames:v", "1",
                 "-vf", f"scale={width}:-1", out])
        if r.returncode or not os.path.exists(out):
            return text(f"ffmpeg failed: {r.stderr.strip()}", True)
        data = base64.b64encode(open(out, "rb").read()).decode()
    if a.get("save_as"):
        dest = os.path.join(GAME_DIR, "rtx-remix", "screenshots", os.path.basename(str(a["save_as"])))
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        open(dest, "wb").write(base64.b64decode(data))
    return {"content": [{"type": "image", "data": data, "mimeType": "image/png"}], "isError": False}


def tool_texture_tags(a):
    log = os.path.join(GAME_DIR, "rtx-remix", "logs", "remix-dxvk.log")
    try:
        lines = open(log, errors="replace").read().splitlines()
    except OSError as e:
        return text(f"can't read {log}: {e}", True)
    tags = [l for l in lines if re.search(r"textures - (added|removed)", l)]
    n = int(a.get("last", 30))
    return text("\n".join(tags[-n:]) or "no texture tags changed in the menu this session")


def tool_persist_option(a):
    key, value = str(a.get("key", "")).strip(), str(a.get("value", "")).strip()
    if not OPTION_RE.match(key) or not value or "\n" in value:
        return text("key must look like rtx.some.option and value must be one line", True)
    conf = os.path.join(GAME_DIR, "Game", "rtx.conf")
    lines = open(conf).read().splitlines() if os.path.exists(conf) else []
    pat = re.compile(r"^\s*" + re.escape(key) + r"\s*=")
    hits = [i for i, l in enumerate(lines) if pat.match(l)]
    comment = str(a.get("comment", "")).strip()
    if hits:
        lines[hits[0]] = f"{key} = {value}"
        for i in reversed(hits[1:]):
            del lines[i]
        what = "replaced"
    else:
        if comment:
            lines.append("# " + comment.replace("\n", " "))
        lines.append(f"{key} = {value}")
        what = "added"
    open(conf, "w").write("\n".join(lines) + "\n")
    return text(f"{what} '{key} = {value}' in {conf} (takes effect at the next start)")


TOOLS = {
    "remix_status": (tool_status, "Is the RTX game running: frames presented, terrain draws, Remix API state.",
                     {}),
    "remix_set_option": (tool_set_option, "Set an RTX Remix option (rtx.*) live in the running game, as the Alt+X "
                         "menu does. Not saved: use remix_persist_option for that.",
                         {"key": {"type": "string", "description": "e.g. rtx.terrainBaker.cascadeMap.levelHalfWidth"},
                          "value": {"type": "string", "description": "as in rtx.conf: 1.5, True, 0x1234ABCD, ..."}}),
    "remix_terrain_unlit": (tool_terrain_unlit, "Turn the shim's terrain fix (terrain drawn without the game's "
                            "time-of-day lighting, for the terrain baker) on or off live.",
                            {"enabled": {"type": "boolean"}}),
    "remix_terrain_debug": (tool_terrain_debug, "Terrain debugging in the shim: 0 off, 1 skip the base passes "
                            "(two texture sets), 2 skip the blended layer passes, 4 base passes without their detail "
                            "texture. Bits combine.",
                            {"mode": {"type": "integer"}}),
    "remix_trees": (tool_trees, "The shim's tree fix live: 0 off, 1 draw trees as cutouts, 2 colour from the texture "
                    "alone (far trees otherwise black), 3 both (default). Above 3: the cutout alpha threshold.",
                    {"mode": {"type": "integer"}}),
    "remix_sun": (tool_sun, "The physical sky's sun. By default the shim steers it from the game's own sun (its "
                  "strongest directional light), so it moves with the game clock. elevation: stop following and hold "
                  "the sun at this many degrees, to test a time of day. follow: true hands it back to the game.",
                  {"follow": {"type": "boolean"}, "elevation": {"type": "number"},
                   "offset": {"type": "integer", "description": "azimuth offset in degrees, 0 lines up with the game"}}),
    "remix_screenshot": (tool_screenshot, "Capture the game window as an image. The game has to be visible on "
                         "screen (and Remix only draws while it is in front).",
                         {"width": {"type": "integer", "description": "scaled width, default 1280"},
                          "save_as": {"type": "string", "description": "also save to rtx-remix/screenshots/"}}),
    "remix_texture_tags": (tool_texture_tags, "Texture tags added or removed in the Remix menu (Alt+X) this "
                           "session, from the Remix log, with their hashes.",
                           {"last": {"type": "integer", "description": "how many, default 30"}}),
    "remix_persist_option": (tool_persist_option, "Write an option into the game's Game/rtx.conf, replacing an "
                             "existing line or appending one, keeping comments. Applies at the next start.",
                             {"key": {"type": "string"}, "value": {"type": "string"},
                              "comment": {"type": "string", "description": "comment line for a new option"}}),
}
REQUIRED = {"remix_set_option": ["key", "value"], "remix_terrain_unlit": ["enabled"], "remix_terrain_debug": ["mode"], "remix_trees": ["mode"],
            "remix_persist_option": ["key", "value"]}


def handle(msg):
    method, mid = msg.get("method"), msg.get("id")
    if method == "initialize":
        result = {"protocolVersion": msg.get("params", {}).get("protocolVersion", PROTOCOL),
                  "capabilities": {"tools": {}},
                  "serverInfo": {"name": "th-remix", "version": "0.1"}}
    elif method == "tools/list":
        result = {"tools": [{"name": n, "description": d,
                             "inputSchema": {"type": "object", "properties": p, "required": REQUIRED.get(n, [])}}
                            for n, (_, d, p) in TOOLS.items()]}
    elif method == "tools/call":
        p = msg.get("params", {})
        entry = TOOLS.get(p.get("name"))
        if not entry:
            return {"jsonrpc": "2.0", "id": mid, "error": {"code": -32602, "message": "unknown tool"}}
        try:
            result = entry[0](p.get("arguments") or {})
        except Exception as e:  # report, don't die
            result = text(f"{type(e).__name__}: {e}", True)
    elif method == "ping":
        result = {}
    elif mid is None:
        return None  # notification
    else:
        return {"jsonrpc": "2.0", "id": mid, "error": {"code": -32601, "message": f"no method {method}"}}
    return {"jsonrpc": "2.0", "id": mid, "result": result}


def main():
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            reply = handle(json.loads(line))
        except json.JSONDecodeError:
            reply = {"jsonrpc": "2.0", "id": None, "error": {"code": -32700, "message": "parse error"}}
        if reply is not None:
            sys.stdout.write(json.dumps(reply) + "\n")
            sys.stdout.flush()


if __name__ == "__main__":
    main()
