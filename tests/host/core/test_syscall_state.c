#include <string.h>

#include <lebirun/creds.h>

#include "host.h"
#include "syscalls/syscall_pthread.c"
#include "syscalls/syscall_regex.c"

static task_t parent = {.pid = 20, .pml4_phys = 0x1000};
static task_t child = {.pid = 21, .pml4_phys = 0x2000};
static task_t *running = &parent;
static unsigned wakeups;
uint64_t pit_freq = 1000;

int socket_restartable(int fd, int sending, int default_result)
{
    (void)fd;
    (void)sending;
    return default_result;
}

void task_timer_signal_delivered(int id, int overrun)
{
    (void)id;
    (void)overrun;
}

task_t *task_current(void)
{
    return running;
}

void smp_tlb_flush_poll(void)
{
    assert(0);
}

int copy_from_user(void *dest, const void *src, size_t size)
{
    memcpy(dest, src, size);
    return 0;
}

int copy_to_user(void *dest, const void *src, size_t size)
{
    memcpy(dest, src, size);
    return 0;
}

char *copy_string_from_user_alloc(const char *source)
{
    size_t size = strlen(source) + 1;
    char *copy = kmalloc(size);

    if (copy) memcpy(copy, source, size);
    return copy;
}

void waitq_init(wait_queue_t *queue)
{
    queue->head = NULL;
}

void waitq_wait(wait_queue_t *queue)
{
    (void)queue;
    assert(0);
}

void waitq_wake_one(wait_queue_t *queue)
{
    assert(!queue->head);
    wakeups++;
}

static void test_syscall_dispatch_replaces_and_removes_handlers(void)
{
    const int extended = SYSCALL_CLOSE_RANGE;
    void *first = (void *)(uintptr_t)(KERNEL_VMA + 0x400);
    void *second = (void *)(uintptr_t)(KERNEL_VMA + 0x1000800);

    syscall_table_set(SYSCALL_GETPID, first);
    assert(syscall_table_get(SYSCALL_GETPID) == first);
    syscall_table_set(SYSCALL_GETPID, second);
    syscall_table_set(extended, first);
    assert(syscall_table_get(SYSCALL_GETPID) == second && syscall_table_get(extended) == first);
    syscall_table_set(SYSCALL_GETPID, first);
    syscall_table_set(extended, NULL);
    assert(syscall_table_get(SYSCALL_GETPID) == first && !syscall_table_get(extended));
    syscall_table_set(SYSCALL_GETPID, NULL);
    assert(!syscall_table_get(SYSCALL_GETPID));
}

static void test_credential_filter_copy_cannot_widen_existing_mask(void)
{
    uint64_t allowed = 1ULL << SYSCALL_GETPID;
    uint64_t additions = (1ULL << SYSCALL_GETPID) | (1ULL << SYSCALL_READ);

    creds_init_task(&parent);
    creds_init_task(&child);
    assert(creds_syscall_allowed(&parent, SYSCALL_READ));
    assert(creds_set_syscall_mask_ex(&parent, &allowed, 1, 0) == 0);
    assert(creds_set_syscall_mask_ex(&parent, &additions, 1, 1) == 0);
    assert(creds_copy_task(&parent, &child) == 0);
    creds_release_task(&parent);
    assert(creds_syscall_allowed(&child, SYSCALL_GETPID));
    assert(!creds_syscall_allowed(&child, SYSCALL_READ));
    assert(!creds_syscall_allowed(&child, SYSCALL_CLOSE_RANGE));
    creds_release_task(&child);
}

static void test_signal_mask_copy_and_unblockable_signals(void)
{
    uint64_t user_signal = 1ULL << (10 - 1);
    uint64_t kill_signal = 1ULL << (9 - 1);
    uint64_t stop_signal = 1ULL << (19 - 1);

    assert(signal_set_blocked_mask(&parent, user_signal | kill_signal | stop_signal) == 0);
    assert(signal_blocked_mask(&parent) == user_signal);
    assert(signals_copy_task(&child, &parent) == 0);
    assert(signal_set_blocked_mask(&parent, 0) == 0);
    assert(signal_blocked_mask(&child) == user_signal && signal_pending_mask(&child) == 0);
    task_free_signal_data(&child);
    task_free_signal_data(&parent);
}

static void test_pthread_mutex_owner_and_recursive_unlock(void)
{
    int slot;

    assert(sys_pthread_mutex_init((uintptr_t)&slot, NULL, 0) == 0);
    assert(sys_pthread_mutex_lock((uintptr_t)&slot, NULL, 0) == 0);
    assert(sys_pthread_mutex_trylock((uintptr_t)&slot, NULL, 0) == 0);
    running = &child;
    assert(sys_pthread_mutex_trylock((uintptr_t)&slot, NULL, 0) == -EBUSY);
    assert(sys_pthread_mutex_unlock((uintptr_t)&slot, NULL, 0) == -EPERM);
    running = &parent;
    assert(sys_pthread_mutex_unlock((uintptr_t)&slot, NULL, 0) == 0 && !wakeups);
    assert(sys_pthread_mutex_destroy((uintptr_t)&slot, NULL, 0) == -EBUSY);
    assert(sys_pthread_mutex_unlock((uintptr_t)&slot, NULL, 0) == 0 && wakeups == 1);
    assert(sys_pthread_mutex_destroy((uintptr_t)&slot, NULL, 0) == 0);
}

static void test_regex_handles_follow_address_space(void)
{
    kernel_regex_t regex;
    kernel_regmatch_t matches[2];

    assert(sys_regcomp((uintptr_t)&regex, "^([a-z]+)-[0-9]+$", REG_EXTENDED) == REG_OK);
    assert(regex.re_nsub == 1);
    assert(sys_regexec((uintptr_t)&regex, "leb-42", 2, (uintptr_t)matches) == REG_OK);
    assert(matches[0].rm_so == 0 && matches[0].rm_eo == 6);
    assert(matches[1].rm_so == 0 && matches[1].rm_eo == 3);
    running = &child;
    assert(sys_regexec((uintptr_t)&regex, "leb-42", 2, (uintptr_t)matches) == REG_BADPAT);
    running = &parent;
    assert(sys_regfree((uintptr_t)&regex, NULL, 0) == 0 && !regex.opaque);
}

int main(void)
{
    RUN(test_syscall_dispatch_replaces_and_removes_handlers);
    RUN(test_credential_filter_copy_cannot_widen_existing_mask);
    RUN(test_signal_mask_copy_and_unblockable_signals);
    RUN(test_pthread_mutex_owner_and_recursive_unlock);
    RUN(test_regex_handles_follow_address_space);
    return 0;
}
