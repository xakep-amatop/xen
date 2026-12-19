#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Write only the resulting image path to stdout, so callers can use $(...).
set -euo pipefail
cd "$(dirname "$0")/.."
ref=${1:?Usage: kit/build.sh REF [classic|espi|its|new] [arm64|arm32] [debug|release]}
profile=${2:-classic}
arch=${3:-arm64}
mode=${4:-debug}
case $arch in
    arm64) cross=${CROSS_COMPILE:-aarch64-linux-gnu-} ;;
    arm32) cross=${CROSS_COMPILE:-arm-linux-gnueabihf-} ;;
    *) echo 'Expected arm64 or arm32' >&2; exit 2 ;;
esac
opts=(-e GICV2 -e VGICV2 -d NEW_VGIC -e GICV3 -d GICV3_ESPI -d HAS_ITS)
case $profile in
    classic) ;;
    espi) opts+=(-e GICV3_ESPI -e SBSA_VUART_CONSOLE) ;;
    its) [[ $arch == arm64 ]] || { echo 'ITS requires arm64' >&2; exit 2; }
         opts+=(-e UNSUPPORTED -e HAS_ITS) ;;
    new) opts+=(-e UNSUPPORTED -d GICV3 -e NEW_VGIC) ;;
    *) echo 'Expected classic, espi, its or new' >&2; exit 2 ;;
esac
case $mode in
    debug) opts+=(-e DEBUG) ;;
    release) opts+=(-d DEBUG) ;;
    *) echo 'Expected debug or release' >&2; exit 2 ;;
esac
rev=$(git rev-parse --verify --end-of-options "$ref^{commit}")
git cat-file -e "$rev:xen/Makefile"
mkdir -p out
dir=$(mktemp -d "$PWD/out/$arch-$profile-$mode-${rev:0:12}.XXXXXX")
mkdir "$dir/src" "$dir/obj" "$dir/tmp"
export TMPDIR="$dir/tmp"
log="$dir/build.log"
echo "Build $rev ($arch $profile $mode), log: $log" >&2
printf '%s\n' "$rev" > "$dir/revision"
trap 'tail -30 "$log" >&2' ERR
args=(-C "$dir/src/xen" O="$dir/obj" XEN_TARGET_ARCH="$arch" CROSS_COMPILE="$cross")
{
    git archive "$rev" | tar -xf - -C "$dir/src"
    git show -s --format='%ad git:%H' "$rev" > "$dir/src/.scmversion"
    make "${args[@]}" defconfig
    cfg="$dir/obj/.config"
    "$dir/src/xen/scripts/config" --file "$cfg" "${opts[@]}"
    make "${args[@]}" olddefconfig
    check_config() {
        local actual=n
        if grep -qx "CONFIG_$1=y" "$cfg"; then actual=y; fi
        if [[ $actual != "$2" ]]; then
            echo "Expected CONFIG_$1=$2, got $actual" >&2
            return 1
        fi
    }
    check_config GICV2 y
    check_config VGICV2 y
    if [[ $profile == new ]]; then check_config NEW_VGIC y
    else check_config NEW_VGIC n; check_config GICV3 y; fi
    if [[ $profile == its ]]; then check_config HAS_ITS y; else check_config HAS_ITS n; fi
    if [[ $profile == espi ]]; then check_config GICV3_ESPI y
    else check_config GICV3_ESPI n; fi
    if [[ $mode == debug ]]; then check_config DEBUG y; else check_config DEBUG n; fi
    make "${args[@]}" -j"${JOBS:-4}"
    test -s "$dir/obj/xen"
} >"$log" 2>&1
printf '%s\n' "$dir/obj/xen"
