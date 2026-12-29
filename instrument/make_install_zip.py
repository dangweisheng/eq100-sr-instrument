#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Build the q100 patch install package (OFFLINE only):
  build/patch_q100_v1.zip      : update.bin (= update_q100_v1.bin) + mcuapp.bin (600B placeholder)
  build/frames_patch/          : 0x71/0x73/0x74 frames for the instrument 10003 net_update channel
Same wire format as restore_q100.zip frames that were verified on 2026-12-28 01:31-01:33.
"""
from __future__ import annotations
import hashlib
import os
import struct
import zipfile
from pathlib import Path

PROJ = Path(__file__).resolve().parent
BUILD = PROJ / "build"
UPDATE = BUILD / "update_q100_v1.bin"
OUT_ZIP = BUILD / "patch_q100_v2.zip"
FRAMES = BUILD / "frames_patch"
ZIP_NAME = b"patch_q100_v2.zip"

# mcuapp placeholder: identical to restore_q100.zip's (0x258 bytes, 0xF72109AE @0x254)
def make_mcuapp() -> bytes:
    m = bytearray(0x258)
    struct.pack_into("<I", m, 0x254, 0xF72109AE)
    return bytes(m)


def frame(t: int, s: int, payload: bytes = b"") -> bytes:
    return bytes.fromhex("FF5AFFA5") + struct.pack("<III", t, s, len(payload)) + payload + bytes.fromhex("FFA5FF5A")


def main() -> int:
    data = UPDATE.read_bytes()
    assert len(data) == 18344320, len(data)
    UPDATE_MD5 = hashlib.md5(data).hexdigest()
    # quick header sanity
    assert data[:4] == b"UPD F"[:4] or data[:4] == bytes.fromhex("55504446")
    assert struct.unpack_from("<I", data, 0x20)[0] == 0x285000
    # CRC-32/MPEG-2 self-consistency of the file (same rule 0x20089c5c uses)
    from build_q100_patch import crc32_mpeg2
    chk = bytearray(data)
    chk[0x0C:0x10] = b"\x00" * 4
    c = crc32_mpeg2(chk)
    hdr_crc = struct.unpack_from("<I", data, 0x0C)[0]
    assert c == hdr_crc, f"crc mismatch: calc {c:#x} hdr {hdr_crc:#x}"
    print(f"[OK] update_q100_v1.bin md5={UPDATE_MD5} len={len(data)} crc=0x{hdr_crc:08x}")

    mcu = make_mcuapp()
    with zipfile.ZipFile(OUT_ZIP, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        zi = zipfile.ZipInfo("update.bin", date_time=(2026, 12, 28, 3, 0, 0))
        zi.compress_type = zipfile.ZIP_DEFLATED
        z.writestr(zi, data)
        zi2 = zipfile.ZipInfo("mcuapp.bin", date_time=(2026, 12, 28, 3, 0, 0))
        zi2.compress_type = zipfile.ZIP_DEFLATED
        z.writestr(zi2, mcu)
    zbytes = OUT_ZIP.read_bytes()
    print(f"[OK] {OUT_ZIP.name}: size={len(zbytes)} ({len(zbytes):#x}) md5={hashlib.md5(zbytes).hexdigest()}")
    with zipfile.ZipFile(OUT_ZIP) as z:
        for i in z.infolist():
            print("   entry", i.filename, i.file_size, i.compress_size, "off", hex(i.header_offset))
        assert z.read("update.bin") == data

    FRAMES.mkdir(parents=True, exist_ok=True)
    for old in FRAMES.glob("*.bin"):
        old.unlink()
    n = len(zbytes)
    md5b = hashlib.md5(zbytes).hexdigest().encode()
    nm = ZIP_NAME.ljust(0x80, b"\0")
    p1 = nm + struct.pack("<I", n) + md5b
    assert len(p1) == 0xa4
    (FRAMES / "f71_1.bin").write_bytes(frame(0x71, 1, p1))

    CH = 0xFA000
    off = 0
    i = 0
    while off < n:
        chunk = zbytes[off:off + CH]
        p2 = nm + struct.pack("<III", n, len(chunk), off) + chunk
        (FRAMES / ("b%02d.bin" % i)).write_bytes(frame(0x71, 2, p2))
        off += len(chunk)
        i += 1
        nchunks = i
    (FRAMES / "f71_3.bin").write_bytes(frame(0x71, 3))
    (FRAMES / "f71_4.bin").write_bytes(frame(0x71, 4, p1))
    (FRAMES / "f73_1.bin").write_bytes(frame(0x73, 1))
    (FRAMES / "f74_1.bin").write_bytes(frame(0x74, 1))
    print(f"[OK] frames_patch: {nchunks} chunks (CH={CH}), f71_1={os.path.getsize(FRAMES/'f71_1.bin')}B")
    for f in sorted(FRAMES.glob("*.bin")):
        print("   ", f.name, f.stat().st_size)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())