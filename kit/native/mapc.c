/* SPDX-License-Identifier: GPL-2.0-only */
#include "test.h"
#define UNMAPPED_COLLECTION UINT16_MAX
struct domain { unsigned int max_vcpus; };
struct virt_its { struct domain *d; unsigned int max_collections; int its_lock; };
static bool valid;
static int result, stores;
#define its_cmd_get_collection(cmd) 1U
#define its_cmd_mask_field(cmd, word, shift, size) 0U
#define its_cmd_get_validbit(cmd) valid
#define spin_lock(l) do { CHECK(!*(l)); *(l) = 1; } while (0)
#define spin_unlock(l) do { CHECK(*(l)); *(l) = 0; } while (0)
static int its_set_collection(struct virt_its *its, unsigned int col, uint16_t target)
{
    CHECK(its->its_lock && col == 1);
    CHECK(target == (valid ? 0 : UNMAPPED_COLLECTION));
    ++stores;
    return result;
}
#include "production.inc"

int main(void)
{
    struct domain domain = { 1 };
    struct virt_its its = { &domain, 2, 0 };
    uint64_t cmd[4] = { 0 };

    for ( unsigned int i = 0; i < 4; ++i )
    {
        valid = (i & 1) != 0;
        result = i < 2 ? 0 : -EIO;
        CHECK(its_handle_mapc(&its, cmd) == result);
        CHECK(!its.its_lock && stores == i + 1);
    }
    return 0;
}
