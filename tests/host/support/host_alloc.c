#include <stdlib.h>
#include <string.h>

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

void *kcalloc(size_t count, size_t size)
{
    return calloc(count, size);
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

void *krealloc_grow_array(void *array, int capacity, int *new_capacity,
                          int init_count, size_t elem_size)
{
    int count;
    size_t old_size;
    size_t size;
    void *grown;

    if (!new_capacity || capacity < 0 || capacity > INT32_MAX / 2 ||
        init_count < 1 || elem_size == 0) return NULL;
    count = capacity ? 2 * capacity : init_count;
    if ((size_t)count > SIZE_MAX / elem_size) return NULL;
    old_size = (size_t)capacity * elem_size;
    size = (size_t)count * elem_size;
    grown = krealloc(array, size);
    if (!grown) return NULL;
    memset((uint8_t *)grown + old_size, 0, size - old_size);
    *new_capacity = count;
    return grown;
}
