#include <pthread.h>

#include "task_priv.h"
#include "host.h"

task_t *all_tasks_head;
static _Thread_local task_t *running_task;
static _Thread_local int scheduler_depth;
static int held_io_locks;
static task_fd_io_t *blocking_io;

task_t *task_current(void)
{
    return running_task;
}

void smp_tlb_flush_poll(void)
{
}

void lock_scheduler(void)
{
    scheduler_depth++;
}

void unlock_scheduler(void)
{
    assert(scheduler_depth > 0);
    if (--scheduler_depth == 0 && running_task &&
        running_task->state == TASK_BLOCKED)
        assert(held_io_locks == 0);
}

void mutex_lock(mutex_t *mutex)
{
    assert(!mutex->locked);
    mutex->locked = 1;
    held_io_locks++;
}

void mutex_unlock(mutex_t *mutex)
{
    assert(mutex->locked && held_io_locks > 0);
    mutex->locked = 0;
    held_io_locks--;
}

void waitq_add(wait_queue_t *queue, task_t *task)
{
    lock_scheduler();
    assert(!queue->head);
    queue->head = task;
    task->state = TASK_BLOCKED;
    unlock_scheduler();
}

void waitq_wake_all(wait_queue_t *queue)
{
    lock_scheduler();
    assert(queue->head && queue->head->state == TASK_BLOCKED);
    queue->head->state = TASK_READY;
    queue->head = NULL;
    unlock_scheduler();
}

void schedule(void)
{
    task_t *waiter = running_task;

    assert(waiter && waiter->state == TASK_BLOCKED && !held_io_locks && !scheduler_depth);
    running_task = blocking_io->owner;
    task_fd_io_end(blocking_io);
    running_task = waiter;
    assert(waiter->state == TASK_READY);
    waiter->state = TASK_RUNNING;
}

void task_remove_wait_locked(task_t *task)
{
    assert(task == running_task && scheduler_depth && !blocking_io->waiters.head);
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

static void test_file_io_wait_releases_locks_before_reschedule(void)
{
    task_t writer = {.state = TASK_RUNNING};
    task_t reader = {.state = TASK_RUNNING};
    vfs_node_t node = {.flags = VFS_FILE};
    task_fd_io_t write_io = {0};
    task_fd_io_t read_io = {0};

    running_task = &writer;
    task_fd_io_begin_node_access(&write_io, &node);
    assert(write_io.owner == &writer);
    blocking_io = &write_io;
    running_task = &reader;
    task_fd_io_begin_node_access(&read_io, &node);
    assert(read_io.owner == &reader && !write_io.owner);
    task_fd_io_end(&read_io);
    assert(!read_io.owner && !held_io_locks && !scheduler_depth);
    blocking_io = NULL;
    running_task = NULL;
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
    RUN(test_file_io_wait_releases_locks_before_reschedule);
    RUN(test_concurrent_descriptor_allocation);
    return 0;
}
