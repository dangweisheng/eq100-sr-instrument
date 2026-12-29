#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Build the 云朵 EQ100 (q100) vid10010 v0 patched update.bin (OFFLINE only, no flashing).

- Compiles src/vid10010_q100.c with zig cc (arm-freestanding-eabi, cortex_a7, ARM mode).
- Patches two BL hooks in the original 云朵 update.bin:
    Hook1 0x2006B65C : bl 0x2008C1E4  -> bl PATCH_VA (hook_ncmlog_init)
    Hook2 0x200BF108 : bl 0x2006334C  -> bl hook_fb_push_ready
- Writes the RX code into the all-0xFF cave at VA 0x2027C000 (file 0x2BC000).
- Updates UPDF length field @0x20 = NEW_FW_SIZE and recomputes CRC-32/MPEG-2 @0x0C.
"""
from __future__ import annotations
import hashlib
import os
import struct
import subprocess
import sys
from pathlib import Path

PROJ = Path(__file__).resolve().parent
SRC_C = PROJ / "src" / "vid10010_q100.c"
SRC_LD = PROJ / "src" / "q100.ld"
BUILD = PROJ / "build"

# Stock firmware image (NOT included in this repo; supply your own dump copy).
# Default: ./update.bin next to this script, or override with env Q100_ORIG_UPDATE.
ORIG_UPDATE = Path(os.environ.get("Q100_ORIG_UPDATE", str(PROJ / "update.bin")))
ORIG_UPDATE_MD5 = "1a6202c18426bebf611ea40c386630f5"
ORIG_CRC = 0xA088A2A2

BASE_VA = 0x20000000
FW_FILE_OFF = 0x00040000
HOOK1_VA = 0x2006B65C
HOOK1_ORIG_INSN = 0xEB0082E0      # bl 0x2008C1E4
HOOK2_VA = 0x200BF108
HOOK2_ORIG_INSN = 0xEBFE908F      # bl 0x2006334C (fb_push_ready)

PATCH_VA = 0x2027C000
RX_SIZE = 0x00008000              # 32 KiB RX code/rodata
CTRL_VA = PATCH_VA + RX_SIZE      # 0x20284000 (RW control block, 4 KiB)
NEW_FW_SIZE = CTRL_VA + 0x1000 - BASE_VA   # 0x00285000

CRC_TBL = None


def crc32_mpeg2(buf: bytes | bytearray) -> int:
    global CRC_TBL
    if CRC_TBL is None:
        tbl = []
        for i in range(256):
            c = i << 24
            for _ in range(8):
                c = (((c << 1) ^ 0x04C11DB7) & 0xFFFFFFFF) if (c & 0x80000000) else ((c << 1) & 0xFFFFFFFF)
            tbl.append(c)
        CRC_TBL = tuple(tbl)
    c = 0xFFFFFFFF
    t = CRC_TBL
    for x in buf:
        c = ((c << 8) & 0xFFFFFFFF) ^ t[((c >> 24) ^ x) & 0xFF]
    return c


def find_zig() -> str:
    try:
        import ziglang  # type: ignore
        z = Path(ziglang.__file__).resolve().parent / "zig.exe"
        if z.is_file():
            return str(z)
    except Exception:
        pass
    import shutil
    z = shutil.which("zig")
    if z:
        return z
    raise RuntimeError("zig not found (pip install ziglang)")


def encode_arm_bl(src_va: int, dst_va: int) -> int:
    delta = dst_va - (src_va + 8)
    assert delta % 4 == 0
    return 0xEB000000 | ((delta >> 2) & 0x00FFFFFF)


def decode_arm_bl(insn: int, src_va: int) -> int:
    imm = insn & 0xFFFFFF
    if imm & 0x800000:
        imm -= 0x1000000
    return (src_va + 8 + imm * 4) & 0xFFFFFFFF


def compile_patch() -> tuple[bytes, dict]:
    from elftools.elf.elffile import ELFFile
    zig = find_zig()
    obj = BUILD / "vid10010_q100.o"
    elf = BUILD / "vid10010_q100.elf"
    common = ["cc", "--target=arm-freestanding-eabi", "-marm", "-mcpu=cortex_a7", "-mfloat-abi=soft"]
    subprocess.check_call([
        zig, *common,
        "-Os", "-Wall", "-Wextra",
        "-ffreestanding", "-fno-builtin", "-fno-pic", "-fno-pie",
        "-fno-stack-protector", "-fno-asynchronous-unwind-tables",
        "-fno-exceptions", "-fno-unwind-tables",
        "-c", str(SRC_C), "-o", str(obj),
    ])
    subprocess.check_call([
        zig, "cc", "--target=arm-freestanding-eabi", "-marm",
        "-nostdlib", "-static", "-Wl,--build-id=none",
        f"-Wl,-T,{SRC_LD}", str(obj), "-o", str(elf),
    ])

    with open(elf, "rb") as f:
        e = ELFFile(f)
        sec = e.get_section_by_name(".text")
        base = sec["sh_addr"]
        data = sec.data()
        symtab = e.get_section_by_name(".symtab")
        syms = {}
        for i in range(symtab.num_symbols()):
            s = symtab.get_symbol(i)
            if s.name and s["st_value"]:
                syms.setdefault(s.name, s["st_value"])

    assert base == PATCH_VA, f".text base {base:#x} != {PATCH_VA:#x}"
    assert len(data) <= RX_SIZE, f"code too large: {len(data)} > {RX_SIZE}"
    assert syms.get("hook_ncmlog_init") == PATCH_VA, "entry symbol misplaced"
    hook2 = syms.get("hook_fb_push_ready")
    assert hook2 is not None and PATCH_VA < hook2 < CTRL_VA, f"bad hook2 va: {hook2}"
    (BUILD / "vid10010_q100.bin").write_bytes(data)
    info = {"size": len(data), "base": base, "hook2": hook2, "syms": syms,
            "rx_end": syms.get("_rx_end", base + len(data))}
    print(f"[OK] compiled vid10010_q100.bin: {len(data)} B @0x{base:08X} "
          f"(limit={RX_SIZE}B, hook_fb_push_ready=0x{hook2:08X}, _rx_end=0x{info['rx_end']:08X})")
    return data, info


def main() -> int:
    BUILD.mkdir(parents=True, exist_ok=True)
    orig = bytearray(ORIG_UPDATE.read_bytes())
    assert len(orig) == 18344320, len(orig)
    assert hashlib.md5(orig).hexdigest() == ORIG_UPDATE_MD5, "orig update.bin MD5 mismatch"
    chk = bytearray(orig)
    chk[0x0C:0x10] = b"\x00" * 4
    assert crc32_mpeg2(chk) == ORIG_CRC, "orig CRC mismatch"
    assert struct.unpack_from("<I", orig, 0x20)[0] == 0x27B7AB
    print(f"[OK] orig update.bin verified: md5={ORIG_UPDATE_MD5} crc=0x{ORIG_CRC:08X}")

    code, info = compile_patch()

    patched = bytearray(orig)

    hook1_off = FW_FILE_OFF + (HOOK1_VA - BASE_VA)
    cur = struct.unpack_from("<I", patched, hook1_off)[0]
    assert cur == HOOK1_ORIG_INSN, f"hook1 orig insn mismatch: 0x{cur:08X}"
    new1 = encode_arm_bl(HOOK1_VA, PATCH_VA)
    struct.pack_into("<I", patched, hook1_off, new1)
    assert decode_arm_bl(new1, HOOK1_VA) == PATCH_VA
    print(f"[OK] Hook1 @0x{HOOK1_VA:08X}: 0x{cur:08X} -> 0x{new1:08X} (bl 0x{PATCH_VA:08X})")

    hook2_off = FW_FILE_OFF + (HOOK2_VA - BASE_VA)
    cur2 = struct.unpack_from("<I", patched, hook2_off)[0]
    assert cur2 == HOOK2_ORIG_INSN, f"hook2 orig insn mismatch: 0x{cur2:08X}"
    new2 = encode_arm_bl(HOOK2_VA, info["hook2"])
    struct.pack_into("<I", patched, hook2_off, new2)
    assert decode_arm_bl(new2, HOOK2_VA) == info["hook2"]
    print(f"[OK] Hook2 @0x{HOOK2_VA:08X}: 0x{cur2:08X} -> 0x{new2:08X} (bl 0x{info['hook2']:08X})")

    cave_off = FW_FILE_OFF + (PATCH_VA - BASE_VA)      # 0x2BC000
    end_off = FW_FILE_OFF + NEW_FW_SIZE                # 0x2C5000
    assert all(b == 0xFF for b in patched[cave_off:end_off]), "cave not empty (expected 0xFF)"
    patched[cave_off:end_off] = b"\x00" * (end_off - cave_off)
    patched[cave_off:cave_off + len(code)] = code

    assert struct.unpack_from("<I", patched, 0x20)[0] == 0x27B7AB
    struct.pack_into("<I", patched, 0x20, NEW_FW_SIZE)

    struct.pack_into("<I", patched, 0x0C, 0)
    new_crc = crc32_mpeg2(patched)
    struct.pack_into("<I", patched, 0x0C, new_crc)
    print(f"[OK] UPDF len 0x27B7AB -> 0x{NEW_FW_SIZE:X}; CRC 0x{ORIG_CRC:08X} -> 0x{new_crc:08X}")

    # strict byte-level invariance checks
    assert len(patched) == len(orig)
    assert patched[0x00:0x0C] == orig[0x00:0x0C]
    assert patched[0x10:0x20] == orig[0x10:0x20]
    assert patched[0x24:0x40000] == orig[0x24:0x40000]          # UPDF table / BANI / ROMA headers
    assert patched[0x40000:hook1_off] == orig[0x40000:hook1_off]
    assert patched[hook1_off + 4:hook2_off] == orig[hook1_off + 4:hook2_off]
    assert patched[hook2_off + 4:cave_off] == orig[hook2_off + 4:cave_off]
    assert patched[end_off:] == orig[end_off:], "BANI/ROMA must stay untouched"

    out = BUILD / "update_q100_v1.bin"
    out.write_bytes(patched)
    (BUILD / "vid10010_q100.bin").write_bytes(code)
    print(f"[DONE] {out}")
    print(f"       size={len(patched)} md5={hashlib.md5(patched).hexdigest()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())