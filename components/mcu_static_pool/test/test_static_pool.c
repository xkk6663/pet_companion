#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "static_pool.h"

int main(void)
{
    void *a = static_pool_alloc(100, "test-a");
    assert(a != NULL);
    assert(((uintptr_t)a & 15u) == 0);
    assert(static_pool_used() == 112);

    void *b = static_pool_alloc(200, "test-b");
    assert(b != NULL);
    assert(((uintptr_t)b & 15u) == 0);
    assert(static_pool_used() == 320);

    size_t before = static_pool_used();
    assert(static_pool_alloc(0, "zero") == NULL);
    assert(static_pool_used() == before);

    assert(static_pool_alloc(STATIC_POOL_TOTAL, "too-big") == NULL);
    assert(static_pool_free() == STATIC_POOL_TOTAL - 320);

    printf("ALL PASS: static_pool used=%u free=%u total=%u\n",
           (unsigned)static_pool_used(), (unsigned)static_pool_free(),
           (unsigned)STATIC_POOL_TOTAL);
    return 0;
}
