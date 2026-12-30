#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Package the 云海 v1.09 SR patch inner instrument.zip (update.bin + original mcuapp.bin).

Outputs:
  build/patch_yunhai_v1.09.zip   (same inner layout as Cloud Sea's original instrument.zip)
  build/update_v1.09_sr_patch.bin is read from build/ by default (run build_yunhai_patch.py first)
"""
from __future__ import annotations
import hashlib
import os
import struct
import sys
import zipfile
from pathlib import Path

PROJ = Path(__file__).resolve().parent
BUILD = PROJ / "build"
PATCHED = Path(os.environ.get("YUNHAI_PATCH_BIN", str(BUILD / "update_v1.09_sr_patch.bin")))
MCUAPP = Path(os.environ.get("YUNHAI_ORIG_MCUAPP",
                              str(PROJ / "firmware" / "mcuapp_v1.09_original.bin")))
OUT_ZIP = BUILD / "patch_yunhai_v1.09.zip"

ORIG_PATCHED_SIZE = 20228032
NEW_FW_SIZE = 0x00299000
EXPECTED_MCUAPP_MD5 = "5d2486ce3af895a7448bb4d41e14ba1e"


def crc32_mpeg2(buf: bytes | bytearray) -> int:
    tbl = []
    for i in range(256):
        c = i << 24
        for _ in range(8):
            c = (((c << 1) ^ 0x04C11DB7) & 0xFFFFFFFF) if (c & 0x80000000) else ((c << 1) & 0xFFFFFFFF)
        tbl.append(c)
    c = 0xFFFFFFFF
    for x in buf:
        c = ((c << 8) & 0xFFFFFFFF) ^ tbl[((c >> 24) ^ x) & 0xFF]
    return c


def main() -> int:
    data = PATCHED.read_bytes()
    mcu = MCUAPP.read_bytes()
    assert len(data) == ORIG_PATCHED_SIZE, len(data)
    assert data[:4] == b"UPDF"
    assert struct.unpack_from("<I", data, 0x20)[0] == NEW_FW_SIZE, hex(struct.unpack_from("<I", data, 0x20)[0])
    chk = bytearray(data)
    chk[0x0C:0x10] = b"\x00" * 4
    hdr_crc = struct.unpack_from("<I", data, 0x0C)[0]
    assert crc32_mpeg2(chk) == hdr_crc, "patched update.bin CRC mismatch"
    assert hashlib.md5(mcu).hexdigest() == EXPECTED_MCUAPP_MD5, "mcuapp.bin MD5 mismatch"
    print(f"[OK] patched update.bin: len={len(data)} md5={hashlib.md5(data).hexdigest()} crc=0x{hdr_crc:08x}")
    print(f"[OK] mcuapp.bin: len={len(mcu)} md5={hashlib.md5(mcu).hexdigest()}")

    BUILD.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(OUT_ZIP, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        zi = zipfile.ZipInfo("mcuapp.bin", date_time=(2026, 12, 30, 0, 0, 0))
        zi.compress_type = zipfile.ZIP_DEFLATED
        z.writestr(zi, mcu)
        zi2 = zipfile.ZipInfo("update.bin", date_time=(2026, 12, 30, 0, 0, 0))
        zi2.compress_type = zipfile.ZIP_DEFLATED
        z.writestr(zi2, data)
    zbytes = OUT_ZIP.read_bytes()
    print(f"[OK] {OUT_ZIP.name}: size={len(zbytes)} ({len(zbytes):#x}) md5={hashlib.md5(zbytes).hexdigest()}")
    with zipfile.ZipFile(OUT_ZIP) as z:
        for i in z.infolist():
            print("   entry", i.filename, i.file_size, i.compress_size, "off", hex(i.header_offset))
        assert z.read("update.bin") == data
        assert z.read("mcuapp.bin") == mcu
    return 0


if __name__ == "__main__":
    sys.exit(main())
