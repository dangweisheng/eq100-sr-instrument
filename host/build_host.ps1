#requires -Version 7
# Cross-compile q100_host for the head unit (aarch64 Android, static, no libc deps).
# Requires: zig (https://ziglang.org/download/ or pip install ziglang)
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
zig cc --target=aarch64-linux-musl -Os -static -s -I . q100_host.c -o q100_host -lm
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
Get-Item .\q100_host | Select-Object Length, Name
(Get-FileHash -Algorithm MD5 -LiteralPath .\q100_host).Hash.ToLower()