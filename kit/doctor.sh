#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# No package installation and no network access.
set -eu
cd "$(dirname "$0")/.."
check() {
    local group=$1 item
    shift
    local missing=()
    for item in "$@"; do
        command -v "$item" >/dev/null || missing+=("$item")
    done
    printf '%-18s' "$group"
    if (( ${#missing[@]} )); then printf 'missing: %s\n' "${missing[*]}"; else echo OK; fi
}
a64=${CROSS_COMPILE:-aarch64-linux-gnu-}
qemu=${QEMU:-qemu-system-aarch64}
check native git python3 cc
check build make flex bison tar gcc python3 perl awk
check Arm64 "${a64}gcc" "${a64}ld" "${a64}objcopy"
check Arm32 arm-linux-gnueabihf-gcc arm-linux-gnueabihf-ld
check QEMU-tools fdtput timeout
check FVP-tools dtc cpio gzip
if command -v "$qemu" >/dev/null; then
    "$qemu" --version || echo 'QEMU could not start. Check its shared libraries.'
else
    echo "Missing emulator: $qemu"
fi
if command -v git >/dev/null; then
    n=0
    while read -r branch; do
        if git show-ref --verify --quiet "refs/heads/$branch"; then n=$((n+1)); fi
    done <branches.txt
    echo "Local branches: $n/32"
    if (( n < 32 )); then echo 'Run bash restore.sh in the handoff checkout.'; fi
fi
