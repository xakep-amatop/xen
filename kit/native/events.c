#include "test.h"
#define LPI_BLOCK 32
struct caps { unsigned int evid_bits; };
static unsigned int fls(unsigned int n) { return n ? 32U - __builtin_clz(n) : 0; }
#include "production.inc"

int main(void)
{
    struct caps caps = { .evid_bits = 5 };

    CHECK(event_check(&caps, 0) == -EINVAL);
    CHECK(event_check(&caps, 1) == 0);
    CHECK(event_check(&caps, 32) == 0);
    CHECK(event_check(&caps, 33) == -EINVAL);

    caps.evid_bits = 6;
    CHECK(event_check(&caps, 32) == 0);
    CHECK(event_check(&caps, 64) == 0);
    CHECK(event_check(&caps, 65) == -EINVAL);

    caps.evid_bits = 31;
    CHECK(event_check(&caps, 1ULL << 31) == 0);
    CHECK(event_check(&caps, (1ULL << 31) + 1) == -EINVAL);

    caps.evid_bits = 32;
    CHECK(event_check(&caps, 1ULL << 31) == 0);
    CHECK(event_check(&caps, (1ULL << 31) + 1) == -EINVAL);
    CHECK(event_check(&caps, 1ULL << 32) == -EINVAL);
    CHECK(event_check(&caps, (1ULL << 32) + 1) == -EINVAL);
    return 0;
}
