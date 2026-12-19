/* Domain layout and register width at the eSPI boundary. */
#include <assert.h>
#include <stdbool.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>

typedef unsigned long paddr_t;
struct vgic_rdist_region { paddr_t base, size; unsigned int first_cpu; };
struct domain {
    struct { struct {
        struct vgic_rdist_region *rdist_regions;
        unsigned int nr_regions, intid_bits, nr_spis, ctlr;
#ifdef CONFIG_GICV3_ESPI
        unsigned int nr_espis;
#endif
        paddr_t dbase;
    } vgic; } arch;
    unsigned int max_vcpus;
    bool host_layout;
};
enum { ESPI_BASE_INTID = 4096, GUEST_GICV3_GICD_BASE = 0x1000,
       GUEST_GICV3_GICR0_BASE = 0x2000, GUEST_GICV3_RDIST_REGIONS = 1,
       GICV3_GICR_SIZE = 128 * 1024, MAX_VIRT_CPUS = 2,
       GUEST_GICV3_GICR0_SIZE = 2 * GICV3_GICR_SIZE, VGICD_CTLR_DEFAULT = 16 };
static struct {
    paddr_t dbase;
    struct vgic_rdist_region regions[1];
    unsigned int nr_rdist_regions, intid_bits;
} vgic_v3_hw = { 0x3000, {{0x4000, GUEST_GICV3_GICR0_SIZE, 0}}, 1, 16 };

#define vgic_num_irqs(d) ((d)->arch.vgic.nr_spis + 32)
#define espi_idx_to_intid(i) (ESPI_BASE_INTID + (i))
#define xzalloc_array(type, n) calloc(n, sizeof(type))
#define domain_use_host_layout(d) ((d)->host_layout)
#define vgic_v3_max_rdist_count(d) 1
#define rwlock_init(p) ((void)0)
#define radix_tree_init(p) ((void)0)
#define vgic_v3_its_init_domain(d) 0
#define register_mmio_handler(d, ops, base, size, priv) ((void)(base), (void)(size))
#define SZ_64K 65536
#define BUILD_BUG_ON(x) _Static_assert(!(x), #x)
#define min(a, b) ((a) < (b) ? (a) : (b))
#include "xen-functions.inc"

int main(void)
{
    const unsigned int counts[] = { 0, 32, 1024 };
    for ( unsigned int host = 0; host < 2; ++host )
        for ( unsigned int i = 0; i < 3; ++i )
        {
            struct domain d = { .arch.vgic.nr_spis = 960,
                                .max_vcpus = 2, .host_layout = host };
            unsigned int expected = 10;
#ifdef CONFIG_GICV3_ESPI
            d.arch.vgic.nr_espis = counts[i];
            if ( counts[i] ) expected = 13;
#else
            (void)counts;
#endif
            assert(!vgic_v3_domain_init(&d));
            assert(d.arch.vgic.intid_bits == (host ? 16 : expected));
            free(d.arch.vgic.rdist_regions);
        }
    return 0;
}
