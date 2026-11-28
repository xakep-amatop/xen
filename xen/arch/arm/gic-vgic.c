/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * xen/arch/arm/gic-vgic.c
 *
 * ARM Generic Interrupt Controller virtualization support
 *
 * Tim Deegan <tim@xen.org>
 * Copyright (c) 2011 Citrix Systems.
 */

#include <xen/errno.h>
#include <xen/irq.h>
#include <xen/lib.h>
#include <xen/sched.h>
#include <asm/domain.h>
#include <asm/gic.h>
#include <asm/vgic.h>
#include <asm/vtimer.h>

#define lr_all_full()                                           \
    (this_cpu(lr_mask) == (-1ULL >> (64 - gic_get_nr_lrs())))

#undef GIC_DEBUG

static void gic_update_one_lr(struct vcpu *v, int i);

void gic_sync_banked_irq(struct vcpu *v, struct pending_irq *p)
{
    if ( p->irq < NR_LOCAL_IRQS && v->domain->arch.vgic.version == GIC_V2 &&
         !list_empty(&p->inflight) &&
         test_bit(GIC_IRQ_GUEST_VISIBLE, &p->status) )
    {
        ASSERT(v == current);
        /* CPU_ON can discard slots after an earlier guest run. */
        if ( p->lr < gic_get_nr_lrs() && test_bit(p->lr, &this_cpu(lr_mask)) )
            gic_update_one_lr(v, p->lr);
    }
}

static bool is_v2_sgi(const struct vcpu *v, unsigned int irq)
{
    return irq < NR_GIC_SGI && v->domain->arch.vgic.version == GIC_V2;
}

static inline void gic_set_lr(struct vcpu *v, int lr, struct pending_irq *p)
{
    ASSERT(!local_irq_is_enabled());

    /* A new occupant supersedes any outstanding sync for this slot. */
    v->arch.vgic.lr_sync &= ~BIT(lr, ULL);
    clear_bit(GIC_IRQ_GUEST_PRISTINE_LPI, &p->status);
    clear_bit(GIC_IRQ_GUEST_QUEUED, &p->status);

    if ( is_v2_sgi(v, p->irq) )
    {
        uint8_t *sources = &v->arch.vgic.sgi_sources[p->irq];
        struct gic_lr val = { .virq = p->irq, .pending = true,
                              .priority = p->priority };

        ASSERT(*sources);
        val.virt.source = ffs(*sources) - 1;
        *sources &= ~BIT(val.virt.source, U);
        if ( *sources )
        {
            set_bit(GIC_IRQ_GUEST_QUEUED, &p->status);
            val.virt.eoi = true;
        }
        if ( gic_hw_version() == GIC_V2 )
            val.priority = GIC_PRI_TO_GUEST(val.priority);
        gic_hw_ops->write_lr(v, lr, &val);
    }
    else if ( p->irq == v->arch.virt_timer.irq )
    {
        /* Resample the timer output when the guest deactivates its PPI. */
        struct gic_lr val = { .virq = p->irq, .pending = true,
                              .priority = p->priority, .virt.eoi = true };

        if ( gic_hw_version() == GIC_V2 )
            val.priority = GIC_PRI_TO_GUEST(val.priority);
        gic_hw_ops->write_lr(v, lr, &val);
    }
    else
        gic_hw_ops->update_lr(lr, p->irq, p->priority,
                              p->desc ? p->desc->irq : INVALID_IRQ,
                              GICH_LR_PENDING);

    set_bit(GIC_IRQ_GUEST_VISIBLE, &p->status);
    p->lr = lr;
}

static inline void gic_add_to_lr_pending(struct vcpu *v, struct pending_irq *n)
{
    struct pending_irq *iter;

    ASSERT(spin_is_locked(&v->arch.vgic.lock));

    if ( !list_empty(&n->lr_queue) )
        return;

    list_for_each_entry ( iter, &v->arch.vgic.lr_pending, lr_queue )
    {
        if ( iter->priority > n->priority )
        {
            list_add_tail(&n->lr_queue, &iter->lr_queue);
            return;
        }
    }
    list_add_tail(&n->lr_queue, &v->arch.vgic.lr_pending);
}

void gic_remove_from_lr_pending(struct vcpu *v, struct pending_irq *p)
{
    ASSERT(spin_is_locked(&v->arch.vgic.lock));

    list_del_init(&p->lr_queue);
}

void gic_raise_inflight_irq(struct vcpu *v, unsigned int virtual_irq)
{
    struct pending_irq *n = irq_to_pending(v, virtual_irq);

    /* If an LPI has been removed meanwhile, there is nothing left to raise. */
    if ( unlikely(!n) )
        return;

    ASSERT(spin_is_locked(&v->arch.vgic.lock));

    /* Don't try to update the LR if the interrupt is disabled */
    if ( !test_bit(GIC_IRQ_GUEST_ENABLED, &n->status) )
        return;

    if ( list_empty(&n->lr_queue) )
    {
        if ( v == current )
            gic_update_one_lr(v, n->lr);
    }
#ifdef GIC_DEBUG
    else
        gdprintk(XENLOG_DEBUG, "trying to inject irq=%u into %pv, when it is still lr_pending\n",
                 virtual_irq, v);
#endif
}

/*
 * Find an unused LR to insert an IRQ into, starting with the LR given
 * by @lr. If this new interrupt is a PRISTINE LPI, scan the other LRs to
 * avoid inserting the same IRQ twice. This situation can occur when an
 * event gets discarded while the LPI is in an LR, and a new LPI with the
 * same number gets mapped quickly afterwards.
 */
static unsigned int gic_find_unused_lr(struct vcpu *v,
                                       struct pending_irq *p,
                                       unsigned int lr)
{
    uint64_t *lr_mask = &this_cpu(lr_mask);

    ASSERT(spin_is_locked(&v->arch.vgic.lock));

    if ( unlikely(test_bit(GIC_IRQ_GUEST_PRISTINE_LPI, &p->status)) )
    {
        for_each_set_bit ( used_lr, *lr_mask )
        {
            struct gic_lr lr_val;

            gic_hw_ops->read_lr(v, used_lr, &lr_val);
            if ( lr_val.virq == p->irq )
                return used_lr;
        }
    }

    lr = find_next_zero_bit((unsigned long *)lr_mask, gic_get_nr_lrs(), lr);

    return lr;
}

void gic_raise_guest_irq(struct vcpu *v, unsigned int virtual_irq,
        unsigned int priority)
{
    int i;
    unsigned int nr_lrs = gic_get_nr_lrs();
    struct pending_irq *p = irq_to_pending(v, virtual_irq);

    ASSERT(spin_is_locked(&v->arch.vgic.lock));

    if ( unlikely(!p) )
        /* An unmapped LPI does not need to be raised. */
        return;

    if ( v == current && read_atomic(&v->domain->arch.vgic.enabled) &&
         list_empty(&v->arch.vgic.lr_pending) )
    {
        i = gic_find_unused_lr(v, p, 0);

        if (i < nr_lrs) {
            set_bit(i, &this_cpu(lr_mask));
            gic_set_lr(v, i, p);
            return;
        }
    }

    gic_add_to_lr_pending(v, p);
}

static void gic_update_one_lr(struct vcpu *v, int i)
{
    struct pending_irq *p;
    int irq;
    struct gic_lr lr_val;
    bool group_enabled, irq_enabled;

    ASSERT(spin_is_locked(&v->arch.vgic.lock));
    ASSERT(!local_irq_is_enabled());

    if ( v->arch.vgic.lr_sync & BIT(i, ULL) )
    {
        v->arch.vgic.lr_sync &= ~BIT(i, ULL);
        /* GICv3 marks only slots discarded by CPU_ON. */
        if ( v->domain->arch.vgic.version == GIC_V3 ||
             !test_bit(i, &this_cpu(lr_mask)) )
        {
            gic_hw_ops->clear_lr(v, i);
            clear_bit(i, &this_cpu(lr_mask));
            return;
        }
    }

    gic_hw_ops->read_lr(v, i, &lr_val);
    irq = lr_val.virq;
    p = irq_to_pending(v, irq);
    /*
     * An LPI might have been unmapped, in which case we just clean up here.
     * If that LPI is marked as PRISTINE, the information in the LR is bogus,
     * as it belongs to a previous, already unmapped LPI. So we discard it
     * here as well.
     */
    if ( unlikely(!p ||
                  test_and_clear_bit(GIC_IRQ_GUEST_PRISTINE_LPI, &p->status)) )
    {
        ASSERT(is_lpi(irq));

        gic_hw_ops->clear_lr(v, i);
        clear_bit(i, &this_cpu(lr_mask));

        return;
    }

    group_enabled = read_atomic(&v->domain->arch.vgic.enabled);
    irq_enabled = test_bit(GIC_IRQ_GUEST_ENABLED, &p->status);
    if ( is_v2_sgi(v, irq) )
    {
        uint8_t *sources = &v->arch.vgic.sgi_sources[irq];
        bool enabled = group_enabled && irq_enabled;

        if ( !test_bit(GIC_IRQ_GUEST_VISIBLE, &p->status) || p->lr != i )
        {
            /* The vCPU was reset before its old LR mask was saved. */
            gic_hw_ops->clear_lr(v, i);
            clear_bit(i, &this_cpu(lr_mask));
            return;
        }
        if ( lr_val.pending && !enabled )
        {
            /* Keep the pending sender in software until re-enable. */
            *sources |= BIT(lr_val.virt.source, U);
            set_bit(GIC_IRQ_GUEST_QUEUED, &p->status);
            lr_val.pending = false;
            lr_val.virt.eoi = false;
            gic_hw_ops->write_lr(v, i, &lr_val);
        }
        if ( lr_val.active || lr_val.pending )
        {
            bool eoi;

            /* Coalesce a repeat only while this sender is still pending. */
            if ( lr_val.pending )
                *sources &= ~BIT(lr_val.virt.source, U);
            if ( !*sources )
                clear_bit(GIC_IRQ_GUEST_QUEUED, &p->status);
            if ( lr_val.active )
                set_bit(GIC_IRQ_GUEST_ACTIVE, &p->status);
            /* Refill after EOI only if another sender can be delivered. */
            eoi = enabled && *sources;
            if ( lr_val.virt.eoi != eoi )
            {
                lr_val.virt.eoi = eoi;
                gic_hw_ops->write_lr(v, i, &lr_val);
            }
            return;
        }
    }

    if ( lr_val.pending && (!group_enabled || (!irq_enabled && !is_lpi(irq))) )
    {
        /* Park pending in software. An active instance still needs its LR. */
        set_bit(GIC_IRQ_GUEST_QUEUED, &p->status);
        if ( !lr_val.active )
        {
            gic_hw_ops->clear_lr(v, i);
            clear_bit(i, &this_cpu(lr_mask));
            clear_bit(GIC_IRQ_GUEST_VISIBLE, &p->status);
            clear_bit(GIC_IRQ_GUEST_ACTIVE, &p->status);
            p->lr = GIC_INVALID_LR;
            /* A mapped SPI remains physically active until guest EOI. */
            if ( irq_enabled )
                gic_add_to_lr_pending(v, p);
            return;
        }

        lr_val.pending = false;
        gic_hw_ops->write_lr(v, i, &lr_val);
    }

    if ( lr_val.active )
    {
        set_bit(GIC_IRQ_GUEST_ACTIVE, &p->status);
        if ( group_enabled && irq_enabled &&
             test_and_clear_bit(GIC_IRQ_GUEST_QUEUED, &p->status) )
        {
            if ( p->desc == NULL )
            {
                lr_val.pending = true;
                gic_hw_ops->write_lr(v, i, &lr_val);
            }
            else
                gdprintk(XENLOG_WARNING, "unable to inject hw irq=%d into %pv: already active in LR%d\n",
                         irq, v, i);
        }
    }
    else if ( lr_val.pending )
    {
        int q __attribute__ ((unused)) = test_and_clear_bit(GIC_IRQ_GUEST_QUEUED, &p->status);
#ifdef GIC_DEBUG
        if ( q )
            gdprintk(XENLOG_DEBUG, "trying to inject irq=%d into %pv, when it is already pending in LR%d\n",
                    irq, v, i);
#endif
    }
    else
    {
        bool queued = test_bit(GIC_IRQ_GUEST_QUEUED, &p->status);

        /* A cleared level IRQ must be sampled again before guest entry. */
        if ( !p->desc && (test_bit(GIC_IRQ_GUEST_CLEAR_ON_LOW, &p->status) ||
                          (irq == v->arch.virt_timer.irq &&
                           vgic_vtimer_is_level(v) &&
                           vtimer_output_asserted(READ_SYSREG(CNTV_CTL_EL0)))) )
        {
            set_bit(GIC_IRQ_GUEST_QUEUED, &p->status);
            queued = true;
        }

        if ( IS_ENABLED(CONFIG_DEBUG) || (!lr_val.hw_status && lr_val.virt.eoi) )
            gic_hw_ops->clear_lr(v, i);
        clear_bit(i, &this_cpu(lr_mask));

        clear_bit(GIC_IRQ_GUEST_VISIBLE, &p->status);
        clear_bit(GIC_IRQ_GUEST_ACTIVE, &p->status);
        p->lr = GIC_INVALID_LR;

        /* A new instance can arrive after guest EOI but before this fold. */
        if ( queued && !group_enabled )
        {
            if ( irq_enabled )
                gic_add_to_lr_pending(v, p);
            return;
        }
        if ( queued && !irq_enabled && !is_lpi(irq) )
            return;

        if ( queued && irq_enabled &&
             !test_bit(GIC_IRQ_GUEST_MIGRATING, &p->status) )
            gic_raise_guest_irq(v, irq, p->priority);
        else if ( !is_v2_sgi(v, irq) || !v->arch.vgic.sgi_sources[irq] )
        {
            if ( p->desc != NULL )
                clear_bit(_IRQ_INPROGRESS, &p->desc->status);
            list_del_init(&p->inflight);
            /*
             * Remove from inflight, then change physical affinity. It
             * makes sure that when a new interrupt is received on the
             * next pcpu, inflight is already cleared. No concurrent
             * accesses to inflight.
             */
            smp_wmb();
            if ( test_bit(GIC_IRQ_GUEST_MIGRATING, &p->status) )
            {
                struct vcpu *v_target = vgic_get_target_vcpu(v, irq);
                irq_set_affinity(p->desc, cpumask_of(v_target->processor));
                clear_bit(GIC_IRQ_GUEST_MIGRATING, &p->status);
            }
        }
    }
}

void vgic_sync_from_lrs(struct vcpu *v)
{
    unsigned long flags;

    /* The idle domain has no LRs to be cleared. Since gic_restore_state
     * doesn't write any LR registers for the idle domain they could be
     * non-zero. */
    if ( is_idle_vcpu(v) )
        return;

    gic_hw_ops->update_hcr_status(GICH_HCR_UIE, false);

    spin_lock_irqsave(&v->arch.vgic.lock, flags);

    for_each_set_bit ( i, this_cpu(lr_mask) )
        gic_update_one_lr(v, i);

    v->arch.vgic.lr_recheck = false;
    v->arch.vgic.lrs_live = false;
    v->arch.vgic.rdist_rwp = false;
    if ( v->arch.vgic.dist_rwp )
    {
        v->arch.vgic.dist_rwp = false;
        /* Publish the reconciled LR state before RWP can read as zero. */
        (void)atomic_dec_return(&v->domain->arch.vgic.dist_writes);
    }
    spin_unlock_irqrestore(&v->arch.vgic.lock, flags);
}

static void gic_restore_pending_irqs(struct vcpu *v)
{
    int lr = 0;
    struct pending_irq *p, *t, *p_r;
    struct list_head *inflight_r;
    unsigned int nr_lrs = gic_get_nr_lrs();
    int lrs = nr_lrs;

    ASSERT(!local_irq_is_enabled());

    spin_lock(&v->arch.vgic.lock);

    /* A mask write may have arrived while this vCPU was out of the guest. */
    if ( v->arch.vgic.lr_recheck )
    {
        for_each_set_bit ( i, this_cpu(lr_mask) )
            gic_update_one_lr(v, i);
        v->arch.vgic.lr_recheck = false;
    }

    /* Fold deferred SGI senders and clear slots discarded by CPU_ON. */
    for_each_set_bit ( slot, v->arch.vgic.lr_sync )
        gic_update_one_lr(v, slot);

    if ( !read_atomic(&v->domain->arch.vgic.enabled) ||
         list_empty(&v->arch.vgic.lr_pending) )
        goto out;

    inflight_r = &v->arch.vgic.inflight_irqs;
    list_for_each_entry_safe ( p, t, &v->arch.vgic.lr_pending, lr_queue )
    {
        lr = gic_find_unused_lr(v, p, lr);
        if ( lr >= nr_lrs )
        {
            /* No more free LRs: find a lower priority irq to evict */
            list_for_each_entry_reverse( p_r, inflight_r, inflight )
            {
                if ( p_r->priority == p->priority )
                    goto out;
                if ( test_bit(GIC_IRQ_GUEST_VISIBLE, &p_r->status) &&
                     !test_bit(GIC_IRQ_GUEST_ACTIVE, &p_r->status) )
                    goto found;
            }
            /* We didn't find a victim this time, and we won't next
             * time, so quit */
            goto out;

found:
            lr = p_r->lr;
            if ( is_v2_sgi(v, p_r->irq) )
            {
                struct gic_lr val;

                gic_hw_ops->read_lr(v, lr, &val);
                ASSERT(val.pending && !val.active);
                v->arch.vgic.sgi_sources[p_r->irq] |= BIT(val.virt.source, U);
            }
            p_r->lr = GIC_INVALID_LR;
            set_bit(GIC_IRQ_GUEST_QUEUED, &p_r->status);
            clear_bit(GIC_IRQ_GUEST_VISIBLE, &p_r->status);
            gic_add_to_lr_pending(v, p_r);
            inflight_r = &p_r->inflight;
        }

        gic_set_lr(v, lr, p);
        list_del_init(&p->lr_queue);
        set_bit(lr, &this_cpu(lr_mask));

        /* We can only evict nr_lrs entries */
        lrs--;
        if ( lrs == 0 )
            break;
    }

out:
    if ( v->arch.vgic.check_level_clears )
        vgic_recheck_level_clears(v);

    /* A later mask write must now notify this owner, even before ERET. */
    v->arch.vgic.lrs_live = true;
    spin_unlock(&v->arch.vgic.lock);
}

/*
 * Clear the pending instance, keeping an active instance for guest EOI.
 * Return true if a queued or LR-pending instance was removed without EOI.
 */
bool gic_clear_pending_irq(struct vcpu *v, struct pending_irq *p)
{
    bool pending;

    ASSERT(spin_is_locked(&v->arch.vgic.lock));

    if ( list_empty(&p->inflight) )
        return false;

    pending = test_and_clear_bit(GIC_IRQ_GUEST_QUEUED, &p->status);
    if ( test_bit(GIC_IRQ_GUEST_VISIBLE, &p->status) )
    {
        unsigned int slot = p->lr;
        uint64_t *mask = v == current ? &this_cpu(lr_mask) : &v->arch.lr_mask;

        ASSERT(v == current || (atomic_read(&v->pause_count) && !v->is_running));
        if ( slot < gic_get_nr_lrs() && test_bit(slot, mask) )
        {
            struct gic_lr lr;

            gic_hw_ops->read_lr(v, slot, &lr);
            ASSERT((!lr.active && !lr.pending) || lr.virq == p->irq);
            if ( lr.active )
            {
                if ( lr.pending || (!lr.hw_status && lr.virt.eoi) )
                {
                    lr.pending = false;
                    if ( !lr.hw_status )
                        lr.virt.eoi = p->irq == v->arch.virt_timer.irq;
                    gic_hw_ops->write_lr(v, slot, &lr);
                }
                return false;
            }

            pending |= lr.pending;
            gic_hw_ops->clear_lr(v, slot);
            clear_bit(slot, mask);
        }
        clear_bit(GIC_IRQ_GUEST_VISIBLE, &p->status);
        clear_bit(GIC_IRQ_GUEST_ACTIVE, &p->status);
        p->lr = GIC_INVALID_LR;
    }

    list_del_init(&p->inflight);
    gic_remove_from_lr_pending(v, p);
    return pending;
}

/**
 * vgic_vcpu_pending_irq() - determine if interrupts need to be injected
 * @vcpu: The vCPU on which to check for interrupts.
 *
 * Checks whether there is an interrupt on the given VCPU which needs
 * handling in the guest. This requires at least one IRQ to be pending
 * and enabled.
 *
 * Returns: 1 if the guest should run to handle interrupts, 0 otherwise.
 */
int vgic_vcpu_pending_irq(struct vcpu *v)
{
    struct pending_irq *p;
    unsigned long flags;
    const unsigned long apr = gic_hw_ops->read_apr(0);
    int mask_priority;
    int active_priority;
    int rc = 0;

    /* We rely on reading the VMCR, which is only accessible locally. */
    ASSERT(v == current);

    if ( !read_atomic(&v->domain->arch.vgic.enabled) )
        return 0;

    mask_priority = gic_hw_ops->read_vmcr_priority();
    active_priority = find_first_bit(&apr, 32);

    spin_lock_irqsave(&v->arch.vgic.lock, flags);

    /* TODO: We order the guest irqs by priority, but we don't change
     * the priority of host irqs. */

    /* find the first enabled non-active irq, the queue is already
     * ordered by priority */
    list_for_each_entry( p, &v->arch.vgic.inflight_irqs, inflight )
    {
        if ( GIC_PRI_TO_GUEST(p->priority) >= mask_priority )
            goto out;
        if ( GIC_PRI_TO_GUEST(p->priority) >= active_priority )
            goto out;
        if ( test_bit(GIC_IRQ_GUEST_ENABLED, &p->status) )
        {
            rc = 1;
            goto out;
        }
    }

out:
    spin_unlock_irqrestore(&v->arch.vgic.lock, flags);
    return rc;
}

void vgic_sync_to_lrs(void)
{
    ASSERT(!local_irq_is_enabled());

    gic_restore_pending_irqs(current);

    if ( read_atomic(&current->domain->arch.vgic.enabled) &&
         !list_empty(&current->arch.vgic.lr_pending) && lr_all_full() )
        gic_hw_ops->update_hcr_status(GICH_HCR_UIE, true);
}

/* The caller has stabilized the mapping and the LR owner. */
void vgic_clear_mapped_pending(struct vcpu *owner, struct pending_irq *p)
{
    struct irq_desc *desc = p->desc;
    bool inflight = !list_empty(&p->inflight);
    bool deactivate;

    ASSERT(spin_is_locked(&desc->lock));
    ASSERT(spin_is_locked(&owner->arch.vgic.lock));

    gic_set_pending_state(desc, false);
    deactivate = gic_clear_pending_irq(owner, p);
    if ( !inflight || !list_empty(&p->inflight) )
        return;

    /* Complete any routing change that was deferred until guest EOI. */
    if ( test_and_clear_bit(GIC_IRQ_GUEST_MIGRATING, &p->status) )
    {
        const struct vcpu *target = vgic_get_target_vcpu(owner, p->irq);

        irq_set_affinity(desc, cpumask_of(target->processor));
    }

    if ( deactivate )
        /* Retiring a pending HW LR takes the place of its guest EOI. */
        gic_set_active_state(desc, false);
    else
        /* An inactive LR has already deactivated the physical interrupt. */
        clear_bit(_IRQ_INPROGRESS, &desc->status);
}

void gic_dump_vgic_info(struct vcpu *v)
{
    struct pending_irq *p;

    list_for_each_entry ( p, &v->arch.vgic.inflight_irqs, inflight )
        printk("Inflight irq=%u lr=%u\n", p->irq, p->lr);

    list_for_each_entry( p, &v->arch.vgic.lr_pending, lr_queue )
        printk("Pending irq=%d\n", p->irq);
}

struct irq_desc *vgic_get_hw_irq_desc(struct domain *d, struct vcpu *v,
                                      unsigned int virq)
{
    struct pending_irq *p;

    ASSERT(!v && virq >= 32);

    if ( !v )
        v = d->vcpu[0];

    p = irq_to_pending(v, virq);
    if ( !p )
        return NULL;

    return p->desc;
}

int vgic_connect_hw_irq(struct domain *d, struct vcpu *v, unsigned int virq,
                        struct irq_desc *desc, bool connect)
{
    unsigned long flags;
    /* Only SPIs can be assigned to a guest. */
    struct vgic_irq_rank *rank = vgic_rank_irq(d->vcpu[0], virq);
    struct pending_irq *p = spi_to_pending(d, virq);
    struct vcpu *owner;
    int ret = 0;

    /* "desc" is optional when we disconnect an IRQ. */
    ASSERT(!connect || desc);

    /* Keep a new physical mapping separate from any queued software input. */
    spin_lock_irqsave(&rank->lock, flags);
    spin_lock(&rank->route_lock);
    owner = d->vcpu[rank->owner[virq & INTERRUPT_RANK_MASK]];
    spin_lock(&owner->arch.vgic.lock);

    if ( connect )
    {
        /*
         * The VIRQ should not be already enabled by the guest nor
         * active/pending in the guest.
         */
        if ( !p->desc && list_empty(&p->inflight) &&
             !test_bit(GIC_IRQ_GUEST_ENABLED, &p->status) &&
             !test_bit(GIC_IRQ_GUEST_VISIBLE, &p->status) &&
             !test_bit(GIC_IRQ_GUEST_ACTIVE, &p->status) )
            p->desc = desc;
        else
            ret = -EBUSY;
    }
    else
    {
        if ( desc && p->desc != desc )
            ret = -EINVAL;
        else
            p->desc = NULL;
    }

    spin_unlock(&owner->arch.vgic.lock);
    spin_unlock(&rank->route_lock);
    spin_unlock_irqrestore(&rank->lock, flags);

    return ret;
}

/*
 * Local variables:
 * mode: C
 * c-file-style: "BSD"
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */
