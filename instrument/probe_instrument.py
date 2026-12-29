#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""EQ100 instrument SR cast project - READ-ONLY compatibility probe.

Answers one question before anyone flashes another car:
"Does this car match the exact software versions this repo was built for?"

What it does (all read-only, nothing is written to /system or the instrument flash):
  * head unit (via adb, root shell): reads Android version, `id`, `mount`,
    and the installed com.dji.autoivi version.
  * instrument: sends ONLY the 0x70/1 status query to 192.168.2.100:10003
    (frame: FF5AFFA5 | type=0x70 | sub=1 | len=0 | FFA5FF5A) and reads the 512-byte
    reply payload (ASCII fields at offset 0, 64, 128; offset 128 = software version).
  * optionally validates a local stock `update.bin` copy: size, MD5, CRC-32/MPEG-2,
    UPDF length, both original hook instructions and the all-0xFF cave area.

It NEVER sends 0x71 / 0x73 / 0x74 and never writes to the instrument.
Exit code: 0 = compatible, 1 = not compatible, 2 = probe could not run.

Usage:
  python probe_instrument.py --serial <headunit-ip>:5557 --adb adb
  python probe_instrument.py --serial <headunit-ip>:5557 --update-bin path/to/update.bin
  python probe_instrument.py --resp-file resp_70.bin          # offline: parse saved reply
  python probe_instrument.py --update-bin update.bin          # offline: check stock fw only
"""
from __future__ import annotations

import argparse
import base64
import hashlib
import os
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

# ---- expected baseline (the exact versions this repo's patch was built & tested on) ----
EXPECT_ANDROID = "9"
EXPECT_AUTOIVI = "3.6.4.12121424"
EXPECT_INSTRUMENT_SW = "Q10000600HA0140006"
EXPECT_INSTRUMENT_ID1 = "26130026"
EXPECT_INSTRUMENT_ID2 = "8450555"

EXPECT_UPDATE_SIZE = 18344320
EXPECT_UPDATE_MD5 = "1a6202c18426bebf611ea40c386630f5"
EXPECT_UPDATE_CRC = 0xA088A2A2
EXPECT_UPDF_LEN = 0x27B7AB
BASE_VA = 0x20000000
FW_FILE_OFF = 0x00040000
HOOK1_VA = 0x2006B65C
HOOK1_ORIG_INSN = 0xEB0082E0
HOOK2_VA = 0x200BF108
HOOK2_ORIG_INSN = 0xEBFE908F
CAVE_FILE_OFF = 0x00040000 + (0x2027C000 - BASE_VA)   # 0x2BC000
CAVE_END_OFF = 0x00040000 + 0x00285000                  # 0x2C5000

# 0x70/1 status query request frame (20 bytes, verified on Q100)
REQ_70 = bytes.fromhex("FF5AFFA5") + struct.pack("<III", 0x70, 1, 0) + bytes.fromhex("FFA5FF5A")
MAGIC = bytes.fromhex("FF5AFFA5")
TAIL = bytes.fromhex("FFA5FF5A")
INSTR_ADDR = "192.168.2.100"
INSTR_PORT = 10003
REMOTE_DIR = "/data/local/tmp/q100_probe"


class Item:
    def __init__(self, level, name, expected="", actual="", note=""):
        self.level = level  # OK / FAIL / WARN / INFO
        self.name = name
        self.expected = expected
        self.actual = actual
        self.note = note


def show(items):
    for it in items:
        tag = {"OK": "[ OK ]", "FAIL": "[FAIL]", "WARN": "[WARN]", "INFO": "[INFO]"}[it.level]
        line = f"{tag} {it.name}"
        if it.expected != "" or it.actual != "":
            line += f"    期望: {it.expected or '-'}    实际: {it.actual or '-'}"
        if it.note:
            line += f"    ({it.note})"
        print(line)


def summary(items, title="结论"):
    fails = [i for i in items if i.level == "FAIL"]
    warns = [i for i in items if i.level == "WARN"]
    print(f"\n== {title} ==")
    if not fails:
        print("兼容：所有检查项通过。可以按 README 流程继续（仍请先确认你有恢复手段/备份）。")
        if warns:
            print(f"注意：有 {len(warns)} 条 WARN，请人工确认。")
        return 0
    print(f"不兼容/未通过：{len(fails)} 项 FAIL —— 不要刷写！")
    for f in fails:
        print(f"  - {f.name}: 期望 {f.expected or '-'} / 实际 {f.actual or '-'}")
    return 1


# --------------------------------------------------------------------------- CRC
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


# --------------------------------------------------------------------------- frames
def parse_frames(raw: bytes):
    """Return list of (type, sub, status, payload). Raises ValueError on bad structure."""
    out = []
    off = 0
    while off + 20 <= len(raw):
        if raw[off:off + 4] != MAGIC:
            raise ValueError(f"bad magic at offset {off}: {raw[off:off + 8].hex()}")
        t, sn, st, ln = struct.unpack_from("<IIII", raw, off + 4)
        end = off + 20 + ln + 4
        if end > len(raw):
            raise ValueError(f"truncated frame at {off}: need {end}, have {len(raw)}")
        pay = bytes(raw[off + 20:off + 20 + ln])
        tail = raw[off + 20 + ln:end]
        if tail != TAIL:
            raise ValueError(f"bad tail at {off}: {tail.hex()}")
        out.append((t, sn, st, pay))
        off = end
    if off != len(raw):
        raise ValueError(f"trailing bytes after last frame: {len(raw) - off}")
    return out


def cstr(pay: bytes, off: int, maxlen: int) -> str:
    seg = pay[off:off + maxlen]
    z = seg.find(b"\x00")
    if z >= 0:
        seg = seg[:z]
    return seg.decode("ascii", errors="replace").strip()


def maybe_b64(raw: bytes) -> bytes:
    """Allow --resp-file to point at either a raw binary capture or a base64 text copy."""
    if raw[:4] == MAGIC:
        return raw
    try:
        dec = base64.b64decode(b"".join(raw.split()), validate=True)
        if dec[:4] == MAGIC:
            return dec
    except Exception:
        pass
    return raw


def parse_70_reply(raw: bytes):
    items = []
    try:
        frames = parse_frames(raw)
    except ValueError as e:
        items.append(Item("FAIL", "0x70 响应结构", "magic/tail 合法的响应帧", f"解析失败: {e}"))
        return items
    f70 = [f for f in frames if f[0] == 0x70 and f[1] == 1]
    if not f70:
        items.append(Item("FAIL", "0x70 响应帧", "type=0x70 sub=1", f"未找到 (共 {len(frames)} 帧: {[(hex(f[0]), f[1]) for f in frames]})"))
        return items
    t, sn, st, pay = f70[0]
    if st != 1:
        items.append(Item("FAIL", "0x70 响应状态", "status=0x1", f"status=0x{st:x}"))
        return items
    items.append(Item("OK", "0x70 响应帧", "", f"type=0x70 sub=1 status=1 len={len(pay)}"))
    if len(pay) < 192:
        items.append(Item("FAIL", "0x70 响应长度", ">= 192 字节 (含 3 个字符串字段)", f"{len(pay)}"))
        return items
    id1 = cstr(pay, 0, 64)
    id2 = cstr(pay, 64, 64)
    sw = cstr(pay, 128, 64)
    items.append(Item("INFO", "仪表编号1 (payload+0)", "", id1 or "(空)"))
    items.append(Item("INFO", "仪表编号2 (payload+64)", "", id2 or "(空)"))
    items.append(Item("OK" if sw == EXPECT_INSTRUMENT_SW else "FAIL",
                      "仪表软件版本 (payload+128)", EXPECT_INSTRUMENT_SW, sw or "(空)"))
    if id1 != EXPECT_INSTRUMENT_ID1:
        items.append(Item("WARN", "仪表编号1 与基线不同", EXPECT_INSTRUMENT_ID1, id1 or "(空)"))
    if id2 != EXPECT_INSTRUMENT_ID2:
        items.append(Item("WARN", "仪表编号2 与基线不同", EXPECT_INSTRUMENT_ID2, id2 or "(空)"))
    return items


# --------------------------------------------------------------------------- adb
def adb_cmd(adb: str, serial: str, args, timeout=60):
    p = subprocess.run([adb, "-s", serial] + list(args), stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, timeout=timeout)
    return p.returncode, p.stdout.decode("utf-8", errors="replace")


def ensure_adb_online(adb: str, serial: str):
    if ":" in serial:
        try:
            subprocess.run([adb, "connect", serial], stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, timeout=15)
        except Exception:
            pass
    out = ""
    for _ in range(8):
        try:
            rc, out = adb_cmd(adb, serial, ["get-state"], timeout=10)
        except FileNotFoundError:
            return False, f"找不到 adb 可执行文件: {adb}"
        except Exception as e:
            rc, out = 1, str(e)
        if rc == 0 and "device" in out:
            return True, ""
        time.sleep(1)
    return False, f"adb 设备未就绪: {out.strip() if 'out' in dir() else ''}"


def headunit_checks(adb: str, serial: str):
    items = []

    def sh(cmd):
        return adb_cmd(adb, serial, ["shell", cmd], timeout=30)[1].strip()

    # Android version
    try:
        rel = sh("getprop ro.build.version.release").splitlines()[-1].strip() if sh("getprop ro.build.version.release") else ""
    except Exception as e:
        rel = f"ERR {e}"
    items.append(Item("OK" if rel == EXPECT_ANDROID else "FAIL", "车机 Android 版本", EXPECT_ANDROID, rel or "(空)"))

    # root?
    try:
        uid = sh("id")
    except Exception as e:
        uid = f"ERR {e}"
    is_root = "uid=0" in uid
    items.append(Item("OK" if is_root else "FAIL", "adb shell 是否 root", "uid=0(...)", uid[:80] or "(空)"))

    # autoivi package version
    try:
        pkg = sh("dumpsys package com.dji.autoivi | grep -m1 versionName")
    except Exception as e:
        pkg = f"ERR {e}"
    ver = pkg.split("=", 1)[1].strip() if "=" in pkg else ""
    items.append(Item("OK" if ver == EXPECT_AUTOIVI else "FAIL", "com.dji.autoivi 版本", EXPECT_AUTOIVI, ver or "(未安装/未找到)"))

    # /system writable? (read-only check via mount flags)
    try:
        mnt = sh("mount | grep -E ' /system ' | head -1")
    except Exception as e:
        mnt = f"ERR {e}"
    rw = " rw," in mnt or mnt.split("(")[-1].startswith("rw")
    items.append(Item("OK" if rw else "WARN", "/system 挂载为可写", "rw", mnt[:90] if mnt else "(未找到 /system)"))
    return items


def query_instrument_70(adb: str, serial: str):
    """Send the read-only 0x70/1 query from the head unit and return raw response bytes."""
    rc, out = adb_cmd(adb, serial, ["shell", f"mkdir -p {REMOTE_DIR}"])
    if rc != 0:
        raise RuntimeError(f"mkdir remote failed: {out.strip()}")
    fd, tmp = tempfile.mkstemp(prefix="q100_req70_", suffix=".bin")
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(REQ_70)
        subprocess.run([adb, "-s", serial, "push", tmp, f"{REMOTE_DIR}/req70.bin"],
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30, check=True)
    finally:
        try:
            os.unlink(tmp)
        except OSError:
            pass
    # same pipeline as the verified post-0x74 liveness check (0x70 only, read-only)
    cmd = (f"cd {REMOTE_DIR} && rm -f resp70.bin && timeout 30 sh -c "
           f"'(cat req70.bin; sleep 3) | toybox nc -w 2 {INSTR_ADDR} {INSTR_PORT} > resp70.bin'; wc -c < resp70.bin")
    try:
        rc, out = adb_cmd(adb, serial, ["shell", cmd], timeout=60)
    except subprocess.TimeoutExpired:
        raise RuntimeError("0x70 查询超时（60 秒）—— 检查仪表 NCM 链路 / 10003 端口")
    size = 0
    for tok in out.split():
        if tok.strip().isdigit():
            size = int(tok.strip())
    if size == 0:
        raise RuntimeError(f"仪表无响应（0 字节）：检查车机到 {INSTR_ADDR}:{INSTR_PORT} 是否通、仪表是否上电\n{out.strip()}")
    rc, b64 = adb_cmd(adb, serial, ["shell", f"toybox base64 {REMOTE_DIR}/resp70.bin"], timeout=60)
    if rc != 0:
        raise RuntimeError(f"读取响应文件失败: {b64.strip()}")
    raw = base64.b64decode("".join(b64.split()))
    return raw


# --------------------------------------------------------------------------- update.bin
def check_update_bin(path: str):
    items = []
    p = Path(path)
    if not p.is_file():
        items.append(Item("FAIL", "原厂 update.bin 文件", path, "不存在"))
        return items
    data = p.read_bytes()
    items.append(Item("OK" if len(data) == EXPECT_UPDATE_SIZE else "FAIL", "update.bin 大小",
                      str(EXPECT_UPDATE_SIZE), str(len(data))))
    md5 = hashlib.md5(data).hexdigest()
    items.append(Item("OK" if md5 == EXPECT_UPDATE_MD5 else "FAIL", "update.bin MD5",
                      EXPECT_UPDATE_MD5, md5))
    if len(data) < CAVE_END_OFF:
        items.append(Item("FAIL", "update.bin 结构检查", "完整文件", "文件过短，跳过后续结构检查"))
        return items

    # CRC-32/MPEG-2 over the whole file with the CRC field @0x0C zeroed
    hdr_crc = struct.unpack_from("<I", data, 0x0C)[0]
    chk = bytearray(data)
    chk[0x0C:0x10] = b"\x00" * 4
    calc = crc32_mpeg2(chk)
    ok_crc = (hdr_crc == calc == EXPECT_UPDATE_CRC)
    items.append(Item("OK" if ok_crc else "FAIL", "update.bin CRC32/MPEG-2",
                      f"0x{EXPECT_UPDATE_CRC:08X}", f"hdr=0x{hdr_crc:08X} calc=0x{calc:08X}"))

    updf_len = struct.unpack_from("<I", data, 0x20)[0]
    items.append(Item("OK" if updf_len == EXPECT_UPDF_LEN else "FAIL", "UPDF 长度 @0x20",
                      f"0x{EXPECT_UPDF_LEN:X}", f"0x{updf_len:X}"))

    h1 = struct.unpack_from("<I", data, FW_FILE_OFF + (HOOK1_VA - BASE_VA))[0]
    items.append(Item("OK" if h1 == HOOK1_ORIG_INSN else "FAIL", "Hook1 原始指令 @0x2006B65C",
                      f"0x{HOOK1_ORIG_INSN:08X}", f"0x{h1:08X}"))

    h2 = struct.unpack_from("<I", data, FW_FILE_OFF + (HOOK2_VA - BASE_VA))[0]
    items.append(Item("OK" if h2 == HOOK2_ORIG_INSN else "FAIL", "Hook2 原始指令 @0x200BF108",
                      f"0x{HOOK2_ORIG_INSN:08X}", f"0x{h2:08X}"))

    cave = data[CAVE_FILE_OFF:CAVE_END_OFF]
    all_ff = all(b == 0xFF for b in cave)
    items.append(Item("OK" if all_ff else "FAIL", "补丁代码洞 (cave) 全 0xFF",
                      "0xFF x 36864", "0xFF x 36864" if all_ff else "存在非 0xFF 字节（固件版本不同）"))
    return items


# --------------------------------------------------------------------------- main
def main() -> int:
    ap = argparse.ArgumentParser(
        description="EQ100 instrument SR cast - read-only compatibility probe (never sends 0x71/0x73/0x74)")
    ap.add_argument("--serial", help="车机 adb 地址, 例如 <车机IP>:5557 (会先 adb connect)")
    ap.add_argument("--adb", default="adb", help="adb 可执行文件路径 (默认 PATH 里的 adb)")
    ap.add_argument("--resp-file", help="离线模式: 已保存的 0x70 响应文件 (原始二进制或 base64)")
    ap.add_argument("--update-bin", help="可选: 本地原厂 update.bin 副本, 校验 MD5/CRC/hook/cave")
    ap.add_argument("--save-resp", help="把本次 0x70 原始响应另存到该文件")
    args = ap.parse_args()

    if not args.serial and not args.resp_file and not args.update_bin:
        ap.print_help()
        print("\n至少指定 --serial / --resp-file / --update-bin 之一", file=sys.stderr)
        return 2

    all_items = []
    probe_ok = True

    if args.serial:
        online, err = ensure_adb_online(args.adb, args.serial)
        if not online:
            print(f"[ERROR] {err}")
            return 2
        print(f"== 车机检查（只读: getprop / dumpsys / id / mount）  serial={args.serial} ==")
        hu = headunit_checks(args.adb, args.serial)
        show(hu)
        all_items += hu

        print("\n== 仪表 0x70 只读查询（只发 0x70/1，不写任何内容） ==")
        try:
            raw = query_instrument_70(args.adb, args.serial)
            if args.save_resp:
                Path(args.save_resp).write_bytes(raw)
                print(f"       原始响应已保存: {args.save_resp} ({len(raw)} bytes)")
            ins = parse_70_reply(raw)
            show(ins)
            all_items += ins
        except Exception as e:
            probe_ok = False
            print(f"[FAIL] 0x70 查询失败: {e}")
            all_items.append(Item("FAIL", "仪表 0x70 查询", "512 字节响应", str(e)))
    elif args.resp_file:
        print(f"== 仪表 0x70 响应解析（离线文件 {args.resp_file}） ==")
        try:
            raw = maybe_b64(Path(args.resp_file).read_bytes())
            ins = parse_70_reply(raw)
            show(ins)
            all_items += ins
        except Exception as e:
            print(f"[ERROR] 读取响应文件失败: {e}")
            return 2

    if args.update_bin:
        print(f"\n== 原厂固件 update.bin 校验（{args.update_bin}） ==")
        ub = check_update_bin(args.update_bin)
        show(ub)
        all_items += ub

    if not all_items:
        return 2
    return summary(all_items, "结论")


if __name__ == "__main__":
    sys.exit(main())