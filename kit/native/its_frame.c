#include "test.h"

#define __init
#define printk(...) ((void)0)
#define GITS_PIDR2 0xffe8
#define GIC_PIDR2_ARCH_MASK 0xf0
#define GIC_PIDR2_ARCH_GICv3 0x30
#define GIC_PIDR2_ARCH_GICv4 0x40
struct host_its { uint64_t addr, size; void *its_base; };
static unsigned char control[SZ_64K];
static unsigned int maps, reads, disables, unmaps, quirks;
static int disable_rc;
static uint32_t pidr2;
static void *ioremap_nocache(uint64_t addr, uint64_t size)
{
    CHECK(addr != 0 && size <= sizeof(control));
    ++maps;
    return control;
}
static uint32_t readl_relaxed(void *addr)
{
    CHECK(addr == control + GITS_PIDR2);
    ++reads;
    return pidr2;
}
static int gicv3_disable_its(struct host_its *its)
{
    CHECK(its->its_base == control);
    ++disables;
    return disable_rc;
}
static void gicv3_its_collect_quirks(struct host_its *its)
{
    CHECK(its->its_base == control);
    ++quirks;
}
static void iounmap(void *base) { CHECK(base == control); ++unmaps; }
#include "production.inc"

int main(void)
{
    struct host_its its = { .addr = 0x10000, .size = sizeof(control) };

    for ( unsigned int i = 0; i < 2; ++i )
    {
        pidr2 = 0x32U + i * 0x10;
        CHECK(gicv3_its_prepare_single_its(&its) == 0);
        CHECK(disables == i + 1 && quirks == i + 1);
    }
    pidr2 = 0x20;
    CHECK(gicv3_its_prepare_single_its(&its) == -ENODEV);
    CHECK(disables == 2 && unmaps == 1 && its.its_base == NULL);
    its.size = GITS_PIDR2;
    CHECK(gicv3_its_prepare_single_its(&its) == -EINVAL);
    CHECK(maps == 3 && reads == 3);
    its.size = sizeof(control);
    pidr2 = 0x30;
    disable_rc = -ETIMEDOUT;
    CHECK(gicv3_its_prepare_single_its(&its) == -ETIMEDOUT);
    CHECK(disables == 3 && quirks == 2 && unmaps == 2 && its.its_base == NULL);
    return 0;
}
