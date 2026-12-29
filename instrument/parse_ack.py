#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Parse an instrument 10003 net_update response/ack frame saved from the headunit.

Response frame (what the instrument sends back, 20-byte header):
  magic(4)=FF5AFFA5 | uint32 type | uint32 sub | uint32 status | uint32 payload_len | payload | FFA5FF5A
Request frame (what we send, 16-byte header):
  magic(4) | uint32 type | uint32 sub | uint32 payload_len | payload | FFA5FF5A
"""
import struct
import sys

MAGIC = bytes.fromhex("FF5AFFA5")
TAIL = bytes.fromhex("FFA5FF5A")


def main() -> int:
    path = sys.argv[1]
    want_t = int(sys.argv[2], 0) if len(sys.argv) > 2 else None
    want_s = int(sys.argv[3], 0) if len(sys.argv) > 3 else None
    b = open(path, "rb").read()
    print(f"{path}: {len(b)} bytes")
    if len(b) < 24:
        print("  TOO SHORT")
        return 2
    if b[:4] != MAGIC:
        print("  bad magic:", b[:16].hex())
        return 2
    t, sn, st, ln = struct.unpack_from("<IIII", b, 4)
    print(f"  type=0x{t:x} sub={sn} status=0x{st:x} len=0x{ln:x} ({ln}) tail_ok={b[-4:] == TAIL}")
    pay = b[20:20 + ln]
    print("  payload head:", pay[:48].hex())
    if want_t is not None and t != want_t:
        print("  !! unexpected type")
        return 1
    if want_s is not None and sn != want_s:
        print("  !! unexpected subtype")
        return 1
    if st != 1:
        print("  !! status != 1 (maybe failed?)")
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())