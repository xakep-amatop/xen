#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Arm FVP Base RevC (GICv3.1 eSPI) dom0less Linux DomU smoke test for
# GICD_TYPER.IDbits on virtual-layout domains:
#  - domu-espi (nr_spis = 4128 -> 64 eSPIs): expects ESPI=1 and IDbits=13
#  - domu-spi  (nr_spis = 64   -> 0 eSPIs):  expects ESPI=0 and IDbits=10
#
# Xen must be built with CONFIG_GICV3=y, CONFIG_GICV3_ESPI=y, and
# CONFIG_SBSA_VUART_CONSOLE=y.
set -euo pipefail

fvp=${FVP:?Set FVP to its local file path}
dtb_in=${DTB:?Set DTB to its local file path}
xen=${XEN:?Set XEN to the ARM64 Xen binary}
image=${IMAGE:?Set IMAGE to its local file path}
initrd=${INITRD:?Set INITRD to its local file path}
cross_cc=${CROSS_CC:-aarch64-linux-gnu-gcc}
cross_objcopy=${CROSS_OBJCOPY:-aarch64-linux-gnu-objcopy}
out=$(cd "$(dirname "$0")/.." && pwd)/out
mkdir -p "$out"
serial_log=${SERIAL_LOG:-$(mktemp "$out/espi.XXXXXXXX.serial")}
echo "Serial log $serial_log"
timeout_sec=${TIMEOUT_SEC:-180}

for f in "$fvp" "$dtb_in" "$xen" "$image" "$initrd"; do
    if [[ ! -f "$f" ]]; then
        echo "Missing required file: $f" >&2
        exit 1
    fi
done

work=$(mktemp -d "$out/espi-idbits.XXXXXXXX")
fvp_pid=""
cleanup() {
    if [[ -n "$fvp_pid" ]] && kill -0 "$fvp_pid" 2>/dev/null; then
        kill -9 "$fvp_pid" 2>/dev/null || true
        wait "$fvp_pid" 2>/dev/null || true
    fi
    rm -rf -- "$work"
}
trap cleanup EXIT
export TMPDIR="$work"

# 1. Tiny EL2 boot stub loaded at 0x80000000: x0 = DTB, x1..x3 = 0, jump to Xen.
cat > "$work/bootstub.S" <<'EOF'
.text
.global _start
_start:
    adr x0, dtb_addr
    ldr x0, [x0]
    mov x1, xzr
    mov x2, xzr
    mov x3, xzr
    adr x4, xen_addr
    ldr x4, [x4]
    br  x4
.balign 8
dtb_addr:
    .quad 0x80100000
xen_addr:
    .quad 0x80400000
EOF
"$cross_cc" -nostdlib -nostartfiles -Wl,-Ttext=0x80000000 -o "$work/bootstub.elf" "$work/bootstub.S"
"$cross_objcopy" -O binary "$work/bootstub.elf" "$work/bootstub.bin"

# 2. Static Arm64 userspace probe that reads virtual GICD_TYPER (0x03001008).
cat > "$work/gicd-typer-probe.c" <<'EOF'
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define GUEST_GICD_BASE 0x03001000ULL
#define GICD_TYPER_OFF  0x0004U

int main(int argc, char **argv)
{
    const char *tag = (argc > 1) ? argv[1] : "unknown";
    int expect_espi = (strcmp(tag, "espi") == 0);
    unsigned int expected_idbits = expect_espi ? 13U : 10U;
    volatile uint8_t *gicd;
    uint32_t typer;
    unsigned int espi, espi_range, espi_count, id_bits, it_lines;
    int fd;

    fd = open("/dev/mem", O_RDONLY | O_SYNC);
    if ( fd < 0 )
    {
        perror("open(/dev/mem)");
        return 2;
    }

    gicd = mmap(NULL, 0x1000, PROT_READ, MAP_SHARED, fd, (off_t)GUEST_GICD_BASE);
    if ( gicd == MAP_FAILED )
    {
        perror("mmap(GICD)");
        close(fd);
        return 2;
    }

    typer = *(const volatile uint32_t *)(gicd + GICD_TYPER_OFF);
    munmap((void *)gicd, 0x1000);
    close(fd);

    espi = (typer >> 8) & 1U;
    espi_range = (typer >> 27) & 0x1fU;
    espi_count = espi ? (32U * (espi_range + 1U)) : 0U;
    id_bits = ((typer >> 19) & 0x1fU) + 1U;
    it_lines = 32U * ((typer & 0x1fU) + 1U);

    printf("DOMU[%s]: GICD_TYPER=0x%08x ESPI=%u ESPI_count=%u IDbits=%u ITLines=%u\n",
           tag, typer, espi, espi_count, id_bits, it_lines);
    fflush(stdout);

    if ( (int)espi != expect_espi )
    {
        printf("FAIL: domu-%s unexpected ESPI=%u (expected %d)\n",
               tag, espi, expect_espi);
        return 1;
    }

    if ( expect_espi && espi_count != 64U )
    {
        printf("FAIL: domu-%s unexpected ESPI_count=%u (expected 64)\n",
               tag, espi_count);
        return 1;
    }

    if ( id_bits != expected_idbits )
    {
        printf("FAIL: domu-%s GICD_TYPER.IDbits=%u (expected %u)\n",
               tag, id_bits, expected_idbits);
        return 1;
    }

    printf("PASS: domu-%s GICD_TYPER.IDbits=%u (ESPI=%u, ESPI_count=%u)\n",
           tag, id_bits, espi, espi_count);
    return 0;
}
EOF
"$cross_cc" -O2 -Wall -Wextra -static -o "$work/gicd-typer-probe" "$work/gicd-typer-probe.c"

# 3. Overlay /espi-idbits-test and /gicd-typer-probe onto initrd.
cat > "$work/espi-idbits-test" <<'GUEST'
#!/bin/sh
set -u
export PATH=/sbin:/bin:/usr/sbin:/usr/bin
trap 'poweroff -f' EXIT
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev

tag=unknown
for arg in $(cat /proc/cmdline); do
    case "$arg" in
        espi_tag=*) tag=${arg#espi_tag=} ;;
    esac
done

/gicd-typer-probe "$tag" || true
echo "DONE: domu-$tag"
GUEST
chmod +x "$work/espi-idbits-test"

cp "$initrd" "$work/initrd.gz"
(cd "$work" && printf '%s\n' espi-idbits-test gicd-typer-probe |
    cpio --quiet -o -H newc -R 0:0 | gzip) >> "$work/initrd.gz"

# 4. Patch FVP GICv3 DTB with dom0less domu-espi and domu-spi nodes.
image_size=$(stat -Lc %s "$image")
initrd_size=$(stat -Lc %s "$work/initrd.gz")
printf -v image_size_hex '0x%x' "$image_size"
printf -v initrd_size_hex '0x%x' "$initrd_size"

dtc -I dtb -O dts -o "$work/fvp.dts" "$dtb_in" 2>/dev/null
cat >> "$work/fvp.dts" <<EOF

/ {
    psci {
        compatible = "disabled,psci";
        status = "disabled";
        /delete-property/ method;
    };

    timer {
        clock-frequency = <100000000>;
    };

    chosen {
        #address-cells = <2>;
        #size-cells = <2>;
        xen,xen-bootargs = "console=dtuart maxcpus=1 sync_console";

        domu-espi {
            compatible = "xen,domain";
            #address-cells = <2>;
            #size-cells = <2>;
            memory = <0 0x40000>;
            cpus = <1>;
            nr_spis = <4128>;
            vpl011;

            module@90000000 {
                compatible = "multiboot,kernel", "multiboot,module";
                reg = <0x0 0x90000000 0x0 ${image_size_hex}>;
                bootargs = "console=ttyAMA0 earlycon=pl011,0x22000000 rdinit=/espi-idbits-test iomem=relaxed espi_tag=espi panic=-1";
            };

            module@94000000 {
                compatible = "multiboot,ramdisk", "multiboot,module";
                reg = <0x0 0x94000000 0x0 ${initrd_size_hex}>;
            };
        };

        domu-spi {
            compatible = "xen,domain";
            #address-cells = <2>;
            #size-cells = <2>;
            memory = <0 0x40000>;
            cpus = <1>;
            nr_spis = <64>;
            vpl011;

            module@98000000 {
                compatible = "multiboot,kernel", "multiboot,module";
                reg = <0x0 0x98000000 0x0 ${image_size_hex}>;
                bootargs = "console=ttyAMA0 earlycon=pl011,0x22000000 rdinit=/espi-idbits-test iomem=relaxed espi_tag=spi panic=-1";
            };

            module@9c000000 {
                compatible = "multiboot,ramdisk", "multiboot,module";
                reg = <0x0 0x9c000000 0x0 ${initrd_size_hex}>;
            };
        };
    };
};
EOF
dtc -I dts -O dtb -p 0x10000 -o "$work/fvp.dtb" "$work/fvp.dts" 2>/dev/null

# 5. Launch Arm FVP Base RevC with GICv3.1 eSPI hardware enabled.
: > "$serial_log"
"$fvp" \
    --quantum=50000 --min-sync-latency=100 \
    -C bp.vis.disable_visualisation=1 \
    -C bp.secure_memory=0 \
    -C bp.refcounter.non_arch_start_at_default=1 \
    -C bp.pl011_uart0.uart_enable=1 \
    -C bp.pl011_uart0.unbuffered_output=1 \
    -C bp.pl011_uart0.out_file="$serial_log" \
    -C bp.terminal_0.start_telnet=0 \
    -C bp.terminal_1.start_telnet=0 \
    -C bp.terminal_2.start_telnet=0 \
    -C bp.terminal_3.start_telnet=0 \
    -C bp.ve_sysregs.exit_on_shutdown=1 \
    -C cache_state_modelled=0 \
    -C cluster0.has_el3=0 \
    -C cluster0.NUM_CORES=1 \
    -C cluster1.NUM_CORES=0 \
    -C gicv3.gicv2-only=0 \
    -C gic_distributor.has-two-security-states=0 \
    -C cluster0.gicv3.extended-interrupt-range-support=1 \
    -C gic_distributor.extended-spi-count=64 \
    -C gic_distributor.IRI-ID-bits=16 \
    -a cluster0.cpu0="$work/bootstub.elf" \
    --data cluster0.cpu0="$work/fvp.dtb@0x80100000" \
    --data cluster0.cpu0="$xen@0x80400000" \
    --data cluster0.cpu0="$image@0x90000000" \
    --data cluster0.cpu0="$work/initrd.gz@0x94000000" \
    --data cluster0.cpu0="$image@0x98000000" \
    --data cluster0.cpu0="$work/initrd.gz@0x9c000000" \
    >"$work/fvp.stdout" 2>&1 &
fvp_pid=$!

elapsed=0
while (( elapsed < timeout_sec )); do
    if grep -Fq 'DONE: domu-espi' "$serial_log" &&
       grep -Fq 'DONE: domu-spi' "$serial_log"; then
        break
    fi
    if grep -Eq 'Panic on CPU|Kernel panic' "$serial_log"; then
        break
    fi
    if ! kill -0 "$fvp_pid" 2>/dev/null; then
        break
    fi
    sleep 1
    elapsed=$((elapsed + 1))
done

kill -9 "$fvp_pid" 2>/dev/null || true
wait "$fvp_pid" 2>/dev/null || true
fvp_pid=""

grep -E 'GICv3:|DOMU\[|PASS:|FAIL:|DONE:|Panic on CPU|Kernel panic' "$serial_log" || true

grep -Fq 'DONE: domu-espi' "$serial_log"
grep -Fq 'DONE: domu-spi' "$serial_log"
grep -Fq 'PASS: domu-espi' "$serial_log"
grep -Fq 'PASS: domu-spi' "$serial_log"

if grep -Eq 'FAIL:|Panic on CPU|Kernel panic' "$serial_log"; then
    echo "FAIL: errors detected in $serial_log" >&2
    exit 1
fi

echo "PASS: Arm FVP GICv3.1 dom0less eSPI GICD_TYPER.IDbits smoke test"
