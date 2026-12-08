#include <stdlib.h>

#include <lebirun/mem_map.h>

void *kmalloc(size_t size)
{
    return malloc(size);
}

void *krealloc(void *ptr, size_t size)
{
    return realloc(ptr, size);
}

void kfree(void *ptr)
{
    free(ptr);
}
