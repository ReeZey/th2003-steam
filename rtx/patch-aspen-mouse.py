#!/usr/bin/env python3
"""Fix lost mouse movement in Trophy Hunter 2003 v1.1 when it runs at lower frame rates (RTX Remix).

The engine (Aspen.dll) opens the DirectInput mouse with a 16-event buffer and reads it once per
frame, at most 16 events, into a 16-slot array. Wine queues a separate event for every X and Y
step, so a fast mouse fills the buffer within milliseconds. At the 60-120 fps the game gets under
RTX Remix the buffer overflows and the rest of the movement is thrown away: the cursor and the
aim feel slow and less sensitive.

Two small patches fix it:
  1. the mouse buffer (DIPROP_BUFFERSIZE) holds 1024 events instead of 16, so nothing is dropped
     between frames;
  2. when a read comes back full (16 events), the game reads again until the buffer is empty. The
     game adds each event's movement into a running total, so it just gets all of it every frame.
     The extra jump lives in zero padding at the end of .text (VA 0x10111c70).

Every original byte is checked first, so the script refuses to touch any other Aspen.dll build.
A backup is written next to it (Aspen.dll.before-mousefix) unless one exists.

usage: patch-aspen-mouse.py /path/to/Aspen.dll [--check]
"""
import hashlib
import shutil
import struct
import sys

ASPEN_V11 = "19a32b34b048e7836e06bef6b10375b61d74967cfe1b3f00087bf3175a61371f"
BASE = 0x10000000          # .text: RVA == file offset in this build
CAVE = 0x10111C70


def rel(src_end, dst):
    return struct.pack("<i", dst - src_end)


cave = bytes.fromhex("83bda8feffff10")              # cmp dword [ebp-0x158], 16   (events read)
cave += b"\x0f\x85" + rel(CAVE + 13, 0x100C2BEA)    # jne <done>                  (buffer is empty)
cave += b"\xe9" + rel(CAVE + 18, 0x100C2840)        # jmp <read again>

PATCHES = [
    # mouse DIPROP_BUFFERSIZE: mov dword [ebp-0x1c], 16  ->  1024
    (0x100C2298, bytes.fromhex("c745e410000000"), bytes.fromhex("c745e4") + struct.pack("<I", 1024)),
    # the drain check, in padding
    (CAVE, b"\0" * len(cave), cave),
    # end of the event loop: jge <done>  ->  jge <drain check>
    (0x100C2944, bytes.fromhex("0f8da0020000"), b"\x0f\x8d" + rel(0x100C2944 + 6, CAVE)),
]


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    check_only = "--check" in sys.argv
    if len(args) != 1:
        print(__doc__.strip().splitlines()[-1], file=sys.stderr)
        return 2
    path = args[0]
    data = bytearray(open(path, "rb").read())

    def state():
        orig = all(data[va - BASE:va - BASE + len(o)] == o for va, o, _ in PATCHES)
        done = all(data[va - BASE:va - BASE + len(n)] == n for va, _, n in PATCHES)
        return orig, done

    orig, done = state()
    if done:
        print(f"{path}: mouse fix already applied")
        return 0
    if not orig or hashlib.sha256(data).hexdigest() != ASPEN_V11:
        print(f"{path}: not the Trophy Hunter 2003 v1.1 Aspen.dll; not patching", file=sys.stderr)
        return 1
    if check_only:
        print(f"{path}: v1.1, mouse fix not applied yet")
        return 0

    for va, _, new in PATCHES:
        data[va - BASE:va - BASE + len(new)] = new
    # grow .text's VirtualSize so it covers the drain check
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    text = pe + 24 + struct.unpack_from("<H", data, pe + 20)[0]
    assert data[text:text + 5] == b".text"
    vsize = struct.unpack_from("<I", data, text + 8)[0]
    vaddr = struct.unpack_from("<I", data, text + 12)[0]
    need = (CAVE - BASE) - vaddr + len(cave)          # 0x110c82
    struct.pack_into("<I", data, text + 8, max(vsize, (need + 15) & ~15))   # 0x110c90

    backup = path + ".before-mousefix"
    try:
        with open(backup, "xb") as f:
            shutil.copyfileobj(open(path, "rb"), f)
        print(f"  backup: {backup}")
    except FileExistsError:
        pass
    open(path, "wb").write(data)
    print(f"{path}: mouse fix applied (buffer 1024 events, drained every frame)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
