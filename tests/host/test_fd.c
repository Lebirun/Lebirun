#include <pthread.h>

#include "task_priv.h"
#include "host.h"

task_t *all_tasks_head;

task_t *task_current(void)
{
    return NULL;
}

void smp_tlb_flush_poll(void)
{
}

void lock_scheduler(void)
{
}

void unlock_scheduler(void)
{
}

int task_ptr_valid(task_t *task)
{
    return task != NULL;
}

unsigned long task_rlimit_get(task_t *task, int resource, int which)
{
    assert(task && resource == 7 && which == 0);
    return 96;
}

static void test_descriptor_growth_and_reclaim(void)
{
    task_t task = {0};
    int fd;
    uint64_t identity;

    task_init_fds(&task);
    assert(task_fd_get(&task, 0)->type == FD_TYPE_STDIN);
    assert(task_fd_get(&task, 1)->type == FD_TYPE_STDOUT);
    assert(task_fd_get(&task, 2)->type == FD_TYPE_STDERR);
    fd = task_fd_alloc(&task, 50);
    assert(fd == 50 && task.fds_capacity > 50);
    identity = task_fd_get(&task, fd)->identity;
    assert(task_fd_get(&task, fd)->ref_count == 1);
    assert(task_fd_alloc(&task, 96) == -1);
    task_fd_free(&task, fd);
    assert(task.fds_capacity == TASK_INIT_FDS && task_fd_get(&task, fd) == NULL);
    assert(task_fd_alloc(&task, fd) == fd);
    assert(task_fd_get(&task, fd)->identity != identity);
    task_fd_free_table(&task);
    assert(!task.fds && !task.fds_capacity);
}

static void test_shared_table_growth(void)
{
    task_t parent = {0};
    task_t child = {0};
    int fd;

    parent.all_next = &child;
    all_tasks_head = &parent;
    task_init_fds(&parent);
    task_fd_share(&child, &parent);
    assert(child.fds == parent.fds);
    task_fd_read_enter(&child);
    fd = task_fd_alloc(&parent, 20);
    assert(fd == 20 && child.fds == parent.fds);
    assert(task_fd_get(&child, fd) == task_fd_get(&parent, fd));
    task_fd_read_leave(&child);
    task_fd_detach(&child);
    assert(child.fds == NULL && task_fd_get(&parent, fd) != NULL);
    task_fd_free_table(&parent);
    all_tasks_head = NULL;
}

static void test_shared_offsets_and_status(void)
{
    task_fd_t source = {.type = FD_TYPE_FILE, .ref_count = 1, .offset = 7};
    task_fd_t copy = {.type = FD_TYPE_FILE, .ref_count = 1};

    assert(task_fd_position_share(&source, &copy) == 0);
    assert(task_fd_position_get(&copy) == 7);
    task_fd_position_add(&copy, 5);
    assert(task_fd_position_get(&source) == 12);
    task_fd_position_mark_eof(&source);
    assert(task_fd_position_is_eof(&copy) && task_fd_position_get(&copy) == 12);
    task_fd_set_status_flags(&copy, VFS_O_APPEND | VFS_O_NONBLOCK);
    assert(task_fd_status_flags(&source) == (VFS_O_APPEND | VFS_O_NONBLOCK));
    assert(task_fd_position_release(&source) == 0);
    assert(task_fd_position_release(&copy) == 1);
}

enum { WORKERS = 2, DESCRIPTORS_PER_WORKER = 32 };

struct allocation_worker {
    task_t *task;
    pthread_barrier_t *start;
    int descriptors[DESCRIPTORS_PER_WORKER];
};

static void *allocate_descriptors(void *arg)
{
    struct allocation_worker *worker = arg;
    int barrier_result;
    int i;

    barrier_result = pthread_barrier_wait(worker->start);
    assert(barrier_result == 0 || barrier_result == PTHREAD_BARRIER_SERIAL_THREAD);
    for (i = 0; i < DESCRIPTORS_PER_WORKER; i++) {
        worker->descriptors[i] = task_fd_alloc(worker->task, TASK_INIT_FDS);
        assert(worker->descriptors[i] >= TASK_INIT_FDS);
    }
    return NULL;
}

static void test_concurrent_descriptor_allocation(void)
{
    task_t task = {0};
    struct allocation_worker workers[WORKERS];
    pthread_t threads[WORKERS];
    pthread_barrier_t start;
    int seen[WORKERS * DESCRIPTORS_PER_WORKER] = {0};
    int i;
    int j;
    int fd;

    task_init_fds(&task);
    assert(task_fd_ensure_capacity(&task, TASK_INIT_FDS + WORKERS * DESCRIPTORS_PER_WORKER - 1) == 0);
    assert(pthread_barrier_init(&start, NULL, WORKERS) == 0);
    for (i = 0; i < WORKERS; i++) {
        workers[i].task = &task;
        workers[i].start = &start;
        assert(pthread_create(&threads[i], NULL, allocate_descriptors, &workers[i]) == 0);
    }
    for (i = 0; i < WORKERS; i++) {
        assert(pthread_join(threads[i], NULL) == 0);
        for (j = 0; j < DESCRIPTORS_PER_WORKER; j++) {
            fd = workers[i].descriptors[j];
            assert(fd < TASK_INIT_FDS + WORKERS * DESCRIPTORS_PER_WORKER);
            assert(!seen[fd - TASK_INIT_FDS]);
            seen[fd - TASK_INIT_FDS] = 1;
            assert(task_fd_get(&task, fd) != NULL);
        }
    }
    assert(pthread_barrier_destroy(&start) == 0);
    task_fd_free_table(&task);
}

int main(void)
{
    RUN(test_descriptor_growth_and_reclaim);
    RUN(test_shared_table_growth);
    RUN(test_shared_offsets_and_status);
    RUN(test_concurrent_descriptor_allocation);
    return 0;
}
