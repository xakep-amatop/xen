#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Build a tiny Dom0 and check the guest result as well as the Xen shutdown.
set -euo pipefail
cd "$(dirname "$0")/.."
case ${1:-} in
    sgi) branch=gic-vgic-clear-queued-edge; tests=(sgi-pending-writes mixv2); cpus=1 ;;
    active) branch=gic-vgicv2-private-active; tests=(private-active); cpus=2 ;;
    ppi) branch=gic-vgicv2-ppi-disable; tests=(ppi-disable); cpus=1 ;;
    source) branch=gic-vgicv2-sgi-source; tests=(sgi-source); cpus=3 ;;
    cmdq) branch=gic-vits-enable-cmdq; tests=(queue); cpus=1 ;;
    *) echo 'Usage: kit/qemu.sh sgi|active|ppi|source|cmdq [REF]' >&2; exit 2 ;;
esac
profile=classic
gic=2,its=off
if [[ $1 == cmdq ]]; then profile=its; gic=3,its=on; fi
cross=${CROSS_COMPILE:-aarch64-linux-gnu-}
qemu=${QEMU:-qemu-system-aarch64}
"$qemu" --version | head -n 1
command -v fdtput >/dev/null || { echo 'Install device-tree-compiler' >&2; exit 1; }
if [[ -n ${XEN:-} ]]; then
    [[ $# == 1 && -s $XEN ]] || { echo 'Use either XEN=/path/to/xen or a Git ref' >&2; exit 2; }
    image=$XEN
else
    image=$(kit/build.sh "${2:-$branch}" "$profile" arm64 "${MODE:-debug}")
fi
mkdir -p out
machine=(-machine "virt,virtualization=on,gic-version=$gic" -accel tcg
         -cpu cortex-a57 -m 1024 -smp "$cpus" -nodefaults -display none
         -nic none -monitor none)
for test in "${tests[@]}"; do
    dir=$(mktemp -d "$PWD/out/qemu-$test.XXXXXX")
    echo "Image $image / log $dir/serial.log"
    sha256sum "$image" > "$dir/xen.sha256"
    "${cross}gcc" -c "kit/guest/$test.S" -o "$dir/guest.o"
    "${cross}ld" -Ttext=0 -e _start "$dir/guest.o" -o "$dir/guest.elf"
    "${cross}objcopy" -O binary "$dir/guest.elf" "$dir/Image"
    dtb="$dir/virt.dtb"
    "$qemu" "${machine[@]}" -machine "dumpdtb=$dtb" -serial null
    fdtput -p -t x "$dtb" /chosen '#address-cells' 2
    fdtput -t x "$dtb" /chosen '#size-cells' 2
    fdtput -t s "$dtb" /chosen xen,xen-bootargs "console=dtuart dom0_mem=256M dom0_max_vcpus=$cpus"
    fdtput -p -t s "$dtb" /chosen/module@50000000 compatible xen,linux-zimage xen,multiboot-module
    printf -v size '%x' "$(stat -c %s "$dir/Image")"
    fdtput -t x "$dtb" /chosen/module@50000000 reg 0 50000000 0 "$size"
    if ! timeout "${TIMEOUT_SEC:-60}" "$qemu" "${machine[@]}" -kernel "$image" -dtb "$dtb" \
        -device "loader,file=$dir/Image,addr=0x50000000,force-raw=on" \
        -serial stdio -no-reboot </dev/null >"$dir/serial.log" 2>&1 ||
       ! grep -q 'PASS:' "$dir/serial.log" ||
       ! grep -q 'Hardware Dom0 halted' "$dir/serial.log" ||
       grep -Eq 'FAIL:|Panic on CPU|SKIP:' "$dir/serial.log"; then
        tail -20 "$dir/serial.log" >&2
        exit 1
    fi
    grep -E 'PASS:|DISABLED:|ENABLED:' "$dir/serial.log"
done
