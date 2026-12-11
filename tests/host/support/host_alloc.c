#include <stdlib.h>

#include <lebirun/mem_map.h>

static int fail_realloc;

void host_fail_next_realloc(void)
{
    fail_realloc = 1;
}

void *kmalloc(size_t size)
{
    return malloc(size);
}

void *krealloc(void *ptr, size_t size)
{
    if (fail_realloc) {
        fail_realloc = 0;
        return NULL;
    }
    return realloc(ptr, size);
}

void kfree(void *ptr)
{
    free(ptr);
}
