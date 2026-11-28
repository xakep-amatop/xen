/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * xen/arch/arm/vgic.c
 *
 * ARM Virtual Generic Interrupt Controller support
 *
 * Ian Campbell <ian.campbell@citrix.com>
 * Copyright (c) 2011 Citrix Systems.
 */

#include <xen/bitops.h>
#include <xen/lib.h>
#include <xen/init.h>
#include <xen/domain_page.h>
#include <xen/softirq.h>
#include <xen/irq.h>
#include <xen/sched.h>
#include <xen/perfc.h>

#include <asm/event.h>
#include <asm/current.h>

#include <asm/mmio.h>
#include <asm/gic.h>
#include <asm/gic_v3_defs.h>
#include <asm/gic_v3_its.h>
#include <asm/vgic.h>


/*
 * The allocated_irqs bitmap is compressed: eSPI bits immediately follow
 * regular IRQ bits, skipping the gap in the INTID space.
 *
 *   +-----------+-----------+-------------------+-------------------+
 *   |   SGIs    |   PPIs    |       SPIs        |       eSPIs       |
 *   +-----------+-----------+-------------------+-------------------+
 *   0           16          32                  vgic_num_irqs(d)
 *
 * INTID ESPI_BASE_INTID maps to bitmap index vgic_num_irqs(d).
 * The following idx_to_virq() and virq_to_idx() convert between INTIDs
 * and bitmap indexes.
 *
 * See also the allocated_irqs comment in struct vgic_dist.
 */
static inline unsigned int idx_to_virq(struct domain *d, unsigned int idx)
{
    if ( idx >= vgic_num_irqs(d) )
        return espi_idx_to_intid(idx - vgic_num_irqs(d));

    return idx;
}

static inline unsigned int virq_to_idx(struct domain *d, unsigned int virq)
{
    ASSERT(IS_ENABLED(CONFIG_GICV3_ESPI) || !is_espi(virq));

    if ( IS_ENABLED(CONFIG_GICV3_ESPI) && is_espi(virq) )
        return espi_intid_to_idx(virq) + vgic_num_irqs(d);

    return virq;
}

bool vgic_is_valid_line(struct domain *d, unsigned int virq)
{
#ifdef CONFIG_GICV3_ESPI
    if ( virq >= ESPI_BASE_INTID &&
         virq < espi_idx_to_intid(d->arch.vgic.nr_espis) )
        return true;
#endif

    return virq < vgic_num_irqs(d);
}

#ifdef CONFIG_GICV3_ESPI
/*
 * Since eSPI indexes start from 4096 and numbers from 1024 to
 * 4095 are forbidden, we need to check both lower and upper
 * limits for ranks.
 */
static inline bool is_valid_espi_rank(struct domain *d, unsigned int rank)
{
    return rank >= EXT_RANK_MIN &&
           EXT_RANK_NUM2IDX(rank) < DOMAIN_NR_EXT_RANKS(d);
}

static inline struct vgic_irq_rank *vgic_get_espi_rank(struct vcpu *v,
                                                       unsigned int rank)
{
    return &v->domain->arch.vgic.ext_shared_irqs[EXT_RANK_NUM2IDX(rank)];
}

static inline struct pending_irq *espi_to_pending(const struct domain *d,
                                                  unsigned int irq)
{
    unsigned int idx = espi_intid_to_idx(irq) + d->arch.vgic.nr_spis;

    return &d->arch.vgic.pending_irqs[idx];
}

#else
static inline bool is_valid_espi_rank(struct domain *d, unsigned int rank)
{
    return false;
}

/*
 * This function is stub and will not be called if CONFIG_GICV3_ESPI=n,
 * because in this case, is_valid_espi_rank will always return false.
 */
static inline struct vgic_irq_rank *vgic_get_espi_rank(struct vcpu *v,
                                                       unsigned int rank)
{
    ASSERT_UNREACHABLE();
    return NULL;
}

static inline struct pending_irq *espi_to_pending(const struct domain *d,
                                                  unsigned int irq)
{
    ASSERT_UNREACHABLE();
    return NULL;
}
#endif

static inline struct vgic_irq_rank *vgic_get_rank(struct vcpu *v,
                                                  unsigned int rank)
{
    if ( rank == 0 )
        return v->arch.vgic.private_irqs;
    else if ( rank <= DOMAIN_NR_RANKS(v->domain) )
        return &v->domain->arch.vgic.shared_irqs[rank - 1];
    else if ( is_valid_espi_rank(v->domain, rank) )
        return vgic_get_espi_rank(v, rank);
    else
        return NULL;
}

/*
 * Returns rank corresponding to a GICD_<FOO><n> register for
 * GICD_<FOO> with <b>-bits-per-interrupt.
 */
struct vgic_irq_rank *vgic_rank_offset(struct vcpu *v, unsigned int b,
                                       unsigned int n, unsigned int s)
{
    unsigned int rank = REG_RANK_NR(b, (n >> s));

    return vgic_get_rank(v, rank);
}

struct vgic_irq_rank *vgic_rank_irq(struct vcpu *v, unsigned int irq)
{
    unsigned int rank = irq / 32;

    return vgic_get_rank(v, rank);
}

void vgic_init_pending_irq(struct pending_irq *p, unsigned int virq)
{
    /* The lpi_vcpu_id field must be big enough to hold a VCPU ID. */
    BUILD_BUG_ON(BIT(sizeof(p->lpi_vcpu_id) * 8, UL) < MAX_VIRT_CPUS);

    memset(p, 0, sizeof(*p));
    INIT_LIST_HEAD(&p->inflight);
    INIT_LIST_HEAD(&p->lr_queue);
    p->irq = virq;
    p->lpi_vcpu_id = INVALID_VCPU_ID;
}

static void vgic_rank_init(struct vgic_irq_rank *rank, uint8_t index,
                           unsigned int vcpu)
{
    unsigned int i;

    /*
     * Make sure that the type chosen to store the target is able to
     * store an VCPU ID between 0 and the maximum of virtual CPUs
     * supported.
     */
    BUILD_BUG_ON((1 << (sizeof(rank->vcpu[0]) * 8)) < MAX_VIRT_CPUS);

    spin_lock_init(&rank->lock);
    spin_lock_init(&rank->route_lock);

    rank->index = index;

    for ( i = 0; i < NR_INTERRUPT_PER_RANK; i++ )
    {
        write_atomic(&rank->vcpu[i], vcpu);
        rank->owner[i] = vcpu;
    }
}

int domain_vgic_register(struct domain *d, unsigned int *mmio_count)
{
    switch ( d->arch.vgic.version )
    {
#ifdef CONFIG_GICV3
    case GIC_V3:
        if ( vgic_v3_init(d, mmio_count) )
           return -ENODEV;
        break;
#endif
#ifdef CONFIG_VGICV2
    case GIC_V2:
        if ( vgic_v2_init(d, mmio_count) )
            return -ENODEV;
        break;
#endif
    default:
        printk(XENLOG_G_ERR "d%d: Unknown vGIC version %u\n",
               d->domain_id, d->arch.vgic.version);
        return -ENODEV;
    }

    return 0;
}

#ifdef CONFIG_GICV3_ESPI
/*
 * The function behavior is the same as for regular SPIs (vgic_rank_offset),
 * but it operates with extended SPI ranks.
 */
struct vgic_irq_rank *vgic_ext_rank_offset(struct vcpu *v, unsigned int b,
                                           unsigned int n, unsigned int s)
{
    unsigned int rank = REG_RANK_NR(b, (n >> s));

    return vgic_get_rank(v, rank + EXT_RANK_MIN);
}

static unsigned int vgic_num_spi_lines(struct domain *d)
{
    return d->arch.vgic.nr_spis + d->arch.vgic.nr_espis;
}

static int init_vgic_espi(struct domain *d)
{
    unsigned int i, idx;

    if ( d->arch.vgic.nr_espis == 0 )
        return 0;

    d->arch.vgic.ext_shared_irqs =
        xzalloc_array(struct vgic_irq_rank, DOMAIN_NR_EXT_RANKS(d));
    if ( d->arch.vgic.ext_shared_irqs == NULL )
        return -ENOMEM;

    for ( i = d->arch.vgic.nr_spis, idx = 0;
          i < vgic_num_spi_lines(d); i++, idx++ )
        vgic_init_pending_irq(&d->arch.vgic.pending_irqs[i],
                              espi_idx_to_intid(idx));

    for ( i = 0; i < DOMAIN_NR_EXT_RANKS(d); i++ )
        vgic_rank_init(&d->arch.vgic.ext_shared_irqs[i],
                       EXT_RANK_IDX2NUM(i), 0);

    return 0;
}

#else
static int init_vgic_espi(struct domain *d)
{
    return 0;
}

static unsigned int vgic_num_spi_lines(struct domain *d)
{
    return d->arch.vgic.nr_spis;
}

/*
 * It is expected that, in the case of CONFIG_GICV3_ESPI=n, the function will
 * return NULL. In this scenario, mmio_read/mmio_write will be treated as
 * RAZ/WI, as expected.
 */
struct vgic_irq_rank *vgic_ext_rank_offset(struct vcpu *v, unsigned int b,
                                           unsigned int n, unsigned int s)
{
    return NULL;
}
#endif

static unsigned int vgic_num_alloc_irqs(struct domain *d)
{
    return vgic_num_spi_lines(d) + NR_LOCAL_IRQS;
}

int domain_vgic_init(struct domain *d, unsigned int nr_spis)
{
    int i;
    int ret;

    d->arch.vgic.enabled = false;

    /*
     * The vGIC relies on having a pending_irq available for every IRQ
     * described in the ranks. As each rank describes 32 interrupts, we
     * need to make sure the number of SPIs is a multiple of 32.
     */
    nr_spis = ROUNDUP(nr_spis, 32);

    /* Limit the number of virtual SPIs supported to (1020 - 32) = 988  */
    if ( nr_spis > (1020 - NR_LOCAL_IRQS) )
#ifndef CONFIG_GICV3_ESPI
        return -EINVAL;
#else
    {
        /*
         * During domain creation, the dom0less DomUs code or toolstack
         * specifies the maximum INTID, which is defined in the domain
         * config subtracted by 32 to cover the local IRQs (please see
         * the comment to VGIC_DEF_NR_SPIS). To compute the actual number
         * of eSPI that will be usable for, add back 32 (NR_LOCAL_IRQS).
         */
        nr_spis += NR_LOCAL_IRQS;
        if ( nr_spis > espi_idx_to_intid(NR_ESPI_IRQS) )
            return -EINVAL;

        if ( nr_spis >= ESPI_BASE_INTID )
        {
            unsigned int nr_espis = min(nr_spis - ESPI_BASE_INTID, 1024U);

            /* Verify if GIC HW can handle provided INTID */
            if ( nr_espis > gic_number_espis() )
                return -EINVAL;

            d->arch.vgic.nr_espis = nr_espis;
            /* Set the maximum available number for regular SPIs */
            nr_spis = VGIC_DEF_NR_SPIS;
        }
        else
        {
            return -EINVAL;
        }
    }
#endif

    d->arch.vgic.nr_spis = nr_spis;

    spin_lock_init(&d->arch.vgic.lock);

    d->arch.vgic.shared_irqs =
        xzalloc_array(struct vgic_irq_rank, DOMAIN_NR_RANKS(d));
    if ( d->arch.vgic.shared_irqs == NULL )
        return -ENOMEM;

    d->arch.vgic.pending_irqs =
        xzalloc_array(struct pending_irq, vgic_num_spi_lines(d));
    if ( d->arch.vgic.pending_irqs == NULL )
        return -ENOMEM;

    for (i=0; i<d->arch.vgic.nr_spis; i++)
        vgic_init_pending_irq(&d->arch.vgic.pending_irqs[i], i + 32);

    /* SPIs are routed to VCPU0 by default */
    for ( i = 0; i < DOMAIN_NR_RANKS(d); i++ )
        vgic_rank_init(&d->arch.vgic.shared_irqs[i], i + 1, 0);

    ret = init_vgic_espi(d);
    if ( ret )
        return ret;

    ret = d->arch.vgic.handler->domain_init(d);
    if ( ret )
        return ret;

    d->arch.vgic.allocated_irqs =
        xzalloc_array(unsigned long, BITS_TO_LONGS(vgic_num_alloc_irqs(d)));
    if ( !d->arch.vgic.allocated_irqs )
        return -ENOMEM;

    /* vIRQ0-15 (SGIs) are reserved */
    for ( i = 0; i < NR_GIC_SGI; i++ )
        set_bit(i, d->arch.vgic.allocated_irqs);

    return 0;
}

void register_vgic_ops(struct domain *d, const struct vgic_ops *ops)
{
   d->arch.vgic.handler = ops;
}

void domain_vgic_free(struct domain *d)
{
    int i;
    int ret;

    for ( i = NR_LOCAL_IRQS; i < vgic_num_alloc_irqs(d); i++ )
    {
        struct pending_irq *p;
        unsigned int virq = idx_to_virq(d, i);

        p = spi_to_pending(d, virq);

        if ( p->desc )
        {
            ret = release_guest_irq(d, p->irq);
            if ( ret )
                dprintk(XENLOG_G_WARNING, "d%u: Failed to release virq %u ret = %d\n",
                        d->domain_id, p->irq, ret);
        }
    }

    if ( d->arch.vgic.handler )
        d->arch.vgic.handler->domain_free(d);
    xfree(d->arch.vgic.shared_irqs);
#ifdef CONFIG_GICV3_ESPI
    xfree(d->arch.vgic.ext_shared_irqs);
#endif
    xfree(d->arch.vgic.pending_irqs);
    xfree(d->arch.vgic.allocated_irqs);
}

int vcpu_vgic_init(struct vcpu *v)
{
    int i, ret;

    v->arch.vgic.private_irqs = xzalloc(struct vgic_irq_rank);
    if ( v->arch.vgic.private_irqs == NULL )
      return -ENOMEM;

    /* SGIs/PPIs are always routed to this VCPU */
    vgic_rank_init(v->arch.vgic.private_irqs, 0, v->vcpu_id);

    ret = v->domain->arch.vgic.handler->vcpu_init(v);
    if ( ret )
    {
        XFREE(v->arch.vgic.private_irqs);
        return ret;
    }

    memset(&v->arch.vgic.pending_irqs, 0, sizeof(v->arch.vgic.pending_irqs));
    for (i = 0; i < 32; i++)
        vgic_init_pending_irq(&v->arch.vgic.pending_irqs[i], i);

    INIT_LIST_HEAD(&v->arch.vgic.inflight_irqs);
    INIT_LIST_HEAD(&v->arch.vgic.lr_pending);
    spin_lock_init(&v->arch.vgic.lock);

    return 0;
}

void vcpu_vgic_free(struct vcpu *v)
{
    XFREE(v->arch.vgic.private_irqs);
}

struct vcpu *vgic_get_target_vcpu(struct vcpu *v, unsigned int virq)
{
    struct vgic_irq_rank *rank = vgic_rank_irq(v, virq);
    int target = read_atomic(&rank->vcpu[virq & INTERRUPT_RANK_MASK]);
    return v->domain->vcpu[target];
}

/* Sample an unmapped level source under its owner's vGIC lock. */
static bool vgic_level_asserted(struct vcpu *v, const struct pending_irq *p)
{
    ASSERT(spin_is_locked(&v->arch.vgic.lock));
    ASSERT(!p->desc);

    if ( p->irq == v->domain->arch.evtchn_irq )
        return vcpu_info(v, evtchn_upcall_pending);

    if ( p->irq == v->arch.phys_timer.irq )
    {
        register_t ctl = read_atomic(&v->arch.phys_timer.ctl);

        return (ctl & (CNTx_CTL_ENABLE | CNTx_CTL_PENDING | CNTx_CTL_MASK)) ==
               (CNTx_CTL_ENABLE | CNTx_CTL_PENDING);
    }

    if ( p->irq == v->arch.virt_timer.irq )
    {
        register_t ctl;
        bool expired;

        if ( v == current )
        {
            ctl = READ_SYSREG(CNTV_CTL_EL0);
            expired = ctl & CNTx_CTL_PENDING;
        }
        else
        {
            uint64_t count = get_cycles() - v->domain->arch.virt_timer_base.offset;

            ASSERT(atomic_read(&v->pause_count) && !v->is_running);
            ctl = v->arch.virt_timer.ctl;
            expired = (int64_t)(count - v->arch.virt_timer.cval) >= 0;
        }

        /*
         * Xen masks an expired CNTV in hardware when it injects the PPI.
         * As in vtimer_update_irqs(), this mask is not a deassertion.
         */
        return (ctl & CNTx_CTL_ENABLE) && expired &&
               (!(ctl & CNTx_CTL_MASK) ||
                test_bit(GIC_IRQ_GUEST_LINE_HIGH, &p->status));
    }

    return test_bit(GIC_IRQ_GUEST_LINE_HIGH, &p->status);
}

void vgic_recheck_level_clears(struct vcpu *v)
{
    struct pending_irq *p, *tmp;

    ASSERT(v == current && spin_is_locked(&v->arch.vgic.lock));
    v->arch.vgic.check_level_clears = false;
    list_for_each_entry_safe ( p, tmp, &v->arch.vgic.inflight_irqs, inflight )
    {
        if ( !test_bit(GIC_IRQ_GUEST_CLEAR_ON_LOW, &p->status) )
            continue;

        if ( p->desc )
            clear_bit(GIC_IRQ_GUEST_CLEAR_ON_LOW, &p->status);
        else if ( vgic_level_asserted(v, p) )
        {
            v->arch.vgic.check_level_clears = true;
            if ( test_bit(GIC_IRQ_GUEST_VISIBLE, &p->status) )
            {
                struct gic_lr lr;
                bool enabled = read_atomic(&v->domain->arch.vgic.enabled) &&
                               test_bit(GIC_IRQ_GUEST_ENABLED, &p->status);

                ASSERT(p->lr < gic_get_nr_lrs());
                gic_hw_ops->read_lr(v, p->lr, &lr);
                ASSERT(!lr.hw_status && lr.virq == p->irq);
                /* Re-sample a held level on deactivation. */
                if ( lr.virt.eoi != enabled ||
                     (enabled && lr.active && !lr.pending) )
                {
                    lr.virt.eoi = enabled;
                    if ( enabled && lr.active )
                        lr.pending = true;
                    gic_hw_ops->write_lr(v, p->lr, &lr);
                }
            }
        }
        else
        {
            clear_bit(GIC_IRQ_GUEST_CLEAR_ON_LOW, &p->status);
            gic_clear_pending_irq(v, p);
        }
    }
}

enum vgic_state_field
{
    VGIC_PENDING,
    VGIC_ACTIVE,
    VGIC_SGI_SOURCES,
};

/* The rank lock stabilizes the physical mapping; the owner lock protects p. */
static bool vgic_sample_irq(struct vcpu *owner, struct pending_irq *p,
                            enum vgic_state_field field, bool paused,
                            uint32_t *value)
{
    struct gic_lr lr = { 0 };
    bool inflight = !list_empty(&p->inflight);

    if ( inflight && test_bit(GIC_IRQ_GUEST_VISIBLE, &p->status) )
    {
        uint64_t mask;

        if ( owner != current && !paused )
            return false;

        mask = owner == current ? this_cpu(lr_mask) : owner->arch.lr_mask;
        if ( p->lr < gic_get_nr_lrs() && (mask & BIT(p->lr, ULL)) )
        {
            gic_hw_ops->read_lr(owner, p->lr, &lr);
            /* An inactive slot need not retain its INTID. */
            ASSERT((!lr.pending && !lr.active) || lr.virq == p->irq);
        }
    }

    /* A cleared software latch cannot outlive the device line. */
    if ( field == VGIC_PENDING && !p->desc &&
         test_bit(GIC_IRQ_GUEST_CLEAR_ON_LOW, &p->status) )
    {
        if ( owner != current && !paused )
            return false;
        *value = inflight && vgic_level_asserted(owner, p);
        return true;
    }

    if ( field == VGIC_ACTIVE )
        *value = lr.active;
    else if ( p->irq < NR_GIC_SGI && owner->domain->arch.vgic.version == GIC_V2 )
    {
        uint8_t sources = owner->arch.vgic.sgi_sources[p->irq];

        if ( lr.pending )
            sources |= BIT(lr.virt.source, U);
        *value = field == VGIC_SGI_SOURCES ? sources : !!sources;
    }
    else
        *value = lr.pending ||
                 (inflight && test_bit(GIC_IRQ_GUEST_QUEUED, &p->status)) ||
                 (p->desc && gic_read_pending_state(p->desc));

    return true;
}

static bool vgic_sample_bank(struct vcpu *v, struct vgic_irq_rank *rank,
                             unsigned int first, unsigned int nr,
                             enum vgic_state_field field, bool paused,
                             register_t *r)
{
    unsigned long flags;
    unsigned int i;
    uint32_t word = 0;
    bool sampled = true;

    vgic_lock_rank(v, rank, flags);
    spin_lock(&rank->route_lock);
    for ( i = 0; i < nr && vgic_is_valid_line(v->domain, first + i); ++i )
    {
        unsigned int irq = first + i;
        struct vcpu *owner = rank->index
            ? v->domain->vcpu[rank->owner[irq & INTERRUPT_RANK_MASK]] : v;
        struct pending_irq *p = irq_to_pending(owner, irq);
        uint32_t value;

        spin_lock(&owner->arch.vgic.lock);
        sampled = vgic_sample_irq(owner, p, field, paused, &value);
        spin_unlock(&owner->arch.vgic.lock);
        if ( !sampled )
            break;
        word |= value << (field == VGIC_SGI_SOURCES ? 8 * i : i);
    }
    spin_unlock(&rank->route_lock);
    vgic_unlock_rank(v, rank, flags);
    if ( sampled )
        *r = word;

    return sampled;
}

/* Called only for the pending/active arrays and the two GICv2 sender arrays. */
int vgic_read_irq_state(struct vcpu *v, unsigned int reg, unsigned int bytes,
                        register_t *r)
{
    struct vgic_irq_rank *rank;
    unsigned int first, nr;
    enum vgic_state_field field;
    int rc;

    if ( reg >= GICD_CPENDSGIR && reg < GICD_SPENDSGIR + NR_GIC_SGI )
    {
        /* One byte per SGI, or four sender bitmaps in a word. */
        first = reg & (NR_GIC_SGI - 1);
        nr = bytes;
        field = VGIC_SGI_SOURCES;
    }
    else
    {
        bool extended = reg >= GICD_ISPENDRnE;
        unsigned int active_base = extended ? GICD_ISACTIVERnE : GICD_ISACTIVER;

        /* Each set/clear alias starts on a 32-word boundary. */
        first = ((reg / sizeof(uint32_t)) % 32) * NR_INTERRUPT_PER_RANK;
        if ( extended )
            first += ESPI_BASE_INTID;
        nr = NR_INTERRUPT_PER_RANK;
        field = reg >= active_base ? VGIC_ACTIVE : VGIC_PENDING;
    }

    rank = vgic_rank_irq(v, first);
    if ( !rank )
    {
        *r = 0;
        return 1;
    }

    /* Most banks have no remote resident IRQ. Read those without a pause. */
    if ( vgic_sample_bank(v, rank, first, nr, field, false, r) )
        return 1;

    /*
     * An owner can acknowledge or deactivate an LR without trapping. Stop
     * the other vCPUs once for the whole word, then look up the owners again.
     * A competing reader must retry with no rank or vCPU lock held.
     */
    rc = domain_pause_except_self(v->domain);
    if ( rc )
        return rc;

    vgic_sample_bank(v, rank, first, nr, field, true, r);
    domain_unpause_except_self(v->domain);
    return 1;
}

/* Insert in priority order while the owner lock protects both lists. */
static void vgic_queue_irq(struct vcpu *v, struct pending_irq *p)
{
    struct pending_irq *iter;

    ASSERT(spin_is_locked(&v->arch.vgic.lock));
    ASSERT(list_empty(&p->inflight));

    if ( test_bit(GIC_IRQ_GUEST_ENABLED, &p->status) )
        gic_raise_guest_irq(v, p);

    list_for_each_entry ( iter, &v->arch.vgic.inflight_irqs, inflight )
    {
        if ( iter->priority > p->priority )
        {
            list_add_tail(&p->inflight, &iter->inflight);
            return;
        }
    }
    list_add_tail(&p->inflight, &v->arch.vgic.inflight_irqs);
}

#ifdef CONFIG_HAS_ITS
/* Called with the route lock and both queue locks held. */
static bool vgic_transfer_lpi(struct vcpu *old, struct vcpu *new,
                              struct pending_irq *p)
{
    bool pending = gic_clear_pending_irq(old, p);

    write_atomic(&p->lpi_vcpu_id, new->vcpu_id);

    /* Check for a stale LR for this INTID on its new owner at next fill. */
    set_bit(GIC_IRQ_GUEST_PRISTINE_LPI, &p->status);

    /* A move may discard pending state if the destination RD has LPIs disabled. */
    if ( pending && (new->arch.vgic.flags & VGIC_V3_LPIS_ENABLED) )
    {
        /* Keep the one pending bit even while the LPI is individually masked. */
        set_bit(GIC_IRQ_GUEST_QUEUED, &p->status);
        vgic_queue_irq(new, p);
        return test_bit(GIC_IRQ_GUEST_ENABLED, &p->status) &&
               read_atomic(&new->domain->arch.vgic.enabled);
    }
    return false;
}

/*
 * MOVI holds lpi_route_lock to exclude new injections during this handoff.
 * Quiesce a live remote CPU interface before retrieving or forwarding an LPI.
 */
int vgic_move_lpi(struct vcpu *old, struct vcpu *new, struct pending_irq *p,
                  bool quiesced)
{
    struct vcpu *first, *second;
    int rc = 0;

    ASSERT(old->domain == new->domain && is_lpi(p->irq) && !p->desc);
    ASSERT(spin_is_locked(&old->domain->arch.vgic.lpi_route_lock));
    ASSERT(!local_irq_is_enabled());

    if ( old == new )
        return 0;

    first = old->vcpu_id < new->vcpu_id ? old : new;
    second = first == old ? new : old;
    spin_lock(&first->arch.vgic.lock);
    spin_lock(&second->arch.vgic.lock);

    ASSERT(p->lpi_vcpu_id == old->vcpu_id);
    if ( !quiesced &&
         ((old != current && test_bit(GIC_IRQ_GUEST_VISIBLE, &p->status)) ||
          (new != current && new->arch.vgic.lrs_live &&
           !list_empty(&p->inflight))) )
    {
        rc = -EAGAIN;
        goto out;
    }

    rc = vgic_transfer_lpi(old, new, p);

 out:
    spin_unlock(&second->arch.vgic.lock);
    spin_unlock(&first->arch.vgic.lock);
    return rc;
}

/* The caller holds lpi_route_lock until it finishes using this batch. */
unsigned int vgic_get_lpi_batch(struct vgic_dist *dist,
                                struct pending_irq **batch, unsigned int size,
                                unsigned long *next)
{
    unsigned int nr;

    ASSERT(spin_is_locked(&dist->lpi_route_lock));
    read_lock(&dist->pend_lpi_tree_lock);
    nr = radix_tree_gang_lookup(&dist->pend_lpi_tree, (void **)batch,
                                *next, size);
    read_unlock(&dist->pend_lpi_tree_lock);
    if ( nr )
        *next = (unsigned long)batch[nr - 1]->irq + 1;
    return nr;
}

/* Both vCPUs are paused by the ITS move tasklet. */
void vgic_move_all_lpis(struct vcpu *old, struct vcpu *new)
{
    struct vgic_dist *dist = &old->domain->arch.vgic;
    struct vcpu *first = old->vcpu_id < new->vcpu_id ? old : new;
    struct vcpu *second = first == old ? new : old;
    struct pending_irq *batch[16];
    unsigned long next = LPI_OFFSET, flags;
    unsigned int nr, i;
    bool kick = false;

    ASSERT(old != new && old->domain == new->domain);
    ASSERT(atomic_read(&old->pause_count) && !old->is_running);
    ASSERT(atomic_read(&new->pause_count) && !new->is_running);

    do
    {
        /* DISCARD takes the route lock before unpublishing an event. */
        spin_lock_irqsave(&dist->lpi_route_lock, flags);
        nr = vgic_get_lpi_batch(dist, batch, ARRAY_SIZE(batch), &next);

        spin_lock(&first->arch.vgic.lock);
        spin_lock(&second->arch.vgic.lock);
        for ( i = 0; i < nr; ++i )
        {
            struct pending_irq *p = batch[i];
            uint32_t pending;

            if ( p->lpi_vcpu_id != old->vcpu_id )
                continue;

            /*
             * A remapped event may already have been acknowledged. Retire
             * its old LR while keeping the running priority until EOI.
             * Leave other idle events and their routes alone.
             */
            if ( read_atomic(&vits_lpi(p)->target) != new->vcpu_id &&
                 (!vgic_sample_irq(old, p, VGIC_PENDING, true, &pending) ||
                  !pending) )
                continue;

            kick |= vgic_transfer_lpi(old, new, p);
        }
        spin_unlock(&second->arch.vgic.lock);
        spin_unlock(&first->arch.vgic.lock);
        spin_unlock_irqrestore(&dist->lpi_route_lock, flags);
    } while ( nr == ARRAY_SIZE(batch) );

    if ( kick )
        vcpu_kick(new);
}
#endif

/* The route lock spans the handoff between the two queue locks. */
static struct vcpu *vgic_move_spi_owner(struct vgic_irq_rank *rank,
                                       struct pending_irq *p,
                                       struct vcpu *old, struct vcpu *new)
{
    bool inflight = !list_empty(&p->inflight);

    ASSERT(spin_is_locked(&rank->route_lock));
    ASSERT(spin_is_locked(&old->arch.vgic.lock));
    ASSERT(old != new);

    if ( inflight )
    {
        ASSERT(!test_bit(GIC_IRQ_GUEST_VISIBLE, &p->status));
        gic_remove_from_lr_pending(old, p);
        list_del_init(&p->inflight);
    }

    spin_unlock(&old->arch.vgic.lock);
    spin_lock(&new->arch.vgic.lock);
    rank->owner[p->irq & INTERRUPT_RANK_MASK] = new->vcpu_id;
    if ( inflight )
    {
        if ( test_bit(GIC_IRQ_GUEST_CLEAR_ON_LOW, &p->status) )
            new->arch.vgic.check_level_clears = true;
        vgic_queue_irq(new, p);
    }

    return new;
}

/* Returns with interrupts disabled and the queue owner's vGIC lock held. */
static struct vcpu *vgic_lock_irq_owner(struct vcpu *v, unsigned int irq,
                                        unsigned long *flags)
{
    struct domain *d = v->domain;
    struct vgic_irq_rank *rank;
    struct vcpu *owner, *target;
    struct pending_irq *p;
    unsigned int index = irq & INTERRUPT_RANK_MASK;

    if ( !vgic_is_spi(d, irq) )
    {
        spin_lock_irqsave(&v->arch.vgic.lock, *flags);
        return v;
    }

    rank = vgic_rank_irq(v, irq);
    spin_lock_irqsave(&rank->route_lock, *flags);
    owner = d->vcpu[rank->owner[index]];
    target = d->vcpu[read_atomic(&rank->vcpu[index])];
    spin_lock(&owner->arch.vgic.lock);
    p = spi_to_pending(d, irq);
    if ( owner != target &&
         (list_empty(&p->inflight) ||
          (!test_bit(GIC_IRQ_GUEST_VISIBLE, &p->status) &&
           !test_bit(GIC_IRQ_GUEST_ENABLED, &p->status) &&
           is_vcpu_online(target))) )
    {
        /* A previously resident IRQ can be in software after disable. */
        if ( p->desc && test_and_clear_bit(GIC_IRQ_GUEST_MIGRATING, &p->status) )
            irq_set_affinity(p->desc, cpumask_of(target->processor));
        owner = vgic_move_spi_owner(rank, p, owner, target);
    }
    spin_unlock(&rank->route_lock);

    return owner;
}

static int vgic_get_virq_priority(struct vcpu *v, const struct pending_irq *p)
{
    unsigned int virq = p->irq;
    struct vgic_irq_rank *rank;

    /* LPIs don't have a rank, also store their priority separately. */
    if ( is_lpi(virq) )
        return read_atomic(&p->lpi_priority);

    rank = vgic_rank_irq(v, virq);
    return ACCESS_ONCE(rank->priority[virq & INTERRUPT_RANK_MASK]);
}

void vgic_migrate_irq(struct vgic_irq_rank *rank, struct vcpu *new,
                      unsigned int irq)
{
    struct domain *d = new->domain;
    unsigned int index = irq & INTERRUPT_RANK_MASK;
    struct pending_irq *p = spi_to_pending(d, irq);
    struct vcpu *owner;
    unsigned long flags;
    bool inflight, movable, kick = false;

    ASSERT(spin_is_locked(&rank->lock));
    if ( read_atomic(&rank->vcpu[index]) == new->vcpu_id )
        return;

    spin_lock_irqsave(&rank->route_lock, flags);
    owner = d->vcpu[rank->owner[index]];
    spin_lock(&owner->arch.vgic.lock);

    inflight = !list_empty(&p->inflight);
    movable = !inflight || (!test_bit(GIC_IRQ_GUEST_VISIBLE, &p->status) &&
                            is_vcpu_online(new));
    if ( test_bit(GIC_IRQ_GUEST_MIGRATING, &p->status) && !movable )
    {
        gprintk(XENLOG_WARNING, "irq %u migration failed: requested while in progress\n", irq);
        goto out;
    }

    /*
     * Publish the new route before a concurrent EOI can complete migration.
     * An inflight virtual IRQ may finish on the previous target.
     */
    write_atomic(&rank->vcpu[index], new->vcpu_id);
    if ( p->desc )
    {
        perfc_incr(vgic_irq_migrates);
        if ( movable )
        {
            clear_bit(GIC_IRQ_GUEST_MIGRATING, &p->status);
            irq_set_affinity(p->desc, cpumask_of(new->processor));
        }
        else
            set_bit(GIC_IRQ_GUEST_MIGRATING, &p->status);
    }

    if ( owner != new && movable &&
         (!inflight || p->desc || !test_bit(GIC_IRQ_GUEST_ENABLED, &p->status)) )
    {
        kick = inflight && test_bit(GIC_IRQ_GUEST_ENABLED, &p->status);
        owner = vgic_move_spi_owner(rank, p, owner, new);
    }

 out:
    spin_unlock(&owner->arch.vgic.lock);
    spin_unlock_irqrestore(&rank->route_lock, flags);
    if ( kick )
        vcpu_kick(new);
}

void arch_move_irqs(struct vcpu *v)
{
    struct domain *d = v->domain;
    struct pending_irq *p;
    struct vcpu *owner;
    int i;

    /*
     * We don't migrate LPIs at the moment.
     * If we ever do, we must make sure that the struct pending_irq does
     * not go away, as there is no lock preventing this here.
     * To ensure this, we check if the loop below ever touches LPIs.
     * In the moment vgic_num_irqs() just covers SPIs, as it's mostly used
     * for allocating the pending_irq and irq_desc array, in which LPIs
     * don't participate.
     */
    ASSERT(!is_lpi(vgic_num_irqs(d) - 1));

    for ( i = NR_LOCAL_IRQS; i < vgic_num_alloc_irqs(d); i++ )
    {
        unsigned int virq = idx_to_virq(d, i);
        unsigned long flags;

        p = spi_to_pending(d, virq);
        if ( !p->desc || vgic_get_target_vcpu(v, virq) != v )
            continue;

        /* Serialize with retargeting and its completion at EOI. */
        owner = vgic_lock_irq_owner(v, virq, &flags);
        if ( vgic_get_target_vcpu(v, virq) == v &&
             !test_bit(GIC_IRQ_GUEST_MIGRATING, &p->status) )
            irq_set_affinity(p->desc, cpumask_of(v->processor));
        spin_unlock_irqrestore(&owner->arch.vgic.lock, flags);
    }
}

/* Called under the LR owner lock for an individual or group disable. */
static void vgic_disable_lr(struct vcpu *v, bool private)
{
    ASSERT(spin_is_locked(&v->arch.vgic.lock));
    v->arch.vgic.lr_recheck = true;

    /*
     * A saved LR can only reach the guest through the pre-entry recheck.
     * A live owner must have left the guest before we can report completion.
     */
    if ( !v->arch.vgic.lrs_live || v->domain->arch.vgic.version != GIC_V3 )
        return;

    if ( private )
        v->arch.vgic.rdist_rwp = true;
    else if ( !v->arch.vgic.dist_rwp )
    {
        atomic_inc(&v->domain->arch.vgic.dist_writes);
        v->arch.vgic.dist_rwp = true;
    }
}

void vgic_disable_irqs(struct vcpu *v, uint32_t r, unsigned int n)
{
    const unsigned long mask = r;
    struct pending_irq *p;
    struct irq_desc *desc;
    unsigned int irq;
    unsigned long flags;
    unsigned int i = 0;
    struct vcpu *v_target;
    const bool banked = !n && v->domain->arch.vgic.version == GIC_V2;

    /* LPIs will never be disabled via this function. */
    ASSERT(!is_lpi(32 * n + 31));

    while ( (i = find_next_bit(&mask, 32, i)) < 32 ) {
        bool kick = false;

        irq = i + (32 * n);
        v_target = vgic_lock_irq_owner(v, irq, &flags);
        p = irq_to_pending(v_target, irq);
        clear_bit(GIC_IRQ_GUEST_ENABLED, &p->status);
        gic_remove_from_lr_pending(v_target, p);
        if ( banked )
            gic_sync_banked_irq(v_target, p);
        else if ( !list_empty(&p->inflight) &&
             test_bit(GIC_IRQ_GUEST_VISIBLE, &p->status) )
        {
            vgic_disable_lr(v_target, !n);
            kick = v_target != current && v_target->arch.vgic.lrs_live;
        }
        desc = p->desc;
        spin_unlock_irqrestore(&v_target->arch.vgic.lock, flags);

        if ( kick )
            vcpu_kick(v_target);

        if ( desc != NULL )
        {
            spin_lock_irqsave(&desc->lock, flags);
            desc->handler->disable(desc);
            spin_unlock_irqrestore(&desc->lock, flags);
        }
        i++;
    }
}

#define VGIC_ICFG_MASK(intr) (1U << ((2 * ((intr) % 16)) + 1))

/* The function should be called with the rank lock taken */
static inline unsigned int vgic_get_virq_type(struct vcpu *v,
                                              unsigned int n,
                                              unsigned int index)
{
    struct vgic_irq_rank *r = vgic_get_rank(v, n);
    uint32_t tr = r->icfg[index >> 4];

    ASSERT(spin_is_locked(&r->lock));

    if ( tr & VGIC_ICFG_MASK(index) )
        return IRQ_TYPE_EDGE_RISING;
    else
        return IRQ_TYPE_LEVEL_HIGH;
}

void vgic_enable_irqs(struct vcpu *v, uint32_t r, unsigned int n)
{
    const unsigned long mask = r;
    struct pending_irq *p;
    unsigned int irq;
    unsigned long flags;
    unsigned int i = 0;
    struct vcpu *v_target;
    struct domain *d = v->domain;
    const bool banked = !n && d->arch.vgic.version == GIC_V2;

    /* LPIs will never be enabled via this function. */
    ASSERT(!is_lpi(32 * n + 31));

    while ( (i = find_next_bit(&mask, 32, i)) < 32 ) {
        bool kick = false;

        irq = i + (32 * n);
        v_target = vgic_lock_irq_owner(v, irq, &flags);
        p = irq_to_pending(v_target, irq);
        set_bit(GIC_IRQ_GUEST_ENABLED, &p->status);
        if ( !list_empty(&p->inflight) )
        {
            if ( !test_bit(GIC_IRQ_GUEST_VISIBLE, &p->status) )
                gic_raise_guest_irq(v_target, p);
            else if ( banked )
                gic_sync_banked_irq(v_target, p);
            else
                v_target->arch.vgic.lr_recheck = true;

            /* A blocked owner's saved LR can itself hold the pending bit. */
            kick = !banked && v_target != current;
        }
        if ( p->desc && !test_bit(GIC_IRQ_GUEST_MIGRATING, &p->status) )
            irq_set_affinity(p->desc,
                             cpumask_of(vgic_get_target_vcpu(v, irq)->processor));
        spin_unlock_irqrestore(&v_target->arch.vgic.lock, flags);
        if ( kick )
            vcpu_kick(v_target);
        if ( p->desc != NULL )
        {
            spin_lock_irqsave(&p->desc->lock, flags);
            /*
             * The irq cannot be a PPI, we only support delivery of SPIs
             * to guests.
             */
            ASSERT(irq >= 32);
            if ( irq_type_set_by_domain(d) )
                gic_set_irq_type(p->desc, vgic_get_virq_type(v, n, i));
            p->desc->handler->enable(p->desc);
            spin_unlock_irqrestore(&p->desc->lock, flags);
        }
        i++;
    }
}

/*
 * Hardware injection holds the descriptor lock before selecting an owner.
 * The rank lock protects a new mapping. Once bound, the descriptor lock
 * also protects the mapping against removal.
 */
static spinlock_t *vgic_lock_irq_mapping(struct vgic_irq_rank *rank,
                                         struct pending_irq *p,
                                         unsigned long *flags)
{
    for ( ; ; )
    {
        struct irq_desc *desc;

        spin_lock_irqsave(&rank->lock, *flags);
        desc = p->desc;
        if ( !desc )
            return &rank->lock;

        spin_unlock(&rank->lock);
        spin_lock(&desc->lock);
        if ( read_atomic(&p->desc) == desc )
            return &desc->lock;
        spin_unlock_irqrestore(&desc->lock, *flags);
    }
}

static void vgic_clear_one_pending(struct vcpu *v, struct vgic_irq_rank *rank,
                                   unsigned int bit)
{
    unsigned int irq = rank->index * NR_INTERRUPT_PER_RANK + bit;
    struct pending_irq *p = irq_to_pending(v, irq);
    struct vcpu *owner;
    spinlock_t *lock;
    unsigned long flags;

    lock = vgic_lock_irq_mapping(rank, p, &flags);
    spin_lock(&rank->route_lock);
    owner = rank->index ? v->domain->vcpu[rank->owner[bit]] : v;
    spin_lock(&owner->arch.vgic.lock);
    if ( p->desc )
        vgic_clear_mapped_pending(owner, p);
    else if ( !list_empty(&p->inflight) && irq >= NR_GIC_SGI &&
              vgic_get_virq_type(v, rank->index, bit) == IRQ_TYPE_LEVEL_HIGH &&
              vgic_level_asserted(owner, p) )
    {
        set_bit(GIC_IRQ_GUEST_CLEAR_ON_LOW, &p->status);
        owner->arch.vgic.check_level_clears = true;
    }
    else
    {
        clear_bit(GIC_IRQ_GUEST_CLEAR_ON_LOW, &p->status);
        gic_clear_pending_irq(owner, p);
    }
    spin_unlock(&owner->arch.vgic.lock);
    spin_unlock(&rank->route_lock);
    spin_unlock_irqrestore(lock, flags);
}

int vgic_clear_irqs_pending(struct vcpu *v, struct vgic_irq_rank *rank,
                            uint32_t mask)
{
    bool pause = rank->index || v != current;

    if ( !mask )
        return 1;

    /* Complete the pause before applying any bit of a retryable write. */
    if ( pause )
    {
        int rc = domain_pause_except_self(v->domain);

        if ( rc )
            return rc;
    }

    for_each_set_bit ( bit, mask )
        vgic_clear_one_pending(v, rank, bit);

    if ( pause )
        domain_unpause_except_self(v->domain);
    return 1;
}

static void vgic_inject_irq_from(struct domain *d, struct vcpu *v,
                                 unsigned int virq, bool level,
                                 unsigned int source, bool device);

void vgic_set_irqs_pending(struct vcpu *v, struct vgic_irq_rank *rank,
                           uint32_t mask)
{
    for_each_set_bit ( bit, mask )
    {
        unsigned int irq = rank->index * NR_INTERRUPT_PER_RANK + bit;
        struct pending_irq *p = irq_to_pending(v, irq);
        spinlock_t *lock;
        unsigned long flags;

        lock = vgic_lock_irq_mapping(rank, p, &flags);
        if ( p->desc )
            gic_set_pending_state(p->desc, true);
        else
            vgic_inject_irq_from(v->domain, v, irq, true, 0, false);
        spin_unlock_irqrestore(lock, flags);
    }
}

bool vgic_to_sgi(struct vcpu *v, register_t sgir, enum gic_sgi_mode irqmode,
                 int virq, const struct sgi_target *target)
{
    struct domain *d = v->domain;
    unsigned int base, bitmap;

    ASSERT( virq < 16 );

    switch ( irqmode )
    {
    case SGI_TARGET_LIST:
        perfc_incr(vgic_sgi_list);
        base = target->aff1 << 4;
        bitmap = target->list;

        for_each_set_bit ( i, bitmap )
        {
            unsigned int vcpuid = base + i;

            if ( vcpuid >= d->max_vcpus || d->vcpu[vcpuid] == NULL ||
                 !is_vcpu_online(d->vcpu[vcpuid]) )
            {
                gprintk(XENLOG_WARNING,
                        "vGIC: write %#"PRIregister", target->list=%#x, bad target vcpu%u\n",
                        sgir, target->list, vcpuid);
                continue;
            }
            vgic_inject_irq_from(d, d->vcpu[vcpuid], virq, true, v->vcpu_id, false);
        }
        break;
    case SGI_TARGET_OTHERS:
        perfc_incr(vgic_sgi_others);
        for ( unsigned int i = 0; i < d->max_vcpus; i++ )
        {
            if ( i != v->vcpu_id && d->vcpu[i] != NULL &&
                 is_vcpu_online(d->vcpu[i]) )
                vgic_inject_irq_from(d, d->vcpu[i], virq, true, v->vcpu_id, false);
        }
        break;
    case SGI_TARGET_SELF:
        perfc_incr(vgic_sgi_self);
        vgic_inject_irq_from(d, v, virq, true, v->vcpu_id, false);
        break;
    default:
        gprintk(XENLOG_WARNING,
                "vGICD: GICD_SGIR write %#"PRIregister" with unhandled mode %d\n",
                sgir, irqmode);
        return false;
    }

    return true;
}

/*
 * Returns the pointer to the struct pending_irq belonging to the given
 * interrupt.
 * For LPIs, hold the vCPU's vGIC lock with IRQs disabled. An unmapped
 * LPI or an LPI owned by another vCPU returns NULL.
 * This must not be called for an eSPI when CONFIG_GICV3_ESPI is disabled.
 */
struct pending_irq *irq_to_pending(struct vcpu *v, unsigned int irq)
{
    struct pending_irq *n;
    /* Pending irqs allocation strategy: the first vgic.nr_spis irqs
     * are used for SPIs; the rests are used for per cpu irqs */
    if ( irq < 32 )
        n = &v->arch.vgic.pending_irqs[irq];
    else if ( is_lpi(irq) )
        n = v->domain->arch.vgic.handler->lpi_to_pending(v, irq);
    else
        n = spi_to_pending(v->domain, irq);
    return n;
}

struct pending_irq *spi_to_pending(struct domain *d, unsigned int irq)
{
    ASSERT(irq >= NR_LOCAL_IRQS);

    if ( is_espi(irq) )
        return espi_to_pending(d, irq);

    return &d->arch.vgic.pending_irqs[irq - NR_LOCAL_IRQS];
}

void vgic_clear_pending_irqs(struct vcpu *v)
{
    struct pending_irq *p, *t;
    uint64_t lr_mask = 0;
    unsigned long flags;

    spin_lock_irqsave(&v->arch.vgic.lock, flags);
    if ( v->domain->arch.vgic.version == GIC_V2 )
    {
        for ( unsigned int irq = 0; irq < NR_GIC_SGI; ++irq )
        {
            p = &v->arch.vgic.pending_irqs[irq];
            if ( test_and_clear_bit(GIC_IRQ_GUEST_VISIBLE, &p->status) )
                v->arch.vgic.lr_sync |= BIT(p->lr, ULL);
            clear_bit(GIC_IRQ_GUEST_QUEUED, &p->status);
            clear_bit(GIC_IRQ_GUEST_ACTIVE, &p->status);
            p->lr = GIC_INVALID_LR;
            v->arch.vgic.sgi_sources[irq] = 0;
        }
    }

    list_for_each_entry_safe ( p, t, &v->arch.vgic.inflight_irqs, inflight )
    {
        if ( !is_lpi(p->irq) )
        {
            /*
             * Both GIC backends restore the saved LR contents. Keep the
             * owner until it can examine the interrupt before guest entry.
             */
            if ( test_bit(GIC_IRQ_GUEST_VISIBLE, &p->status) )
            {
                lr_mask |= BIT(p->lr, ULL);
                v->arch.vgic.lr_recheck = true;
                continue;
            }

            /* A parked mapped SPI can still be active on the host. */
            if ( p->desc )
                continue;
        }
        else
        {
            clear_bit(GIC_IRQ_GUEST_VISIBLE, &p->status);
            clear_bit(GIC_IRQ_GUEST_ACTIVE, &p->status);
            clear_bit(GIC_IRQ_GUEST_QUEUED, &p->status);
            p->lr = GIC_INVALID_LR;
        }
        clear_bit(GIC_IRQ_GUEST_CLEAR_ON_LOW, &p->status);
        list_del_init(&p->inflight);
        gic_remove_from_lr_pending(v, p);
    }
    if ( v->domain->arch.vgic.version == GIC_V3 )
    {
        /*
         * The GIC restores every raw LR. An LPI may already have been
         * unmapped and have no inflight entry. Discard every unretained
         * slot on the owner, even if CPU_OFF has yet to save its LR mask.
         */
        v->arch.vgic.lr_sync = GENMASK_ULL(gic_get_nr_lrs() - 1, 0) & ~lr_mask;
    }
    v->arch.lr_mask = lr_mask;
    spin_unlock_irqrestore(&v->arch.vgic.lock, flags);
}

void vgic_remove_irq_from_queues(struct vcpu *v, struct pending_irq *p)
{
    ASSERT(spin_is_locked(&v->arch.vgic.lock));

    clear_bit(GIC_IRQ_GUEST_QUEUED, &p->status);
    list_del_init(&p->inflight);
    gic_remove_from_lr_pending(v, p);
}

void vgic_set_dist_enabled(struct vcpu *v, bool enabled)
{
    struct domain *d = v->domain;
    struct vcpu *target;
    bool track_write = !enabled && d->arch.vgic.version == GIC_V3;

    vgic_lock(v);
    if ( d->arch.vgic.enabled == enabled )
    {
        vgic_unlock(v);
        return;
    }
    /* Hold RWP from publication until every live owner has been registered. */
    if ( track_write )
        (void)atomic_inc_return(&d->arch.vgic.dist_writes);
    write_atomic(&d->arch.vgic.enabled, enabled);
    vgic_unlock(v);

    for_each_vcpu ( d, target )
    {
        unsigned long flags;
        bool kick;

        spin_lock_irqsave(&target->arch.vgic.lock, flags);
        if ( enabled )
        {
            /* Refill parked LRs before guest entry, including after a wake. */
            target->arch.vgic.lr_recheck = true;
            kick = !list_empty(&target->arch.vgic.inflight_irqs);
        }
        else
        {
            vgic_disable_lr(target, false);
            kick = target->arch.vgic.lrs_live;
        }
        spin_unlock_irqrestore(&target->arch.vgic.lock, flags);

        if ( kick && target != current )
            vcpu_kick(target);
    }

    if ( track_write )
        (void)atomic_dec_return(&d->arch.vgic.dist_writes);
}

/* Publish one assertion with the queue owner's lock held. */
static void vgic_inject_pending_irq(struct vcpu *v, struct pending_irq *p)
{
    ASSERT(spin_is_locked(&v->arch.vgic.lock));

    set_bit(GIC_IRQ_GUEST_QUEUED, &p->status);
    if ( !list_empty(&p->inflight) )
        gic_raise_inflight_irq(v, p);
    else
    {
        p->priority = vgic_get_virq_priority(v, p);
        vgic_queue_irq(v, p);
    }
}

#ifdef CONFIG_HAS_ITS
void vgic_vcpu_inject_lpi(struct domain *d, unsigned int virq)
{
    struct vgic_dist *dist = &d->arch.vgic;
    struct pending_irq *p;
    struct vcpu *v, *target;
    unsigned long flags;
    bool online;

    /*
     * MOVI and DISCARD cannot change this binding between the lookup
     * and taking its queue lock. No radix lock is held during injection.
     */
    spin_lock_irqsave(&dist->lpi_route_lock, flags);
    read_lock(&dist->pend_lpi_tree_lock);
    p = radix_tree_lookup(&dist->pend_lpi_tree, virq);
    v = p ? domain_vcpu(d, p->lpi_vcpu_id) : NULL;
    read_unlock(&dist->pend_lpi_tree_lock);
    target = p ? domain_vcpu(d, read_atomic(&vits_lpi(p)->target)) : NULL;
    if ( !v || !target )
    {
        spin_unlock_irqrestore(&dist->lpi_route_lock, flags);
        return;
    }

    spin_lock(&v->arch.vgic.lock);
    if ( target != v && list_empty(&p->inflight) )
    {
        /*
         * The route lock excludes new assertions. Move the idle binding
         * under both queue locks before the first INT on the new route.
         */
        spin_unlock(&v->arch.vgic.lock);
        if ( vgic_move_lpi(v, target, p, false) >= 0 )
            v = target;
        spin_lock(&v->arch.vgic.lock);
    }
    spin_unlock(&dist->lpi_route_lock);
    online = is_vcpu_online(v);
    if ( online )
        vgic_inject_pending_irq(v, p);
    spin_unlock_irqrestore(&v->arch.vgic.lock, flags);

    if ( online && read_atomic(&dist->enabled) )
        vcpu_kick(v);
}
#endif

static void vgic_inject_irq_from(struct domain *d, struct vcpu *v,
                                 unsigned int virq, bool level,
                                 unsigned int source, bool device)
{
    struct pending_irq *n;
    unsigned long flags;

    /* Only a software SPI device reports falling edges here. */
    if ( !level && (!device || !vgic_is_spi(d, virq)) )
        return;

    if ( !v )
    {
        /* The IRQ needs to be an SPI if no vCPU is specified. */
        ASSERT(vgic_is_spi(d, virq));

        v = d->vcpu[0];
    }

    v = vgic_lock_irq_owner(v, virq, &flags);

    n = irq_to_pending(v, virq);
    /* If an LPI has been removed, there is nothing to inject here. */
    if ( unlikely(!n) )
    {
        spin_unlock_irqrestore(&v->arch.vgic.lock, flags);
        return;
    }

    if ( device && !n->desc &&
         (vgic_is_spi(d, virq) || virq == v->arch.virt_timer.irq) )
    {
        if ( level )
            set_bit(GIC_IRQ_GUEST_LINE_HIGH, &n->status);
        else
            clear_bit(GIC_IRQ_GUEST_LINE_HIGH, &n->status);
    }

    if ( !level )
    {
        bool kick = false;

        if ( !n->desc && test_bit(GIC_IRQ_GUEST_CLEAR_ON_LOW, &n->status) )
        {
            if ( v == current || !test_bit(GIC_IRQ_GUEST_VISIBLE, &n->status) )
            {
                clear_bit(GIC_IRQ_GUEST_CLEAR_ON_LOW, &n->status);
                gic_clear_pending_irq(v, n);
            }
            else
                kick = v->arch.vgic.lrs_live;
        }
        spin_unlock_irqrestore(&v->arch.vgic.lock, flags);
        if ( kick )
            vcpu_kick(v);
        return;
    }

    /* A fresh ISPENDR write establishes an independent software latch. */
    if ( !device || list_empty(&n->inflight) )
        clear_bit(GIC_IRQ_GUEST_CLEAR_ON_LOW, &n->status);

    /* Publish a fresh physical acknowledgement under the LR fold's lock. */
    if ( n->desc )
        set_bit(_IRQ_INPROGRESS, &n->desc->status);

    /* vcpu offline */
    if ( !is_vcpu_online(v) )
    {
        spin_unlock_irqrestore(&v->arch.vgic.lock, flags);
        return;
    }

    if ( virq < NR_GIC_SGI && d->arch.vgic.version == GIC_V2 )
    {
        ASSERT(source < 8);
        v->arch.vgic.sgi_sources[virq] |= BIT(source, U);
        if ( test_bit(GIC_IRQ_GUEST_VISIBLE, &n->status) )
            v->arch.vgic.lr_sync |= BIT(n->lr, ULL);
    }
    vgic_inject_pending_irq(v, n);
    spin_unlock_irqrestore(&v->arch.vgic.lock, flags);

    /* Event channel upcalls must also wake a guest in SCHEDOP_block. */
    if ( virq == d->arch.evtchn_irq || read_atomic(&d->arch.vgic.enabled) )
        vcpu_kick(v);

    return;
}

void vgic_inject_irq(struct domain *d, struct vcpu *v, unsigned int virq,
                     bool level)
{
    vgic_inject_irq_from(d, v, virq, level, 0, true);
}

bool vgic_evtchn_irq_pending(struct vcpu *v)
{
    struct pending_irq *p;

    /* The caller has already checked evtchn_upcall_pending. */
    if ( !read_atomic(&v->domain->arch.vgic.enabled) )
        return true;

    p = irq_to_pending(v, v->domain->arch.evtchn_irq);
    /* Does not work for LPIs. */
    ASSERT(!is_lpi(v->domain->arch.evtchn_irq));

    return list_empty(&p->inflight);
}

bool vgic_emulate(struct cpu_user_regs *regs, union hsr hsr)
{
    struct vcpu *v = current;

    ASSERT(v->domain->arch.vgic.handler->emulate_reg != NULL);

    return v->domain->arch.vgic.handler->emulate_reg(regs, hsr);
}

bool vgic_reserve_virq(struct domain *d, unsigned int virq)
{
    if ( !vgic_is_valid_line(d, virq) )
        return false;

    return !test_and_set_bit(virq_to_idx(d, virq),
                             d->arch.vgic.allocated_irqs);
}

int vgic_allocate_virq(struct domain *d, bool spi)
{
    int first, end;
    unsigned int virq;

    if ( !spi )
    {
        /* We only allocate PPIs. SGIs are all reserved */
        first = 16;
        end = 32;
    }
    else
    {
        first = 32;
        end = vgic_num_alloc_irqs(d);
    }

    /*
     * There is no spinlock to protect allocated_irqs, therefore
     * test_and_set_bit may fail. If so retry it.
     */
    do
    {
        virq = find_next_zero_bit(d->arch.vgic.allocated_irqs, end, first);
        if ( virq >= end )
            return -1;
    }
    while ( test_and_set_bit(virq, d->arch.vgic.allocated_irqs) );

    return idx_to_virq(d, virq);
}

void vgic_free_virq(struct domain *d, unsigned int virq)
{
    if ( !vgic_is_valid_line(d, virq) )
        return;

    clear_bit(virq_to_idx(d, virq), d->arch.vgic.allocated_irqs);
}

unsigned int vgic_max_vcpus(unsigned int domctl_vgic_version)
{
    switch ( domctl_vgic_version )
    {
    case XEN_DOMCTL_CONFIG_GIC_V2:
        return 8;

#ifdef CONFIG_GICV3
    case XEN_DOMCTL_CONFIG_GIC_V3:
        return 4096;
#endif

    default:
        return 0;
    }
}

/*
 * Local variables:
 * mode: C
 * c-file-style: "BSD"
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */

