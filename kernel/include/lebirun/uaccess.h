#ifndef UACCESS_H
#define UACCESS_H

#include <stddef.h>
#include <stdint.h>

#define UACCESS_READ 1
#define UACCESS_WRITE 2

extern int smap_enabled;

static inline void user_access_begin(void) {
    if (smap_enabled) __asm__ volatile ("stac" ::: "memory", "cc");
}

static inline void user_access_end(void) {
    if (smap_enabled) __asm__ volatile ("clac" ::: "memory", "cc");
}

int user_access_ok(const void *ptr, size_t size, int access);
int copy_from_user(void *dest, const void *src, size_t size);
int copy_from_user_nofault(void *dest, const void *src, size_t size);
int copy_to_user(void *dest, const void *src, size_t size);
int copy_to_user_nofault(void *dest, const void *src, size_t size);
struct task;
int copy_to_task_user_locked(struct task *task, void *dest, const void *src, size_t size);
int clear_user(void *dest, size_t size);
int uaccess_fixup(uint64_t *rip);
int strnlen_user(const char *src, size_t max_size, size_t *length);
int copy_string_from_user(char *dest, const char *src, size_t dest_size);
char *copy_string_from_user_alloc_len(const char *src, size_t *length_out);
char *copy_string_from_user_alloc(const char *src);

#endif
