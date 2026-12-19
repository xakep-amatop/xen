#include "test.h"
#define LPI_BLOCK 32
#define LPI_OFFSET 8192
#define DOMID_INVALID 0xffff
#define spin_lock(x) ((void)(x))
#define spin_unlock(x) ((void)(x))
#define write_u64_atomic(p, v) (*(p) = (v))
union host_lpi { uint64_t data; uint16_t dom_id; };
static union host_lpi slots[128];
static struct { uint32_t next_free_lpi; int host_lpis_lock; } lpi_data;
static union host_lpi *gic_get_host_lpi(uint32_t id)
{
    return (id >= LPI_OFFSET && id < LPI_OFFSET + 128)
           ? slots + id - LPI_OFFSET : NULL;
}
#include "production.inc"

int main(void)
{
    unsigned int i;

    lpi_data.next_free_lpi = 128;
    gicv3_free_host_lpi_block(LPI_OFFSET + 32);
    for ( i = 0; i < 128; ++i )
        CHECK((slots[i].dom_id == DOMID_INVALID) == (i >= 32 && i < 64));
    CHECK(lpi_data.next_free_lpi == 32);
    gicv3_free_host_lpi_block(LPI_OFFSET + 96);
    CHECK(lpi_data.next_free_lpi == 32);
    gicv3_free_host_lpi_block(LPI_OFFSET);
    CHECK(lpi_data.next_free_lpi == 0);
    return 0;
}
