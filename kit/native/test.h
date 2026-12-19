#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do {                                                   \
    if ( !(x) ) {                                                       \
        fprintf(stderr, "%s:%u: %s\n", __FILE__, __LINE__, #x);          \
        exit(1);                                                        \
    }                                                                   \
} while ( false )

#define ASSERT(x) CHECK(x)
#define BUG() CHECK(false)
#define BIT(n, suffix) (1 ## suffix << (n))
#define SZ_64K 0x10000
#define SZ_128K 0x20000
#define SZ_256K 0x40000
#define min(a, b) ((a) < (b) ? (a) : (b))
