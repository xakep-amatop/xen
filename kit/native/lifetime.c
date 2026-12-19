/* Exercise the real init/free functions at each allocation boundary. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>

struct domain;
struct ops { int (*domain_init)(struct domain *); void (*domain_free)(struct domain *); };
struct pending_irq { unsigned int irq; void *desc; };
struct vgic_irq_rank { unsigned int index; };
struct vgic_irq {
    unsigned int intid, hwintid, ap_list, irq_lock, refcount, targets, mpidr;
    void *vcpu, *target_vcpu;
    bool hw;
};
struct vgic_dist {
    unsigned int nr_spis, nr_espis, ctlr, lock, version, lpi_list_head, lpi_list_lock;
    struct pending_irq *pending_irqs;
    struct vgic_irq_rank *shared_irqs, *ext_shared_irqs;
    struct ops *handler;
    struct vgic_irq *spis;
    unsigned long *allocated_irqs;
    bool ready, initialized;
};
struct domain { struct { struct vgic_dist vgic; } arch; unsigned int domain_id; };

enum { NR_LOCAL_IRQS = 32, NR_GIC_SGI = 16, NR_ESPI_IRQS = 1024,
       VGIC_DEF_NR_SPIS = 960, ESPI_BASE_INTID = 4096,
       VGIC_NR_PRIVATE_IRQS = 32, GIC_V2 = 2 };
#define ROUNDUP(n, a) (((n) + (a) - 1) & ~((a) - 1))
#define BITS_TO_LONGS(n) (((n) + 8 * sizeof(long) - 1) / (8 * sizeof(long)))
#define DOMAIN_NR_RANKS(d) (((d)->arch.vgic.nr_spis + 31) / 32)
#define DOMAIN_NR_EXT_RANKS(d) (((d)->arch.vgic.nr_espis + 31) / 32)
#define EXT_RANK_IDX2NUM(idx) ((idx) + ESPI_BASE_INTID / 32)
#define vgic_num_irqs(d) ((d)->arch.vgic.nr_spis + 32)
#define min(a, b) ((a) < (b) ? (a) : (b))
#define atomic_set(p, n) (*(p) = (n))
#define spin_lock_init(p) (*(p) = 0)
#define INIT_LIST_HEAD(p) (*(p) = 1)
#define set_bit(i, p) (*(p) |= 1UL << (i))
#define dprintk(...) assert(0)
static int allocation, fail_on, outstanding, releases, backend_frees;

static void *allocate(size_t n, size_t size)
{
    if ( ++allocation == fail_on )
        return NULL;
    void *p = calloc(n ? n : 1, size);
    assert(p);
    outstanding++;
    return p;
}
#define xzalloc_array(type, n) allocate(n, sizeof(type))
static void xfree(void *p)
{
    if ( p ) { outstanding--; free(p); }
}
static int release_guest_irq(struct domain *d, unsigned int irq)
{
    assert(irq == 40 || irq == ESPI_BASE_INTID);
    releases++;
    return 0;
}
static void vgic_init_pending_irq(struct pending_irq *p, unsigned int virq) { p->irq = virq; }
static void vgic_rank_init(struct vgic_irq_rank *r, unsigned int i, unsigned int v) { r->index = i; }
static unsigned int espi_idx_to_intid(unsigned int i) { return ESPI_BASE_INTID + i; }
static unsigned int gic_number_espis(void) { return NR_ESPI_IRQS; }
static int init_backend(struct domain *d) { return 0; }
static void free_backend(struct domain *d) { backend_frees++; }
static int vgic_v2_map_resources(struct domain *d) { return 0; }
static struct vgic_irq *vgic_get_irq(struct domain *d, void *v, unsigned int irq)
{
    assert(d->arch.vgic.spis && irq - NR_LOCAL_IRQS < d->arch.vgic.nr_spis);
    return &d->arch.vgic.spis[irq - NR_LOCAL_IRQS];
}

#include "xen-functions.inc"

int main(void)
{
    struct ops ops = { init_backend, free_backend };
#ifdef CLASSIC
    const unsigned int nr_spis = ESPI_BASE_INTID;
    const int allocation_count = 4;
#else
    const unsigned int nr_spis = 64;
    const int allocation_count = 2;
#endif
    for ( fail_on = 1; fail_on <= allocation_count + 1; fail_on++ )
    {
        struct domain d = { .arch.vgic = { .version = GIC_V2, .handler = &ops } };
        allocation = releases = backend_frees = 0;
        int rc = domain_vgic_init(&d, nr_spis);
        assert(rc == (fail_on <= allocation_count ? -ENOMEM : 0));
        if ( !rc )
        {
#ifdef CLASSIC
            d.arch.vgic.pending_irqs[8].desc = &d;
            d.arch.vgic.pending_irqs[d.arch.vgic.nr_spis].desc = &d;
#else
            d.arch.vgic.spis[8].hw = true;
            d.arch.vgic.spis[8].hwintid = 40;
#endif
        }
        domain_vgic_free(&d);
        assert(outstanding == 0);
#ifdef CLASSIC
        assert(backend_frees == 1 && releases == (rc ? 0 : 2));
#else
        assert(!d.arch.vgic.nr_spis && releases == (rc ? 0 : 1));
#endif
    }
    return 0;
}
