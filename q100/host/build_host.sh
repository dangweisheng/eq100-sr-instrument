#!/bin/sh
# Cross-compile q100_host for the head unit (aarch64 Android, static, no libc deps).
# Requires: zig (https://ziglang.org/download/ or pip install ziglang)
set -e
cd "$(dirname "$0")"
zig cc --target=aarch64-linux-musl -Os -static -s -I . q100_host.c -o q100_host -lm
ls -l q100_host
md5sum q100_host 2>/dev/null || true