/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * xen/arch/arm/vgic-v3-its.c
 *
 * ARM Interrupt Translation Service (ITS) emulation
 *
 * Andre Przywara <andre.przywara@arm.com>
 * Copyright (c) 2016,2017 ARM Ltd.
 */

/*
 * Locking order:
 *
 * its->vcmd_lock                        (protects the command queue)
 *     its->its_lock                     (protects the translation tables)
 *         d->its_devices_lock           (protects the device RB tree)
 *             d->lpi_route_lock          (serializes routing and injection)
 *                 v->vgic.lock          (protects the struct pending_irq)
 *                     d->pend_lpi_tree_lock (protects the radix tree)
 */

#include <xen/bitops.h>
#include <xen/config.h>
#include <xen/domain_page.h>
#include <xen/guest_access.h>
#include <xen/lib.h>
#include <xen/init.h>
#include <xen/softirq.h>
#include <xen/irq.h>
#include <xen/sched.h>
#include <xen/sizes.h>
#include <xen/tasklet.h>
#include <xen/timer.h>
#include <asm/current.h>
#include <asm/mmio.h>
#include <asm/gic_v3_defs.h>
#include <asm/gic_v3_its.h>
#include <asm/vgic.h>
#include <asm/vgic-emul.h>
#include <asm/vreg.h>

/*
 * Data structure to describe a virtual ITS.
 * If both the vcmd_lock and the its_lock are required, the vcmd_lock must
 * be taken first.
 */
struct virt_its {
    struct domain *d;
    struct list_head vits_list;
    paddr_t doorbell_address;
    unsigned int devid_bits;
    unsigned int evid_bits;
    spinlock_t vcmd_lock;       /* Protects the virtual command buffer, which */
    uint64_t cwriter;           /* consists of CWRITER and CREADR and those   */
    uint64_t creadr;            /* shadow variables cwriter and creadr. */
    struct tasklet move_tasklet;
    struct tasklet affinity_tasklet;
    struct timer affinity_retry;
    /* While move_src is set, this command owns the slot at CREADR. */
    struct vcpu *move_src, *move_dst;
    uint64_t move_cmd[4];
    /* Protects the rest of this structure, including the ITS tables. */
    spinlock_t its_lock;
    uint64_t cbaser;
    uint64_t baser_dev, baser_coll;     /* BASER0 and BASER1 for the guest */
    struct list_head mapped_lpis;
    unsigned int max_collections;
    unsigned int max_devices;
    /* changing "enabled" requires to hold *both* the vcmd_lock and its_lock */
    bool enabled;
};

/*
 * An Interrupt Translation Table Entry: this is indexed by a
 * DeviceID/EventID pair and is located in guest memory.
 */
struct vits_itte
{
    uint32_t vlpi;
    uint16_t collection;
    uint16_t pad;
};

/*
 * Our collection table encoding:
 * Each entry just contains the VCPU ID of the respective vCPU.
 */
typedef uint16_t coll_table_entry_t;
#define UNMAPPED_COLLECTION      ((coll_table_entry_t)~0)

/*
 * Our device table encodings:
 * Contains the guest physical address of the Interrupt Translation Table in
 * bits [51:8], and the size of it is encoded as the number of bits minus one
 * in the lowest 5 bits of the word.
 */
typedef uint64_t dev_table_entry_t;
#define DEV_TABLE_ITT_ADDR(x) ((x) & GENMASK(51, 8))
#define DEV_TABLE_ITT_SIZE(x) (BIT(((x) & GENMASK(4, 0)) + 1, UL))
#define DEV_TABLE_ENTRY(addr, bits)                     \
        (((addr) & GENMASK(51, 8)) | (((bits) - 1) & GENMASK(4, 0)))

#define GITS_BASER_RO_MASK       (GITS_BASER_TYPE_MASK | \
                                  (0x1fL << GITS_BASER_ENTRY_SIZE_SHIFT))

/*
 * The physical address is encoded slightly differently depending on
 * the used page size: the highest four bits are stored in the lowest
 * four bits of the field for 64K pages.
 */
static paddr_t get_baser_phys_addr(uint64_t reg)
{
    if ( reg & BIT(9, UL) )
        return (reg & GENMASK(47, 16)) |
                ((reg & GENMASK(15, 12)) << 36);
    else
        return reg & GENMASK(47, 12);
}

/* Must be called with the ITS lock held. */
static int its_set_collection(struct virt_its *its, uint16_t collid,
                              coll_table_entry_t vcpu_id)
{
    paddr_t addr = get_baser_phys_addr(its->baser_coll);

    /* The collection table entry must be able to store a VCPU ID. */
    BUILD_BUG_ON(BIT(sizeof(coll_table_entry_t) * 8, UL) < MAX_VIRT_CPUS);

    ASSERT(spin_is_locked(&its->its_lock));

    if ( collid >= its->max_collections )
        return -ENOENT;

    return access_guest_memory_by_gpa(its->d,
                                      addr + collid * sizeof(coll_table_entry_t),
                                      &vcpu_id, sizeof(vcpu_id), true);
}

/* Must be called with the ITS lock held. */
static struct vcpu *get_vcpu_from_collection(struct virt_its *its,
                                             uint16_t collid)
{
    paddr_t addr = get_baser_phys_addr(its->baser_coll);
    coll_table_entry_t vcpu_id;
    int ret;

    ASSERT(spin_is_locked(&its->its_lock));

    if ( collid >= its->max_collections )
        return NULL;

    ret = access_guest_memory_by_gpa(its->d,
                                     addr + collid * sizeof(coll_table_entry_t),
                                     &vcpu_id, sizeof(coll_table_entry_t), false);
    if ( ret )
        return NULL;

    if ( vcpu_id == UNMAPPED_COLLECTION || vcpu_id >= its->d->max_vcpus )
        return NULL;

    return its->d->vcpu[vcpu_id];
}

/*
 * DTEs and ITTEs are naturally aligned and fit in one page. Keep writable
 * guest RAM mapped while a command updates the corresponding Xen state.
 */
static void *its_map_table_entry(struct virt_its *its, paddr_t addr)
{
    p2m_type_t type;
    struct page_info *page;

    ASSERT(spin_is_locked(&its->its_lock));

    if ( addr == INVALID_PADDR )
        return NULL;

    page = get_page_from_gfn(its->d, paddr_to_pfn(addr), &type, P2M_ALLOC);
    if ( !page )
        return NULL;

    if ( type != p2m_ram_rw )
    {
        put_page(page);
        return NULL;
    }

    return __map_domain_page(page) + PAGE_OFFSET(addr);
}

static void its_unmap_table_entry(void *entry)
{
    struct page_info *page = mfn_to_page(domain_page_map_to_mfn(entry));

    unmap_domain_page(entry);
    put_page(page);
}

/*
 * Lookup the address of the Interrupt Translation Table associated with
 * that device ID.
 * TODO: add support for walking indirect tables.
 */
static int its_get_itt(struct virt_its *its, uint32_t devid,
                       dev_table_entry_t *itt)
{
    paddr_t addr = get_baser_phys_addr(its->baser_dev);

    if ( devid >= its->max_devices )
        return -EINVAL;

    return access_guest_memory_by_gpa(its->d,
                                      addr + devid * sizeof(dev_table_entry_t),
                                      itt, sizeof(*itt), false);
}

/*
 * Lookup the address of the Interrupt Translation Table associated with
 * a device ID and return the address of the ITTE belonging to the event ID
 * (which is an index into that table).
 */
static paddr_t its_get_itte_address(struct virt_its *its,
                                    uint32_t devid, uint32_t evid)
{
    dev_table_entry_t itt;
    int ret;

    ret = its_get_itt(its, devid, &itt);
    if ( ret )
        return INVALID_PADDR;

    if ( evid >= DEV_TABLE_ITT_SIZE(itt) ||
         DEV_TABLE_ITT_ADDR(itt) == INVALID_PADDR )
        return INVALID_PADDR;

    return DEV_TABLE_ITT_ADDR(itt) + evid * sizeof(struct vits_itte);
}

static bool its_resolve_itte(struct virt_its *its, struct vits_itte itte,
                             struct vcpu **vcpu, uint32_t *vlpi)
{
    *vcpu = get_vcpu_from_collection(its, itte.collection);
    if ( !*vcpu )
        return false;

    *vlpi = itte.vlpi;
    return true;
}

/*
 * Queries the collection and device tables to get the vCPU and virtual
 * LPI number for a given guest event. This first accesses the guest memory
 * to resolve the address of the ITTE, then reads the ITTE entry at this
 * address and puts the result in vcpu_ptr and vlpi_ptr.
 * Must be called with the ITS lock held.
 */
static bool read_itte(struct virt_its *its, uint32_t devid, uint32_t evid,
                      struct vcpu **vcpu_ptr, uint32_t *vlpi_ptr)
{
    paddr_t addr;
    struct vits_itte itte;

    ASSERT(spin_is_locked(&its->its_lock));

    addr = its_get_itte_address(its, devid, evid);
    if ( addr == INVALID_PADDR )
        return false;

    if ( access_guest_memory_by_gpa(its->d, addr, &itte, sizeof(itte), false) )
        return false;

    return its_resolve_itte(its, itte, vcpu_ptr, vlpi_ptr);
}

/* Pin the destination before changing Xen's event state. */
static struct vits_itte *its_map_itte(struct virt_its *its, uint32_t devid,
                                      uint32_t evid)
{
    return its_map_table_entry(its, its_get_itte_address(its, devid, evid));
}

static void its_store_itte(struct vits_itte *entry, uint16_t collid,
                           uint32_t vlpi)
{
    *entry = (struct vits_itte){ .vlpi = vlpi, .collection = collid };
}

/**************************************
 * Functions that handle ITS commands *
 **************************************/

static uint64_t its_cmd_mask_field(uint64_t *its_cmd, unsigned int word,
                                   unsigned int shift, unsigned int size)
{
    return (its_cmd[word] >> shift) & GENMASK(size - 1, 0);
}

#define its_cmd_get_command(cmd)        its_cmd_mask_field(cmd, 0,  0,  8)
#define its_cmd_get_deviceid(cmd)       its_cmd_mask_field(cmd, 0, 32, 32)
#define its_cmd_get_size(cmd)           its_cmd_mask_field(cmd, 1,  0,  5)
#define its_cmd_get_id(cmd)             its_cmd_mask_field(cmd, 1,  0, 32)
#define its_cmd_get_physical_id(cmd)    its_cmd_mask_field(cmd, 1, 32, 32)
#define its_cmd_get_collection(cmd)     its_cmd_mask_field(cmd, 2,  0, 16)
#define its_cmd_get_target_addr(cmd)    its_cmd_mask_field(cmd, 2, 16, 32)
#define its_cmd_get_validbit(cmd)       its_cmd_mask_field(cmd, 2, 63,  1)
#define its_cmd_get_ittaddr(cmd)        (its_cmd_mask_field(cmd, 2, 8, 44) << 8)

/* The ITS lock stabilizes this event mapping against MOVI and DISCARD. */
static struct pending_irq *its_lookup_event(struct virt_its *its, uint32_t devid,
                                            uint32_t eventid)
{
    struct pending_irq *p;
    struct vcpu *vcpu;
    uint32_t vlpi;

    ASSERT(spin_is_locked(&its->its_lock));

    if ( !read_itte(its, devid, eventid, &vcpu, &vlpi) || !is_lpi(vlpi) )
        return NULL;

    p = gicv3_its_get_event_pending_irq(its->d, its->doorbell_address,
                                        devid, eventid);
    return p && p->irq == vlpi ? p : NULL;
}

/* Another virtual ITS can move this event between lookup and queue access. */
static struct vcpu *its_lock_lpi_owner(struct domain *d, struct pending_irq *p,
                                       unsigned long *flags)
{
    struct vcpu *v;

    spin_lock_irqsave(&d->arch.vgic.lpi_route_lock, *flags);
    v = domain_vcpu(d, p->lpi_vcpu_id);
    ASSERT(v);
    spin_lock(&v->arch.vgic.lock);
    spin_unlock(&d->arch.vgic.lpi_route_lock);
    return v;
}

static int its_handle_int(struct virt_its *its, uint64_t *cmdptr)
{
    uint32_t devid = its_cmd_get_deviceid(cmdptr);
    uint32_t eventid = its_cmd_get_id(cmdptr);
    struct pending_irq *p;
    uint32_t vlpi;

    spin_lock(&its->its_lock);
    p = its_lookup_event(its, devid, eventid);
    vlpi = p ? p->irq : INVALID_LPI;
    spin_unlock(&its->its_lock);
    if ( vlpi == INVALID_LPI )
        return -ENOENT;

    vgic_vcpu_inject_lpi(its->d, vlpi);
    return 0;
}

/* Retry a busy scheduler snapshot outside the guest command path. */
static void its_set_host_affinity(struct virt_its *its, struct pending_irq *p,
                                  const struct vcpu *v)
{
    if ( !gicv3_its_set_lpi_affinity(p, v) )
        set_timer(&its->affinity_retry, NOW() + MILLISECS(10));
}

static int its_handle_mapc(struct virt_its *its, uint64_t *cmdptr)
{
    uint32_t collid = its_cmd_get_collection(cmdptr);
    uint64_t rdbase = its_cmd_mask_field(cmdptr, 2, 16, 44);
    bool valid = its_cmd_get_validbit(cmdptr);
    struct vits_lpi *lpi;
    int ret;

    if ( collid >= its->max_collections )
        return -1;

    if ( rdbase >= its->d->max_vcpus )
        return -1;

    /* vcmd_lock serializes the mapped event list and its collection IDs. */
    ASSERT(spin_is_locked(&its->vcmd_lock));
    spin_lock(&its->its_lock);

    ret = its_set_collection(its, collid, valid ? rdbase : UNMAPPED_COLLECTION);
    if ( !ret )
    {
        /*
         * MAPC changes where future translations go. MOVALL will collect
         * pending state from the previous Redistributor after SYNC.
         */
        list_for_each_entry ( lpi, &its->mapped_lpis, entry )
            if ( lpi->collection == collid )
                write_atomic(&lpi->target, valid ? rdbase : INVALID_VCPU_ID);
    }
    spin_unlock(&its->its_lock);

    if ( !ret && valid && gicv3_its_lpi_affinity )
    {
        const struct vcpu *v = domain_vcpu(its->d, rdbase);

        if ( v )
            list_for_each_entry ( lpi, &its->mapped_lpis, entry )
                if ( lpi->collection == collid )
                    its_set_host_affinity(its, &lpi->pending, v);
    }

    return ret;
}

/*
 * CLEAR removes the pending state from an LPI. */
static int its_handle_clear(struct virt_its *its, uint64_t *cmdptr)
{
    uint32_t devid = its_cmd_get_deviceid(cmdptr);
    uint32_t eventid = its_cmd_get_id(cmdptr);
    struct pending_irq *p;
    struct vcpu *vcpu;
    unsigned long flags;
    int ret = -1;

    spin_lock(&its->its_lock);

    p = its_lookup_event(its, devid, eventid);
    if ( !p )
        goto out_unlock;

    vcpu = its_lock_lpi_owner(its->d, p, &flags);

    /*
     * If the LPI is already visible on the guest, it is too late to
     * clear the pending state. However this is a benign race that can
     * happen on real hardware, too: If the LPI has already been forwarded
     * to a CPU interface, a CLEAR request reaching the redistributor has
     * no effect on that LPI anymore. Since LPIs are edge triggered and
     * have no active state, we don't need to care about this here.
     */
    if ( !test_bit(GIC_IRQ_GUEST_VISIBLE, &p->status) )
        vgic_remove_irq_from_queues(vcpu, p);

    spin_unlock_irqrestore(&vcpu->arch.vgic.lock, flags);
    ret = 0;

out_unlock:
    spin_unlock(&its->its_lock);

    return ret;
}

/*
 * For a given virtual LPI read the enabled bit and priority from the virtual
 * property table and update the virtual IRQ's state in the given pending_irq.
 * Must be called with the respective VGIC VCPU lock held.
 */
static int update_lpi_property(struct domain *d, struct pending_irq *p)
{
    paddr_t addr;
    uint8_t property;
    int ret;

    /*
     * If no redistributor has its LPIs enabled yet, we can't access the
     * property table. In this case we just can't update the properties,
     * but this should not be an error from an ITS point of view.
     * The control flow dependency here and a barrier instruction on the
     * write side make sure we can access these without taking a lock.
     */
    if ( !d->arch.vgic.rdists_enabled )
        return 0;

    addr = d->arch.vgic.rdist_propbase & GENMASK(51, 12);

    ret = access_guest_memory_by_gpa(d, addr + p->irq - LPI_OFFSET,
                                     &property, sizeof(property), false);
    if ( ret )
        return ret;

    write_atomic(&p->lpi_priority, property & LPI_PROP_PRIO_MASK);

    if ( property & LPI_PROP_ENABLED )
        set_bit(GIC_IRQ_GUEST_ENABLED, &p->status);
    else
        clear_bit(GIC_IRQ_GUEST_ENABLED, &p->status);

    return 0;
}

/*
 * Checks whether an LPI that got enabled or disabled needs to change
 * something in the VGIC (added or removed from the LR or queues).
 * We don't disable the underlying physical LPI, because this requires
 * queueing a host LPI command, which we can't afford to do on behalf
 * of a guest.
 * Must be called with the VCPU VGIC lock held.
 */
static void update_lpi_vgic_status(struct vcpu *v, struct pending_irq *p)
{
    ASSERT(spin_is_locked(&v->arch.vgic.lock));

    if ( test_bit(GIC_IRQ_GUEST_ENABLED, &p->status) )
    {
        if ( !list_empty(&p->inflight) &&
             !test_bit(GIC_IRQ_GUEST_VISIBLE, &p->status) )
            gic_raise_guest_irq(v, p);
    }
    else
        gic_remove_from_lr_pending(v, p);
}

static int its_handle_inv(struct virt_its *its, uint64_t *cmdptr)
{
    struct domain *d = its->d;
    uint32_t devid = its_cmd_get_deviceid(cmdptr);
    uint32_t eventid = its_cmd_get_id(cmdptr);
    struct pending_irq *p;
    unsigned long flags;
    struct vcpu *vcpu;
    int ret = -1;

    /*
     * If no redistributor has its LPIs enabled yet, we can't access the
     * property table, so there is no point in executing this command.
     * The control flow dependency here and a barrier instruction on the
     * write side make sure we can access these without taking a lock.
     */
    if ( !d->arch.vgic.rdists_enabled )
        return 0;

    spin_lock(&its->its_lock);

    p = its_lookup_event(its, devid, eventid);
    if ( !p )
        goto out_unlock_its;

    vcpu = its_lock_lpi_owner(its->d, p, &flags);

    /* Read the property table and update our cached status. */
    if ( update_lpi_property(d, p) )
        goto out_unlock;

    /* Check whether the LPI needs to go on a VCPU. */
    update_lpi_vgic_status(vcpu, p);

    ret = 0;

out_unlock:
    spin_unlock_irqrestore(&vcpu->arch.vgic.lock, flags);

out_unlock_its:
    spin_unlock(&its->its_lock);

    return ret;
}

/*
 * INVALL updates the per-LPI configuration status for every LPI mapped to
 * a particular redistributor.
 * We iterate over all mapped LPIs in our radix tree and update those.
 */
static int its_handle_invall(struct virt_its *its, uint64_t *cmdptr)
{
    uint32_t collid = its_cmd_get_collection(cmdptr);
    struct vgic_dist *dist = &its->d->arch.vgic;
    struct vcpu *target;
    struct pending_irq *pirqs[16];
    unsigned long next = LPI_OFFSET;
    unsigned int nr_lpis, i;
    unsigned long flags;
    int ret = 0;

    /*
     * As this implementation walks over all mapped LPIs, it might take
     * too long for a real guest, so we might want to revisit this
     * implementation for DomUs.
     * However this command is very rare, also we don't expect many
     * LPIs to be actually mapped, so it's fine for Dom0 to use.
     */
    ASSERT(is_hardware_domain(its->d));

    /*
     * If no redistributor has its LPIs enabled yet, we can't access the
     * property table, so there is no point in executing this command.
     * The control flow dependency here and a barrier instruction on the
     * write side make sure we can access these without taking a lock.
     */
    if ( !its->d->arch.vgic.rdists_enabled )
        return 0;

    spin_lock(&its->its_lock);
    target = get_vcpu_from_collection(its, collid);
    spin_unlock(&its->its_lock);

    if ( !target )
        return -ENOENT;

    do
    {
        /* DISCARD cannot free this batch while we hold the route lock. */
        spin_lock_irqsave(&dist->lpi_route_lock, flags);
        nr_lpis = vgic_get_lpi_batch(dist, pirqs, ARRAY_SIZE(pirqs), &next);

        for ( i = 0; i < nr_lpis; ++i )
        {
            struct pending_irq *p = pirqs[i];
            struct vcpu *owner;
            int err;

            if ( read_atomic(&vits_lpi(p)->target) != target->vcpu_id )
                continue;

            /* MAPC can change the target before MOVALL moves the queue. */
            owner = domain_vcpu(its->d, p->lpi_vcpu_id);
            ASSERT(owner);
            spin_lock(&owner->arch.vgic.lock);
            err = update_lpi_property(its->d, p);
            if ( !err )
                update_lpi_vgic_status(owner, p);
            else
                ret = err;
            spin_unlock(&owner->arch.vgic.lock);
        }
        spin_unlock_irqrestore(&dist->lpi_route_lock, flags);
    } while ( nr_lpis == ARRAY_SIZE(pirqs) );

    return ret;
}

/* Must be called with the ITS lock held. */
static int its_discard_event(struct virt_its *its,
                             uint32_t vdevid, uint32_t vevid)
{
    struct pending_irq *p;
    unsigned long flags;
    struct vcpu *vcpu;
    uint32_t vlpi;

    ASSERT(spin_is_locked(&its->its_lock));

    /*
     * Use Xen's own bookkeeping instead of the guest's translation tables.
     * Those tables live in guest memory, so they can be unreadable or
     * inconsistent exactly when the device is being torn down. A stale
     * radix entry must not outlive the pending_irq storage.
     */
    p = gicv3_its_get_event_pending_irq(its->d, its->doorbell_address,
                                        vdevid, vevid);
    if ( !p || p->irq == INVALID_LPI )
        return -ENOENT;

    vlpi = p->irq;
    list_del(&vits_lpi(p)->entry);

    /*
     * Stop new lookups before draining the vCPU queues. The slot is reset
     * even if the tree no longer points at it, so a stale binding cannot
     * keep the device from being retired.
     */
    spin_lock_irqsave(&its->d->arch.vgic.lpi_route_lock, flags);
    write_lock(&its->d->arch.vgic.pend_lpi_tree_lock);
    if ( radix_tree_lookup(&its->d->arch.vgic.pend_lpi_tree, vlpi) == p )
        radix_tree_delete(&its->d->arch.vgic.pend_lpi_tree, vlpi);
    write_unlock(&its->d->arch.vgic.pend_lpi_tree_lock);
    spin_unlock_irqrestore(&its->d->arch.vgic.lpi_route_lock, flags);

    /*
     * MOVI may have changed the target while the LPI was already queued.
     * Drain references under each queue's own lock. The LR queue is a
     * subset of inflight_irqs, and LRs hold an INTID, not a pointer.
     */
    for_each_vcpu ( its->d, vcpu )
    {
        struct pending_irq *iter;

        spin_lock_irqsave(&vcpu->arch.vgic.lock, flags);
        list_for_each_entry ( iter, &vcpu->arch.vgic.inflight_irqs, inflight )
            if ( iter == p )
            {
                vgic_remove_irq_from_queues(vcpu, p);
                break;
            }
        spin_unlock_irqrestore(&vcpu->arch.vgic.lock, flags);
    }

    vgic_init_pending_irq(p, INVALID_LPI);

    /* Remove the corresponding host LPI entry. */
    return gicv3_remove_guest_event(its->d, its->doorbell_address,
                                    vdevid, vevid);
}

/*
 * Release the guest bindings of a device. The event count comes from Xen's
 * record of the mapping, not from the guest's device table: that table can
 * be unreadable, and its Size field is guest-controlled.
 */
static void its_unmap_device(struct virt_its *its, uint32_t devid)
{
    uint32_t evid, nr_events;

    /*
     * Take the count before the ITS lock: the accessor takes the device
     * tree lock, and commands on this vITS are already serialised by
     * vcmd_lock, so the device cannot go away in between.
     */
    nr_events = gicv3_its_get_device_events(its->d, its->doorbell_address,
                                            devid);

    spin_lock(&its->its_lock);

    for ( evid = 0; evid < nr_events; evid++ )
        /* Don't care about errors here, clean up as much as possible. */
        its_discard_event(its, devid, evid);

    spin_unlock(&its->its_lock);
}

static int its_handle_mapd(struct virt_its *its, uint64_t *cmdptr)
{
    /* size and devid get validated by the functions called below. */
    uint32_t devid = its_cmd_get_deviceid(cmdptr);
    unsigned int size = its_cmd_get_size(cmdptr) + 1;
    bool valid = its_cmd_get_validbit(cmdptr);
    paddr_t itt_addr = its_cmd_get_ittaddr(cmdptr);
    dev_table_entry_t *entry;
    paddr_t base;
    int ret;

    /* Sanitize the number of events. */
    if ( valid && (size > its->evid_bits) )
        return -1;

    if ( devid >= its->max_devices )
        return -ENOENT;

    spin_lock(&its->its_lock);
    base = get_baser_phys_addr(its->baser_dev);
    entry = its_map_table_entry(its, base + devid * sizeof(*entry));
    spin_unlock(&its->its_lock);

    if ( !entry )
        return -EINVAL;

    if ( !valid )
        /* Discard all events and remove pending LPIs. */
        its_unmap_device(its, devid);

    /*
     * There is no easy and clean way for Xen to know the ITS device ID of a
     * particular (PCI) device, so we have to rely on the guest telling
     * us about it. For *now* we are just using the device ID *Dom0* uses,
     * because the driver there has the actual knowledge.
     * Eventually this will be replaced with a dedicated hypercall to
     * announce pass-through of devices.
     */
    if ( is_hardware_domain(its->d) )
    {

        /*
         * Dom0's ITSes are mapped 1:1, so both addresses are the same.
         * Also the device IDs are equal.
         */
        ret = gicv3_its_map_guest_device(its->d, its->doorbell_address, devid,
                                         its->doorbell_address, devid,
                                         BIT(size, UL), valid);
        /* An already absent device has nothing left to unmap on the host. */
        if ( ret && (valid || ret != -ENOENT) )
            goto out;
    }

    spin_lock(&its->its_lock);

    write_atomic(entry, valid ? DEV_TABLE_ENTRY(itt_addr, size)
                              : DEV_TABLE_ENTRY(INVALID_PADDR, 1));

    spin_unlock(&its->its_lock);

    ret = 0;
out:
    its_unmap_table_entry(entry);
    return ret;
}

static int its_handle_mapti(struct virt_its *its, uint64_t *cmdptr)
{
    uint32_t devid = its_cmd_get_deviceid(cmdptr);
    uint32_t eventid = its_cmd_get_id(cmdptr);
    uint32_t intid = its_cmd_get_physical_id(cmdptr), _intid;
    uint16_t collid = its_cmd_get_collection(cmdptr);
    struct pending_irq *pirq;
    struct vcpu *vcpu = NULL;
    struct vits_itte *entry;
    unsigned long flags;
    int ret = -1;

    if ( its_cmd_get_command(cmdptr) == GITS_CMD_MAPI )
        intid = eventid;

    spin_lock(&its->its_lock);
    entry = its_map_itte(its, devid, eventid);
    if ( !entry )
    {
        spin_unlock(&its->its_lock);
        return -EINVAL;
    }

    /*
     * Check whether there is a valid existing mapping. If yes, behavior is
     * unpredictable, we choose to ignore this command here.
     * This makes sure we start with a pristine pending_irq below.
     */
    if ( its_resolve_itte(its, *entry, &vcpu, &_intid) &&
         _intid != INVALID_LPI )
    {
        spin_unlock(&its->its_lock);
        goto out;
    }

    /* Sanitize collection ID and interrupt ID */
    vcpu = get_vcpu_from_collection(its, collid);
    if ( !vcpu || !is_lpi(intid) || intid >= its->d->arch.vgic.nr_lpis )
    {
        spin_unlock(&its->its_lock);
        goto out;
    }

    spin_unlock(&its->its_lock);

    /*
     * Connect this virtual LPI to the corresponding host LPI, which is
     * determined by the same device ID and event ID on the host side.
     * This returns us the corresponding, still unused pending_irq.
     */
    pirq = gicv3_assign_guest_event(its->d, its->doorbell_address,
                                    devid, eventid, intid);
    if ( !pirq )
        goto out;

    vgic_init_pending_irq(pirq, intid);

    /*
     * Now read the guest's property table to initialize our cached state.
     * We don't need the VGIC VCPU lock here, because the pending_irq isn't
     * in the radix tree yet.
     */
    ret = update_lpi_property(its->d, pirq);
    if ( ret )
        goto out_remove_host_entry;

    pirq->lpi_vcpu_id = vcpu->vcpu_id;
    vits_lpi(pirq)->collection = collid;
    vits_lpi(pirq)->target = vcpu->vcpu_id;

    /*
     * Mark this LPI as new, so any older (now unmapped) LPI in any LR
     * can be easily recognised as such.
     */
    set_bit(GIC_IRQ_GUEST_PRISTINE_LPI, &pirq->status);

    /*
     * Now insert the pending_irq into the domain's LPI tree, so that
     * it becomes live.
     */
    write_lock_irqsave(&its->d->arch.vgic.pend_lpi_tree_lock, flags);
    ret = radix_tree_insert(&its->d->arch.vgic.pend_lpi_tree, intid, pirq);
    write_unlock_irqrestore(&its->d->arch.vgic.pend_lpi_tree_lock, flags);

    if ( !ret )
    {
        spin_lock(&its->its_lock);
        list_add(&vits_lpi(pirq)->entry, &its->mapped_lpis);
        its_store_itte(entry, collid, intid);
        spin_unlock(&its->its_lock);
        its_set_host_affinity(its, pirq, vcpu);
        goto out;
    }

    /*
     * radix_tree_insert() returns an error either due to an internal
     * condition (like memory allocation failure) or because the LPI already
     * existed in the tree. We don't support the latter case, so we always
     * cleanup and return an error here in any case.
     */
out_remove_host_entry:
    vgic_init_pending_irq(pirq, INVALID_LPI);
    gicv3_remove_guest_event(its->d, its->doorbell_address, devid, eventid);

out:
    its_unmap_table_entry(entry);

    return ret;
}

/* Keep CREADR at this command until both CPU interfaces are quiescent. */
static int its_defer_move(struct virt_its *its, struct vcpu *src,
                          struct vcpu *dst, const uint64_t *cmd)
{
    ASSERT(spin_is_locked(&its->vcmd_lock));
    ASSERT(!its->move_src && src != dst);
    its->move_src = src;
    its->move_dst = dst;
    memcpy(its->move_cmd, cmd, sizeof(its->move_cmd));
    tasklet_schedule(&its->move_tasklet);
    return -EAGAIN;
}

/* PTA is zero: the two RDbase fields contain Redistributor numbers. */
static int its_handle_movall(struct virt_its *its, uint64_t *cmd)
{
    uint64_t src = its_cmd_mask_field(cmd, 2, 16, 36);
    uint64_t dst = its_cmd_mask_field(cmd, 3, 16, 36);
    struct vcpu *old, *new;

    if ( src >= its->d->max_vcpus || dst >= its->d->max_vcpus )
        return -ENOENT;
    old = domain_vcpu(its->d, src);
    new = domain_vcpu(its->d, dst);
    if ( !old || !new )
        return -ENOENT;

    return old == new ? 0 : its_defer_move(its, old, new, cmd);
}

static int its_handle_movi(struct virt_its *its, uint64_t *cmdptr)
{
    uint32_t devid = its_cmd_get_deviceid(cmdptr);
    uint32_t eventid = its_cmd_get_id(cmdptr);
    uint16_t collid = its_cmd_get_collection(cmdptr);
    struct vcpu *src, *dst;
    struct vits_itte *entry;
    struct pending_irq *p;
    unsigned long flags;
    uint32_t vlpi;
    int ret = -ENOENT;

    ASSERT(spin_is_locked(&its->vcmd_lock));
    spin_lock(&its->its_lock);
    entry = its_map_itte(its, devid, eventid);
    if ( !entry )
        goto out_unlock;
    if ( !its_resolve_itte(its, *entry, &src, &vlpi) || !is_lpi(vlpi) )
        goto out_put;

    dst = get_vcpu_from_collection(its, collid);
    if ( !dst )
        goto out_put;
    p = gicv3_its_get_event_pending_irq(its->d, its->doorbell_address,
                                        devid, eventid);
    if ( !p || p->irq != vlpi )
        goto out_put;

    spin_lock_irqsave(&its->d->arch.vgic.lpi_route_lock, flags);
    src = domain_vcpu(its->d, p->lpi_vcpu_id);
    /* Recheck the guest tables before using the saved CPU interfaces. */
    if ( src && (!its->move_src ||
                 (src == its->move_src && dst == its->move_dst)) )
    {
        ret = vgic_move_lpi(src, dst, p, its->move_src != NULL);
        if ( ret >= 0 )
        {
            vits_lpi(p)->collection = collid;
            write_atomic(&vits_lpi(p)->target, dst->vcpu_id);
            its_store_itte(entry, collid, vlpi);
        }
        else if ( ret == -EAGAIN )
            ret = its_defer_move(its, src, dst, cmdptr);
    }
    spin_unlock_irqrestore(&its->d->arch.vgic.lpi_route_lock, flags);

 out_put:
    its_unmap_table_entry(entry);
 out_unlock:
    spin_unlock(&its->its_lock);
    if ( ret >= 0 )
        its_set_host_affinity(its, p, dst);
    if ( ret > 0 )
    {
        vcpu_kick(dst);
        ret = 0;
    }
    return ret;
}

static int its_handle_discard(struct virt_its *its, uint64_t *cmdptr)
{
    uint32_t devid = its_cmd_get_deviceid(cmdptr);
    uint32_t eventid = its_cmd_get_id(cmdptr);
    struct vits_itte *entry;
    int ret = -EINVAL;

    spin_lock(&its->its_lock);

    entry = its_map_itte(its, devid, eventid);
    if ( !entry )
        goto out_unlock;

    ret = its_discard_event(its, devid, eventid);
    if ( !ret )
        its_store_itte(entry, UNMAPPED_COLLECTION, INVALID_LPI);
    its_unmap_table_entry(entry);

out_unlock:
    spin_unlock(&its->its_lock);

    return ret;
}

#define ITS_CMD_BUFFER_SIZE(baser)      ((((baser) & 0xff) + 1) << 12)
#define ITS_CMD_OFFSET(reg)             ((reg) & GENMASK(19, 5))

static void dump_its_command(uint64_t *command)
{
    gdprintk(XENLOG_WARNING, "  cmd 0x%02lx: %016lx %016lx %016lx %016lx\n",
             its_cmd_get_command(command),
             command[0], command[1], command[2], command[3]);
}

static void its_finish_command(struct virt_its *its, uint64_t *command, int ret)
{
    /* Publish the new read pointer after the command has taken effect. */
    smp_wmb();
    write_u64_atomic(&its->creadr, (its->creadr + ITS_CMD_SIZE) %
                     ITS_CMD_BUFFER_SIZE(its->cbaser));
    if ( ret )
    {
        gdprintk(XENLOG_WARNING, "vGITS: ITS command error %d\n", ret);
        dump_its_command(command);
    }
}

/*
 * Must be called with the vcmd_lock held.
 * TODO: Investigate whether we can be smarter here and don't need to hold
 * the lock all of the time.
 */
static int vgic_its_handle_cmds(struct domain *d, struct virt_its *its)
{
    paddr_t addr = its->cbaser & GENMASK(51, 12);
    uint64_t command[4];

    ASSERT(spin_is_locked(&its->vcmd_lock));

    if ( its->cwriter >= ITS_CMD_BUFFER_SIZE(its->cbaser) )
        return -1;

    while ( !its->move_src && its->creadr != its->cwriter )
    {
        int ret;

        ret = access_guest_memory_by_gpa(d, addr + its->creadr,
                                         command, sizeof(command), false);
        if ( ret )
            return ret;

        switch ( its_cmd_get_command(command) )
        {
        case GITS_CMD_CLEAR:
            ret = its_handle_clear(its, command);
            break;
        case GITS_CMD_DISCARD:
            ret = its_handle_discard(its, command);
            break;
        case GITS_CMD_INT:
            ret = its_handle_int(its, command);
            break;
        case GITS_CMD_INV:
            ret = its_handle_inv(its, command);
            break;
        case GITS_CMD_INVALL:
            ret = its_handle_invall(its, command);
            break;
        case GITS_CMD_MAPC:
            ret = its_handle_mapc(its, command);
            break;
        case GITS_CMD_MAPD:
            ret = its_handle_mapd(its, command);
            break;
        case GITS_CMD_MAPI:
        case GITS_CMD_MAPTI:
            ret = its_handle_mapti(its, command);
            break;
        case GITS_CMD_MOVALL:
            ret = its_handle_movall(its, command);
            break;
        case GITS_CMD_MOVI:
            ret = its_handle_movi(its, command);
            break;
        case GITS_CMD_SYNC:
            /* All earlier commands have completed before reaching SYNC. */
            break;
        default:
            gdprintk(XENLOG_WARNING, "vGITS: unhandled ITS command\n");
            dump_its_command(command);
            break;
        }

        if ( its->move_src )
            return 0;
        its_finish_command(its, command, ret);
    }

    return 0;
}

/*
 * A guest vCPU cannot wait for another CPU interface with vcmd_lock held.
 * Run on the idle vCPU so even the vCPU that rang the doorbell can be paused.
 * Other doorbells may extend the queue while the move remains at its head.
 */
static void cf_check its_finish_move(void *data)
{
    struct virt_its *its = data;
    struct vcpu *src = its->move_src, *dst = its->move_dst;
    int ret = 0;
    bool all = its_cmd_get_command(its->move_cmd) == GITS_CMD_MOVALL;

    vcpu_pause(src);
    vcpu_pause(dst);
    if ( all )
        vgic_move_all_lpis(src, dst);

    spin_lock(&its->vcmd_lock);
    if ( !all )
        ret = its_handle_movi(its, its->move_cmd);
    ASSERT(ret != -EAGAIN);
    its_finish_command(its, its->move_cmd, ret);
    its->move_src = NULL;
    spin_unlock(&its->vcmd_lock);
    vcpu_unpause(dst);
    vcpu_unpause(src);

    spin_lock(&its->vcmd_lock);
    if ( !its->d->is_dying && its->enabled &&
         vgic_its_handle_cmds(its->d, its) )
        gdprintk(XENLOG_WARNING, "error handling ITS commands\n");
    spin_unlock(&its->vcmd_lock);
}

/*****************************
 * ITS registers read access *
 *****************************/

/* Identifying as an ARM IP, using "X" as the product ID. */
#define GITS_IIDR_VALUE                 0x5800034c

static int vgic_v3_its_mmio_read(struct vcpu *v, mmio_info_t *info,
                                 register_t *r, void *priv)
{
    struct virt_its *its = priv;
    uint64_t reg;

    switch ( info->gpa & 0xffff )
    {
    case VREG32(GITS_CTLR):
    {
        /*
         * We try to avoid waiting for the command queue lock and report
         * non-quiescent if that lock is already taken.
         */
        bool have_cmd_lock;

        if ( info->dabt.size != DABT_WORD ) goto bad_width;

        have_cmd_lock = spin_trylock(&its->vcmd_lock);
        reg = its->enabled ? GITS_CTLR_ENABLE : 0;

        if ( have_cmd_lock && !its->move_src && its->cwriter == its->creadr )
            reg |= GITS_CTLR_QUIESCENT;

        if ( have_cmd_lock )
            spin_unlock(&its->vcmd_lock);

        *r = vreg_reg32_extract(reg, info);
        break;
    }

    case VREG32(GITS_IIDR):
        if ( info->dabt.size != DABT_WORD ) goto bad_width;
        *r = vreg_reg32_extract(GITS_IIDR_VALUE, info);
        break;

    case VREG64(GITS_TYPER):
        if ( !vgic_reg64_check_access(info->dabt) ) goto bad_width;

        reg = GITS_TYPER_PHYSICAL;
        reg |= (sizeof(struct vits_itte) - 1) << GITS_TYPER_ITT_SIZE_SHIFT;
        reg |= (its->evid_bits - 1) << GITS_TYPER_IDBITS_SHIFT;
        reg |= (its->devid_bits - 1) << GITS_TYPER_DEVIDS_SHIFT;
        *r = vreg_reg64_extract(reg, info);
        break;

    case VRANGE32(0x0018, 0x001C):
        goto read_reserved;
    case VRANGE32(0x0020, 0x003C):
        goto read_impl_defined;
    case VRANGE32(0x0040, 0x007C):
        goto read_reserved;

    case VREG64(GITS_CBASER):
        if ( !vgic_reg64_check_access(info->dabt) ) goto bad_width;
        spin_lock(&its->its_lock);
        *r = vreg_reg64_extract(its->cbaser, info);
        spin_unlock(&its->its_lock);
        break;

    case VREG64(GITS_CWRITER):
        if ( !vgic_reg64_check_access(info->dabt) ) goto bad_width;

        /* CWRITER is only written by the guest, so no extra locking here. */
        reg = its->cwriter;
        *r = vreg_reg64_extract(reg, info);
        break;

    case VREG64(GITS_CREADR):
        if ( !vgic_reg64_check_access(info->dabt) ) goto bad_width;

        /*
         * Lockless access, to avoid waiting for the whole command queue to be
         * finished completely. Xen updates its->creadr atomically after each
         * command has been handled, this allows other VCPUs to monitor the
         * progress.
         */
        reg = read_u64_atomic(&its->creadr);
        *r = vreg_reg64_extract(reg, info);
        break;

    case VRANGE64(0x0098, 0x00F8):
        goto read_reserved;

    case VREG64(GITS_BASER0):           /* device table */
        if ( !vgic_reg64_check_access(info->dabt) ) goto bad_width;
        spin_lock(&its->its_lock);
        *r = vreg_reg64_extract(its->baser_dev, info);
        spin_unlock(&its->its_lock);
        break;

    case VREG64(GITS_BASER1):           /* collection table */
        if ( !vgic_reg64_check_access(info->dabt) ) goto bad_width;
        spin_lock(&its->its_lock);
        *r = vreg_reg64_extract(its->baser_coll, info);
        spin_unlock(&its->its_lock);
        break;

    case VRANGE64(GITS_BASER2, GITS_BASER7):
        goto read_as_zero_64;
    case VRANGE32(0x0140, 0xBFFC):
        goto read_reserved;
    case VRANGE32(0xC000, 0xFFCC):
        goto read_impl_defined;
    case VRANGE32(0xFFD0, 0xFFE4):
        goto read_impl_defined;

    case VREG32(GITS_PIDR2):
        if ( info->dabt.size != DABT_WORD ) goto bad_width;
        *r = vreg_reg32_extract(GIC_PIDR2_ARCH_GICv3, info);
        break;

    case VRANGE32(0xFFEC, 0xFFFC):
        goto read_impl_defined;

    default:
        printk(XENLOG_G_ERR
               "%pv: vGITS: unhandled read r%d offset %#04lx\n",
               v, info->dabt.reg, (unsigned long)info->gpa & 0xffff);
        return 0;
    }

    return 1;

read_as_zero_64:
    if ( !vgic_reg64_check_access(info->dabt) ) goto bad_width;
    *r = 0;

    return 1;

read_impl_defined:
    printk(XENLOG_G_DEBUG
           "%pv: vGITS: RAZ on implementation defined register offset %#04lx\n",
           v, info->gpa & 0xffff);
    *r = 0;
    return 1;

read_reserved:
    printk(XENLOG_G_DEBUG
           "%pv: vGITS: RAZ on reserved register offset %#04lx\n",
           v, info->gpa & 0xffff);
    *r = 0;
    return 1;

bad_width:
    printk(XENLOG_G_ERR "vGITS: bad read width %d r%d offset %#04lx\n",
           info->dabt.size, info->dabt.reg, (unsigned long)info->gpa & 0xffff);

    return 0;
}

/******************************
 * ITS registers write access *
 ******************************/

static unsigned int its_baser_table_size(uint64_t baser)
{
    unsigned int ret, page_size[4] = {SZ_4K, SZ_16K, SZ_64K, SZ_64K};

    ret = page_size[(baser >> GITS_BASER_PAGE_SIZE_SHIFT) & 3];

    return ret * ((baser & GITS_BASER_SIZE_MASK) + 1);
}

static unsigned int its_baser_nr_entries(uint64_t baser)
{
    unsigned int entry_size = GITS_BASER_ENTRY_SIZE(baser);

    return its_baser_table_size(baser) / entry_size;
}

/* Must be called with the ITS lock held. */
static bool vgic_v3_verify_its_status(struct virt_its *its, bool status)
{
    ASSERT(spin_is_locked(&its->its_lock));

    if ( !status )
        return false;

    if ( !(its->cbaser & GITS_VALID_BIT) ||
         !(its->baser_dev & GITS_VALID_BIT) ||
         !(its->baser_coll & GITS_VALID_BIT) )
    {
        printk(XENLOG_G_WARNING "d%d tried to enable ITS without having the tables configured.\n",
               its->d->domain_id);
        return false;
    }

    /*
     * TODO: Protect against a guest crafting ITS tables.
     * The spec says that "at the time of the new allocation for use by the ITS"
     * all tables must contain zeroes. We could enforce this here by clearing
     * all the tables, but this would be moot since at the moment the guest
     * can change the tables at any point in time anyway. Right now there are
     * expectations about the tables being consistent (a VCPU lock protecting
     * an LPI), which should go away with proper per-IRQ locking.
     * So for now we ignore this issue and rely on Dom0 not doing bad things.
     */
    ASSERT(is_hardware_domain(its->d));

    return true;
}

static void sanitize_its_base_reg(uint64_t *reg)
{
    uint64_t r = *reg;

    /* Avoid outer shareable. */
    switch ( (r >> GITS_BASER_SHAREABILITY_SHIFT) & 0x03 )
    {
    case GIC_BASER_OuterShareable:
        r &= ~GITS_BASER_SHAREABILITY_MASK;
        r |= GIC_BASER_InnerShareable << GITS_BASER_SHAREABILITY_SHIFT;
        break;
    default:
        break;
    }

    /* Avoid any inner non-cacheable mapping. */
    switch ( (r >> GITS_BASER_INNER_CACHEABILITY_SHIFT) & 0x07 )
    {
    case GIC_BASER_CACHE_nCnB:
    case GIC_BASER_CACHE_nC:
        r &= ~GITS_BASER_INNER_CACHEABILITY_MASK;
        r |= GIC_BASER_CACHE_RaWb << GITS_BASER_INNER_CACHEABILITY_SHIFT;
        break;
    default:
        break;
    }

    /* Only allow non-cacheable or same-as-inner. */
    switch ( (r >> GITS_BASER_OUTER_CACHEABILITY_SHIFT) & 0x07 )
    {
    case GIC_BASER_CACHE_SameAsInner:
    case GIC_BASER_CACHE_nC:
        break;
    default:
        r &= ~GITS_BASER_OUTER_CACHEABILITY_MASK;
        r |= GIC_BASER_CACHE_nC << GITS_BASER_OUTER_CACHEABILITY_SHIFT;
        break;
    }

    *reg = r;
}

static int vgic_v3_its_mmio_write(struct vcpu *v, mmio_info_t *info,
                                  register_t r, void *priv)
{
    struct domain *d = v->domain;
    struct virt_its *its = priv;
    uint64_t reg;
    uint32_t reg32;

    switch ( info->gpa & 0xffff )
    {
    case VREG32(GITS_CTLR):
    {
        uint32_t ctlr;

        if ( info->dabt.size != DABT_WORD ) goto bad_width;

        /*
         * We need to take the vcmd_lock to prevent a guest from disabling
         * the ITS while commands are still processed.
         */
        spin_lock(&its->vcmd_lock);
        if ( its->move_src && !(r & GITS_CTLR_ENABLE) )
        {
            spin_unlock(&its->vcmd_lock);
            return -ERESTART;
        }
        spin_lock(&its->its_lock);
        ctlr = its->enabled ? GITS_CTLR_ENABLE : 0;
        reg32 = ctlr;
        vreg_reg32_update(&reg32, r, info);

        if ( (ctlr ^ reg32) & GITS_CTLR_ENABLE )
            its->enabled = vgic_v3_verify_its_status(its,
                                                     reg32 & GITS_CTLR_ENABLE);
        spin_unlock(&its->its_lock);

        /* Commands queued while disabled become eligible on enable. */
        if ( !(ctlr & GITS_CTLR_ENABLE) && its->enabled &&
             vgic_its_handle_cmds(d, its) )
            gdprintk(XENLOG_WARNING, "error handling ITS commands\n");

        spin_unlock(&its->vcmd_lock);
        return 1;
    }

    case VREG32(GITS_IIDR):
        goto write_ignore_32;

    case VREG32(GITS_TYPER):
        goto write_ignore_32;

    case VRANGE32(0x0018, 0x001C):
        goto write_reserved;
    case VRANGE32(0x0020, 0x003C):
        goto write_impl_defined;
    case VRANGE32(0x0040, 0x007C):
        goto write_reserved;

    case VREG64(GITS_CBASER):
        if ( !vgic_reg64_check_access(info->dabt) ) goto bad_width;

        spin_lock(&its->its_lock);
        /* Changing base registers with the ITS enabled is UNPREDICTABLE. */
        if ( its->enabled )
        {
            spin_unlock(&its->its_lock);
            gdprintk(XENLOG_WARNING,
                     "vGITS: tried to change CBASER with the ITS enabled.\n");
            return 1;
        }

        reg = its->cbaser;
        vreg_reg64_update(&reg, r, info);
        sanitize_its_base_reg(&reg);

        its->cbaser = reg;
        its->creadr = 0;
        spin_unlock(&its->its_lock);

        return 1;

    case VREG64(GITS_CWRITER):
        if ( !vgic_reg64_check_access(info->dabt) ) goto bad_width;

        spin_lock(&its->vcmd_lock);
        reg = ITS_CMD_OFFSET(its->cwriter);
        vreg_reg64_update(&reg, r, info);
        its->cwriter = ITS_CMD_OFFSET(reg);

        if ( its->enabled )
            if ( vgic_its_handle_cmds(d, its) )
                gdprintk(XENLOG_WARNING, "error handling ITS commands\n");

        spin_unlock(&its->vcmd_lock);

        return 1;

    case VREG64(GITS_CREADR):
        goto write_ignore_64;

    case VRANGE32(0x0098, 0x00FC):
        goto write_reserved;

    case VREG64(GITS_BASER0):           /* device table */
        if ( !vgic_reg64_check_access(info->dabt) ) goto bad_width;

        spin_lock(&its->its_lock);

        /*
         * Changing base registers with the ITS enabled is UNPREDICTABLE,
         * we choose to ignore it, but warn.
         */
        if ( its->enabled )
        {
            spin_unlock(&its->its_lock);
            gdprintk(XENLOG_WARNING, "vGITS: tried to change BASER with the ITS enabled.\n");

            return 1;
        }

        reg = its->baser_dev;
        vreg_reg64_update(&reg, r, info);

        /* We don't support indirect tables for now. */
        reg &= ~(GITS_BASER_RO_MASK | GITS_BASER_INDIRECT);
        reg |= (sizeof(dev_table_entry_t) - 1) << GITS_BASER_ENTRY_SIZE_SHIFT;
        reg |= GITS_BASER_TYPE_DEVICE << GITS_BASER_TYPE_SHIFT;
        sanitize_its_base_reg(&reg);

        if ( reg & GITS_VALID_BIT )
        {
            its->max_devices = its_baser_nr_entries(reg);
            if ( its->max_devices > BIT(its->devid_bits, UL) )
                its->max_devices = BIT(its->devid_bits, UL);
        }
        else
            its->max_devices = 0;

        its->baser_dev = reg;
        spin_unlock(&its->its_lock);
        return 1;

    case VREG64(GITS_BASER1):           /* collection table */
        if ( !vgic_reg64_check_access(info->dabt) ) goto bad_width;

        spin_lock(&its->its_lock);
        /*
         * Changing base registers with the ITS enabled is UNPREDICTABLE,
         * we choose to ignore it, but warn.
         */
        if ( its->enabled )
        {
            spin_unlock(&its->its_lock);
            gdprintk(XENLOG_INFO, "vGITS: tried to change BASER with the ITS enabled.\n");
            return 1;
        }

        reg = its->baser_coll;
        vreg_reg64_update(&reg, r, info);
        /* No indirect tables for the collection table. */
        reg &= ~(GITS_BASER_RO_MASK | GITS_BASER_INDIRECT);
        reg |= (sizeof(coll_table_entry_t) - 1) << GITS_BASER_ENTRY_SIZE_SHIFT;
        reg |= GITS_BASER_TYPE_COLLECTION << GITS_BASER_TYPE_SHIFT;
        sanitize_its_base_reg(&reg);

        if ( reg & GITS_VALID_BIT )
            its->max_collections = its_baser_nr_entries(reg);
        else
            its->max_collections = 0;
        its->baser_coll = reg;
        spin_unlock(&its->its_lock);
        return 1;

    case VRANGE64(GITS_BASER2, GITS_BASER7):
        goto write_ignore_64;

    case VRANGE32(0x0140, 0xBFFC):
        goto write_reserved;
    case VRANGE32(0xC000, 0xFFCC):
        goto write_impl_defined;
    case VRANGE32(0xFFD0, 0xFFE4):      /* IMPDEF identification registers */
        goto write_impl_defined;

    case VREG32(GITS_PIDR2):
        goto write_ignore_32;

    case VRANGE32(0xFFEC, 0xFFFC):      /* IMPDEF identification registers */
        goto write_impl_defined;

    default:
        printk(XENLOG_G_ERR
               "%pv: vGITS: unhandled write r%d offset %#04lx\n",
               v, info->dabt.reg, (unsigned long)info->gpa & 0xffff);
        return 0;
    }

    ASSERT_UNREACHABLE();
    return 1;

write_ignore_64:
    if ( !vgic_reg64_check_access(info->dabt) ) goto bad_width;
    return 1;

write_ignore_32:
    if ( info->dabt.size != DABT_WORD ) goto bad_width;
    return 1;

write_impl_defined:
    printk(XENLOG_G_DEBUG
           "%pv: vGITS: WI on implementation defined register offset %#04lx\n",
           v, info->gpa & 0xffff);
    return 1;

write_reserved:
    printk(XENLOG_G_DEBUG
           "%pv: vGITS: WI on implementation defined register offset %#04lx\n",
           v, info->gpa & 0xffff);
    return 1;

bad_width:
    printk(XENLOG_G_ERR "vGITS: bad write width %d r%d offset %#08lx\n",
           info->dabt.size, info->dabt.reg, (unsigned long)info->gpa & 0xffff);

    return 0;
}

static const struct mmio_handler_ops vgic_its_mmio_handler = {
    .read  = vgic_v3_its_mmio_read,
    .write = vgic_v3_its_mmio_write,
};

/* Revisit stable event bindings after a management affinity change. */
static void cf_check its_refresh_host_affinity(void *data)
{
    struct virt_its *its = data;
    struct vits_lpi *lpi;

    spin_lock(&its->vcmd_lock);
    list_for_each_entry ( lpi, &its->mapped_lpis, entry )
    {
        struct vcpu *v = domain_vcpu(its->d, read_atomic(&lpi->target));

        if ( v )
            its_set_host_affinity(its, &lpi->pending, v);
    }
    spin_unlock(&its->vcmd_lock);
}

static void cf_check its_retry_host_affinity(void *data)
{
    struct virt_its *its = data;

    tasklet_schedule(&its->affinity_tasklet);
}

void arch_irq_affinity_changed(struct domain *d)
{
    struct virt_its *its;

    if ( !gicv3_its_lpi_affinity || !d->arch.vgic.has_its || d->is_dying )
        return;

    list_for_each_entry ( its, &d->arch.vgic.vits_list, vits_list )
        tasklet_schedule(&its->affinity_tasklet);
}

static int vgic_v3_its_init_virtual(struct domain *d, paddr_t guest_addr,
                                    paddr_t host_addr,
                                    unsigned int devid_bits,
                                    unsigned int evid_bits)
{
    struct virt_its *its;
    uint64_t base_attr;
    paddr_t host_doorbell_addr = host_addr + ITS_DOORBELL_OFFSET;

    its = xzalloc(struct virt_its);
    if ( !its )
        return -ENOMEM;

    base_attr  = GIC_BASER_InnerShareable << GITS_BASER_SHAREABILITY_SHIFT;
    base_attr |= GIC_BASER_CACHE_SameAsInner << GITS_BASER_OUTER_CACHEABILITY_SHIFT;
    base_attr |= GIC_BASER_CACHE_RaWaWb << GITS_BASER_INNER_CACHEABILITY_SHIFT;

    its->cbaser  = base_attr;
    base_attr |= 0ULL << GITS_BASER_PAGE_SIZE_SHIFT;    /* 4K pages */
    its->baser_dev = GITS_BASER_TYPE_DEVICE << GITS_BASER_TYPE_SHIFT;
    its->baser_dev |= (sizeof(dev_table_entry_t) - 1) <<
                      GITS_BASER_ENTRY_SIZE_SHIFT;
    its->baser_dev |= base_attr;
    its->baser_coll  = GITS_BASER_TYPE_COLLECTION << GITS_BASER_TYPE_SHIFT;
    its->baser_coll |= (sizeof(coll_table_entry_t) - 1) <<
                       GITS_BASER_ENTRY_SIZE_SHIFT;
    its->baser_coll |= base_attr;
    its->d = d;
    its->doorbell_address = guest_addr + ITS_DOORBELL_OFFSET;
    its->devid_bits = devid_bits;
    its->evid_bits = evid_bits;
    spin_lock_init(&its->vcmd_lock);
    tasklet_init(&its->move_tasklet, its_finish_move, its);
    spin_lock_init(&its->its_lock);
    INIT_LIST_HEAD(&its->mapped_lpis);

    register_mmio_handler(d, &vgic_its_mmio_handler, guest_addr, SZ_64K, its);

    if ( is_iommu_enabled(its->d) )
    {
        mfn_t mfn = maddr_to_mfn(host_doorbell_addr);
        unsigned int flush_flags = 0;
        int ret = iommu_map(its->d, _dfn(PFN_DOWN(its->doorbell_address)),
                            mfn, 1, IOMMUF_writable, &flush_flags);

        if ( ret < 0 )
        {
            printk(XENLOG_G_ERR
                    "GICv3: Map ITS translation register for %pd failed.\n",
                    its->d);
            return ret;
        }

        ret = iommu_iotlb_flush(its->d, _dfn(PFN_DOWN(its->doorbell_address)), 1, flush_flags);
        if ( ret < 0 )
            return ret;
    }

    /* Register the virtual ITS to be able to clean it up later. */
    if ( gicv3_its_lpi_affinity )
    {
        tasklet_init(&its->affinity_tasklet, its_refresh_host_affinity, its);
        init_timer(&its->affinity_retry, its_retry_host_affinity, its,
                   smp_processor_id());
    }
    list_add_tail(&its->vits_list, &d->arch.vgic.vits_list);

    return 0;
}

unsigned int vgic_v3_its_count(const struct domain *d)
{
    struct host_its *hw_its;
    unsigned int ret = 0;

    /* Only Dom0 can use emulated ITSes so far. */
    if ( !is_hardware_domain(d) )
        return 0;

    list_for_each_entry(hw_its, &host_its_list, entry)
        ret++;

    return ret;
}

/*
 * For a hardware domain, this will iterate over the host ITSes
 * and map one virtual ITS per host ITS at the same address.
 */
int vgic_v3_its_init_domain(struct domain *d)
{
    int ret;

    INIT_LIST_HEAD(&d->arch.vgic.vits_list);
    spin_lock_init(&d->arch.vgic.its_devices_lock);
    d->arch.vgic.its_devices = RB_ROOT;

    if ( is_hardware_domain(d) )
    {
        struct host_its *hw_its;

        list_for_each_entry(hw_its, &host_its_list, entry)
        {
            /*
             * For each host ITS create a virtual ITS using the same
             * base and thus doorbell address.
             * Use the same number of device ID and event ID bits as the host.
             */
            ret = vgic_v3_its_init_virtual(d, hw_its->addr, hw_its->addr,
                                           hw_its->devid_bits,
                                           hw_its->evid_bits);
            if ( ret )
                return ret;
            else
                d->arch.vgic.has_its = true;
        }
    }

    return 0;
}

void vgic_v3_its_stop(struct domain *d)
{
    struct virt_its *its;

    if ( list_head_is_null(&d->arch.vgic.vits_list) )
        return;
    list_for_each_entry ( its, &d->arch.vgic.vits_list, vits_list )
    {
        if ( gicv3_its_lpi_affinity )
        {
            kill_timer(&its->affinity_retry);
            tasklet_kill(&its->affinity_tasklet);
        }
        tasklet_kill(&its->move_tasklet);
    }
}

void vgic_v3_its_free_domain(struct domain *d)
{
    struct virt_its *pos, *temp;

    /* Cope with uninitialized vITS */
    if ( list_head_is_null(&d->arch.vgic.vits_list) )
        return;

    /* Creation rollback can bypass arch_domain_teardown(). */
    vgic_v3_its_stop(d);
    list_for_each_entry_safe( pos, temp, &d->arch.vgic.vits_list, vits_list )
    {
        list_del(&pos->vits_list);
        xfree(pos);
    }

    ASSERT(RB_EMPTY_ROOT(&d->arch.vgic.its_devices));
}

/*
 * Local variables:
 * mode: C
 * c-file-style: "BSD"
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */
