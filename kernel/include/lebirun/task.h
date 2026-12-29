#ifndef TASK_H
#define TASK_H

#include <lebirun/common.h>
#include <lebirun/registers.h>
#include <stdint.h>

struct vfs_node;
struct cpu_info;
struct pidfd_entry;

#define TASK_INIT_FDS 3
#define TASK_SIGCHLD_REAP 1
#define TASK_SIGCHLD_IGNORE 2
#define TASK_EXIT_PENDING (1ULL << 61)
#define TASK_EXIT_SIGNAL (1ULL << 59)
#define USER_DYNAMIC_BASE 0x00500000u
#define USER_DYNAMIC_LIMIT 0x3F800000u
#define USER_STACK_FLOOR USER_DYNAMIC_LIMIT
#define USER_STACK_TOP 0x40000000u
#define USER_HIGH_DYNAMIC_BASE 0x0000000100000000ULL
#define USER_HIGH_DYNAMIC_LIMIT 0x00007FFF00000000ULL

#define FD_TYPE_FILE   0
#define FD_TYPE_PIPE_R 1
#define FD_TYPE_PIPE_W 2
#define FD_TYPE_STDIN  3
#define FD_TYPE_STDOUT 4
#define FD_TYPE_STDERR 5
#define FD_TYPE_PIPE_RW 6
#define FD_TYPE_PTY_MASTER 7
#define FD_TYPE_PTY_SLAVE 8
#define FD_TYPE_SOCKET 9
#define FD_TYPE_EVENT  10
#define FD_TYPE_TIMER  11
#define FD_TYPE_EPOLL  12
#define FD_TYPE_SIGNAL 13
#define FD_TYPE_PIDFD  14
#define FD_TYPE_INOTIFY 15
#define FD_TYPE_PATH    16

#define FD_TYPE_IS_PTY(type) ((type) == FD_TYPE_PTY_MASTER || \
                              (type) == FD_TYPE_PTY_SLAVE)

#define FD_TYPE_IS_PIPE(type) ((type) == FD_TYPE_PIPE_R || \
                               (type) == FD_TYPE_PIPE_W || \
                               (type) == FD_TYPE_PIPE_RW)

typedef enum {
    TASK_READY = 0,
    TASK_RUNNING,
    TASK_BLOCKED,
    TASK_STOPPED,
    TASK_DEAD
} task_state_t;

typedef struct wait_queue {
    struct task* head;
} wait_queue_t;

typedef struct mutex {
    int locked;
    uint32_t depth;
    uint64_t owner;
    wait_queue_t waiters;
} mutex_t;

typedef struct {
    uint8_t in_use;
    uint8_t type;
    int ref_count;
    void *node;
    uint64_t offset;
    uint64_t flags;
    uint64_t identity;
    void *private_data;
} task_fd_t;

#define TASK_FD_POSITION_EOF (1ULL << 63)

typedef struct {
    struct vfs_node *node;
    uint64_t vaddr;
    uint64_t memsz;
    uint64_t filesz;
    uint64_t offset;
    uint64_t flags;
    uint32_t map_flags;
} task_file_map_t;

typedef struct task_file_map_list {
    task_file_map_t *maps;
    int count;
    int capacity;
} task_file_map_list_t;

#define TASK_VMA_PRIVATE   0x0001u
#define TASK_VMA_SHARED    0x0002u
#define TASK_VMA_ANONYMOUS 0x0004u
#define TASK_VMA_FILE      0x0008u
#define TASK_VMA_DEVICE    0x0010u
#define TASK_VMA_MAYWRITE  0x0020u
#define TASK_VMA_CLEAN     0x0040u
#define TASK_VMA_DONTFORK  0x0080u
#define TASK_VMA_WIPEONFORK 0x0100u
#define TASK_VMA_SHM       0x0200u
#define TASK_VMA_BRK       0x0400u
#define TASK_VMA_MMAP_FILE 0x1000u
#define TASK_VMA_SEQUENTIAL 0x2000u
#define TASK_VMA_RANDOM     0x4000u

typedef struct task_vm {
    int refs;
    int file_map_count;
    int file_map_capacity;
    uint16_t protnone;
    uint16_t mmap_node_bits;
    mutex_t lock;
    uint64_t user_brk;
    uint64_t user_brk_start;
    uint64_t mmap_next_addr;
    uint64_t user_pages_count;
    task_file_map_t *file_maps;
} task_vm_t;

#define TASK_KERNEL_STAGE_NONE       0
#define TASK_KERNEL_STAGE_PTY_READ   1
#define TASK_KERNEL_STAGE_PTY_WRITE  2
#define TASK_KERNEL_STAGE_FORK       3
#define TASK_KERNEL_STAGE_FILE_FAULT 5
#define TASK_KERNEL_STAGE_MUTEX      6

typedef struct {
    uint64_t utime;
    uint64_t stime;
    uint64_t maxrss;
    uint64_t minflt;
    uint64_t majflt;
    uint64_t nvcsw;
    uint64_t nivcsw;
} task_usage_t;

typedef struct task {
    uint64_t id;
    pid_t pid;
    task_state_t state;
    struct task *next;
    struct task *rq_prev;
    struct task *all_next;
    struct task *all_prev;
    struct task *sleep_next;
    int in_sleep_queue;
    int in_wait_queue;
    struct task *wait_next;
    wait_queue_t *waiting_queue;
    struct task *join_target;
    wait_queue_t join_waiters;
    int join_refs;
    int refs;
    uint64_t exit_code;
    registers_t regs;
    uint8_t *fpu_state;
    uint64_t cr3;
    int time_slice;
    int base_time_slice;
    int8_t nice_value;
    uint8_t sched_policy;
    uint8_t sched_priority;
    bool sighand_private;
    uint64_t stack_size;
    uint8_t *kernel_stack_base;
    uint64_t kernel_stack_size;
    uint64_t wake_deadline_ns;
    bool is_user;
    bool shares_address_space;
    uint8_t zero_reclaim_cursor[6];
    task_vm_t *vm;
    registers_t *syscall_frame;
    uint64_t pml4_phys;
    int console_id;
    int running_cpu;
    uint64_t tls_base;
    uint64_t tls_limit;
    char *cwd;
    char *root;
    char **envp;
    int envc;
    uint32_t zero_reclaim_area;
    task_fd_t *fds;
    int fds_capacity;
    int fd_epoch_tracking;

    uint64_t uid;
    uint64_t gid;
    uint64_t euid;
    uint64_t egid;
    uint64_t suid;
    uint64_t sgid;
    uint64_t fsuid;
    uint64_t fsgid;
    uint64_t creation_mask;
    uint64_t *groups;
    int ngroups;

    pid_t pgid;
    pid_t sid;
    pid_t ppid;
    int waiting_for_any_child;
    uint8_t job_stop_signal;
    uint8_t job_event;
    uint8_t thread;
    uint8_t vfork_pending;
    uint8_t clone_exit_signal;
    uint8_t sigchld_reap;
    unsigned int live_threads;
    pid_t creator_tid;
    pid_t exec_owner;

    void *signal_data;
    void *creds_data;

    int *clear_child_tid;
    void *robust_list;
    size_t robust_list_len;
    uint32_t futex_bitset;
    uint64_t futex_realtime_deadline;
    char name[16];
    struct pidfd_entry *pidfd_head;

    uint64_t start_tick;
    uint64_t utime;
    uint64_t stime;
    uint64_t child_utime;
    uint64_t child_stime;
    uint64_t maxrss_kb;
    uint64_t child_maxrss_kb;
    uint64_t voluntary_context_switches;
    uint64_t involuntary_context_switches;
    uint64_t minor_faults;
    uint64_t major_faults;
    uint64_t read_characters;
    uint64_t written_characters;
    uint64_t read_calls;
    uint64_t write_calls;
    uint64_t file_read_bytes;
    uint64_t file_write_bytes;

    uint8_t vring_minor;
    bool is_kernel_task;
    uint8_t kernel_stage;
    uint8_t kernel_cpu_pinned;

    int exec_completed;
    int waited;
    int resources_released;

    uint64_t exec_old_pml4;
    uint64_t exec_old_pages_count;
    struct vfs_node *vfs_lookup_node;

    task_usage_t *exited_threads_usage;
    void *timer_data;
    void *limits_data;
    uint64_t alarm_tick;
    uint64_t affinity64;
    uint64_t *affinity_dyn;
    int affinity_nwords;
    int pi_boost;
    uint64_t vruntime;
    int preferred_cpu;
    int last_cpu;
    uint64_t ns_id;
    uint64_t fd_reader_epoch;
    struct vfs_mnt_ns *mnt_ns;
    void *task_ext;
} task_t;

typedef struct task_ext {
    uint64_t dl_runtime;
    uint64_t dl_period;
    uint64_t dl_deadline;
    uint64_t dl_next_replenish;
    uint64_t cgroup_mem_kb;
    uint64_t cgroup_anon_kb;
    void *seccomp_filter;
    void *posix_timers;
    void *ofd_locks;
    void *mq_data;
    void *ipc_data;
} task_ext_t;

task_ext_t *task_ext_get(task_t *task, int create);

typedef struct {
    uint64_t task_count;
    uint64_t task_struct_bytes;
    uint64_t task_fpu_bytes;
    uint64_t task_fd_bytes;
    uint64_t task_page_array_bytes;
    uint64_t task_file_map_bytes;
    uint64_t active_user_pages;
    uint64_t active_heap_pages;
    uint64_t active_mmap_pages;
    uint64_t active_file_pages;
    uint64_t active_stack_pages;
    uint64_t active_pd_pages;
    uint64_t active_user_pt_pages;
    uint64_t current_user_pages;
    uint64_t current_heap_pages;
    uint64_t current_mmap_pages;
    uint64_t current_file_pages;
    uint64_t current_stack_pages;
    uint64_t current_pd_pages;
    uint64_t current_user_pt_pages;
    uint64_t dead_user_pages;
    uint64_t dead_heap_pages;
    uint64_t dead_mmap_pages;
    uint64_t dead_file_pages;
    uint64_t dead_stack_pages;
    uint64_t dead_pd_pages;
    uint64_t dead_user_pt_pages;
    uint64_t dead_exec_old_pages;
    uint64_t exec_cleanup_entries;
    uint64_t exec_cleanup_user_pages;
} task_mem_stats_t;

task_t *task_current(void);
void task_set_current(task_t *task);
void fpu_cpu_init(void);
void task_fpu_legacy_updated(task_t *task);
uint32_t task_fpu_frame_size(task_t *task);
const void *task_fpu_signal_save(task_t *task);
void task_fpu_signal_reset(task_t *task);
int task_fpu_signal_restore(task_t *task, const uint8_t *src);
void task_prepare_cpu_idle(struct cpu_info *cpu);
#define current_task task_current()
extern task_t* all_tasks_head;

pid_t getpid(void);
task_t* task_find(pid_t pid);
task_t* task_find_retain(pid_t pid);
void task_release_ref(task_t *t);
int task_find_from_irq(pid_t pid, task_t **result);
task_t* task_find_by_pml4(uint64_t pml4_phys);

#define TASK_WNOHANG 1
#define TASK_WSTOPPED 2
#define TASK_WEXITED 4
#define TASK_WCONTINUED 8
#define TASK_WTRACE 16
#define TASK_WNOWAIT 0x1000000
#define TASK_WNOTHREAD 0x20000000u
#define TASK_WALL 0x40000000u
#define TASK_WCLONE 0x80000000u

typedef struct {
    uint64_t status;
    uint64_t uid;
    uint64_t utime;
    uint64_t stime;
    uint64_t maxrss;
    uint64_t minflt;
    uint64_t majflt;
    uint64_t nvcsw;
    uint64_t nivcsw;
} task_wait_result_t;

int task_process_exited(task_t *task);
int task_exec_promote_locked(task_t *task, task_t *leader);
int pidfd_transfer_exec(task_t *task, task_t *leader);
void signal_rebind_exec(task_t *task, pid_t old_tid);
int task_get_usage(pid_t pid, int thread, int children, task_usage_t *usage);
void signal_notify_child(task_t *parent, task_t *child);
void signal_notify_timer(task_t *task, int signum, int id, uint64_t value,
                         int overrun);
void task_timer_signal_delivered(int id, int overrun);
void task_timers_realtime_changed(void);
int task_wait_child(pid_t pid, pid_t pgid, int options,
                    int (*report)(pid_t, const task_wait_result_t *, void *),
                    void *context);
void task_job_stop(int sig);
int task_job_continue(task_t *task);
int task_pgrp_orphaned(pid_t pgid);

void init_tasks(void);
task_t* create_task(void (*entry)(void), task_state_t initial_state, bool user_mode);
task_t* create_task_with_cr3(void (*entry)(void), task_state_t initial_state, bool user_mode, uint64_t cr3);
task_t* create_kernel_task(void (*entry)(void), task_state_t initial_state);
void schedule(void);
registers_t* schedule_from_irq(registers_t* regs);
extern void save_context(void);
void lock_scheduler(void);
void unlock_scheduler(void);
void add_task_to_runqueue(task_t* new_task);

void yield(void);
void task_yield_cpu(void);
void block_current(void);
void wake_task(task_t* task);
void task_kill(task_t* task, uint64_t exit_code);
void sleep_ticks(uint64_t ticks);
int task_sleep_until(uint64_t deadline_ns);
void wake_sleeping_tasks(void);
int wake_sleeping_tasks_from_irq(void);
void reap_dead_tasks(void);
void reap_request(void);
void exec_drain_request(void);
void task_deferred_work(void);
void task_exit(uint64_t exit_code);
void task_exit_group(uint64_t exit_code);
void task_exit_deferred(uint64_t exit_code);
void sleep_ms(uint64_t ms);

void waitq_init(wait_queue_t* q);
void waitq_add(wait_queue_t* q, task_t* t);
task_t* waitq_pop(wait_queue_t* q);
void waitq_wake_all(wait_queue_t* q);
void waitq_wake_one(wait_queue_t* q);
void waitq_wait(wait_queue_t* q);
void waitq_remove(wait_queue_t* q, task_t* t);
int waitq_wait_cond(wait_queue_t *q, int (*cond)(void *), void *arg,
                    uint64_t deadline_ns);
uint64_t descriptor_ready_generation(void);
void descriptor_ready_notify(void);
void descriptor_ready_notify_key(uint64_t key);
void descriptor_ready_notify_irq(void);
int descriptor_ready_wait(uint64_t generation, uint64_t timeout_ticks);
int descriptor_ready_wait_borrowed_keys(uint64_t generation, uint64_t timeout_ticks,
                                        const uint64_t *keys, int count);
int descriptor_ready_wait_key(uint64_t generation, uint64_t timeout_ticks,
                              uint64_t key);
int descriptor_ready_wait_owned_keys(uint64_t generation, uint64_t timeout_ticks,
                                const uint64_t *keys, int count);
int epoll_has_inherited_instances(void);
int task_fd_lookup_identity(uint64_t identity, pid_t owner, int fd,
                            task_fd_t *entry);
int event_descriptor_is_entry(const task_fd_t *entry);
void event_descriptor_retain(const task_fd_t *entry, int cross_table);
void event_descriptor_release(const task_fd_t *entry);
int event_descriptor_status(const task_fd_t *entry, int *flags);
int event_descriptor_poll(int fd);
int event_descriptor_poll_deadline(int fd, uint64_t *deadline);
uint64_t event_descriptor_wait_timeout(uint64_t timeout_ticks,
                                       uint64_t timer_deadline);

void task_free_user_memory(task_t* t);
void task_vm_lock(task_t *t);
uint64_t shm_mapping_count(task_vm_t *vm, uint64_t address);
int task_vm_trylock(task_t *t);
void task_vm_unlock(task_t *t);
void task_file_map_list_init(task_file_map_list_t *list);
int task_file_map_list_add(task_file_map_list_t *list, struct vfs_node *node,
                           uint64_t vaddr, uint64_t memsz, uint64_t filesz,
                           uint64_t offset, uint64_t flags);
void task_file_map_list_release(task_file_map_list_t *list);
void task_file_map_list_adopt(task_t *task, task_file_map_list_t *list);
int task_add_vm_area(task_t *task, struct vfs_node *node, uint64_t vaddr,
                     uint64_t size, uint64_t file_size, uint64_t offset,
                     uint64_t flags, uint32_t map_flags);
int task_unmap_vm_areas(task_t *task, uint64_t vaddr, uint64_t size);
int task_isolate_vm_area(task_t *task, uint64_t address, uint64_t size);
int task_reserve_vm_areas(task_t *task, int additional);
int task_advise_vm_areas(task_t *task, uint64_t vaddr, uint64_t size,
                         uint32_t set, uint32_t clear);
int task_protect_vm_areas(task_t *task, uint64_t vaddr, uint64_t size,
                          uint64_t flags);
int task_sync_file_mapping(task_t *task, task_file_map_t *area, uint64_t start,
                           uint64_t finish, uint8_t **buffer);
void task_release_user_range(task_t *task, uint64_t base, uint64_t end);
void task_invalidate_file_mappings(struct vfs_node *node, uint64_t size);
int task_file_mapping_past_eof(task_t *task, uint64_t fault_addr);
int task_handle_file_page_fault(task_t *task, uint64_t fault_addr);
int task_handle_file_write_fault(task_t *task, uint64_t fault_addr);
int task_handle_anon_page_fault(task_t *task, uint64_t fault_addr,
                                int write_fault);
int task_map_stack_fault(task_t *task, uint64_t fault_addr,
                         uint64_t fault_page);
int task_user_fault_from_interrupt(task_t *task, uint64_t fault_addr,
                                   uint64_t saved_rflags, int write,
                                   int present);
uint64_t task_reclaim_blocked_file_exec(uint64_t max_pages);
uint64_t task_reclaim_current_file_exec(uint64_t max_pages);
int task_track_user_page(task_t *task, uint64_t physical);
void task_untrack_user_page(task_t *task, uint64_t physical);
void task_memory_pressure_request(void);
void task_memory_pressure_reclaim_now(void);
void task_get_memory_stats(task_mem_stats_t *stats);
void task_get_memory_stats_for_pml4(task_mem_stats_t *stats, uint64_t current_pml4);
void task_get_cached_stats(int *proc_count, int *unused1, int *unused2,
                           pid_t *unused3);
uint64_t task_user_memory_bytes(task_t *task);
int task_memory_allows(task_t *task, uint64_t additional_bytes);
int task_memory_total_allows(task_t *task, uint64_t total_bytes);
int task_data_allows(task_t *task, uint64_t new_brk);
int task_stack_allows(task_t *task, uint64_t additional_bytes);
unsigned long task_rlimit_get(task_t *task, int resource, int maximum);
int task_rlimit_copy(task_t *dest, task_t *src);
void task_rlimit_free(task_t *task);
int task_get_nice(task_t *task);
pid_t task_last_id(void);
void task_get_load_stats(uint64_t averages[3], int *running, int *total);
extern uint64_t task_processes_created;
int task_set_nice(task_t *task, int nice_value);
int task_set_scheduler(task_t *task, int policy, int priority);
int task_get_scheduler(task_t *task, int *priority);
uint64_t signal_pending_mask(task_t *task);
uint64_t signal_pending_sequence(task_t *task);
uint64_t signal_blocked_mask(task_t *task);
int signal_set_blocked_mask(task_t *task, uint64_t mask);
void signal_finish_wait_mask(uint64_t mask, int result);
uint32_t signal_queue_count(task_t *task);
int signal_take_pending_info(task_t *task, uint64_t mask, uint8_t info[128]);
uint64_t task_futex_key(task_t *task, const int *uaddr, int private_futex);
int task_futex_wait(uint64_t key, const int *uaddr, int expected,
                    uint64_t timeout_ticks, uint32_t bitset);
int task_futex_wait_absolute(uint64_t key, const int *uaddr, int expected,
                             uint64_t deadline, uint32_t bitset, int realtime);
void task_futex_realtime_changed(void);
int task_futex_wake(uint64_t key, int count);
int task_futex_wake_bitset(uint64_t key, int count, uint32_t bitset);
int task_futex_wake_in(task_t *task, const int *uaddr, int count);
int task_futex_requeue(uint64_t old_key, uint64_t new_key, int wake_count,
                       int requeue_count, const int *cmp_uaddr, int expected);

void set_syscall_frame(registers_t *frame);
void task_cpu_tick_stop(void);
int task_cpu_has_work(int cpu_id);
bool task_schedule_from_idle(void);
uint64_t task_next_wake_ns(void);
void clear_syscall_frame(void);

void task_init_fds(task_t *task);
int task_fd_alloc(task_t *task, int start);
int task_fd_reserve(task_t *task);
void task_fd_install_file(task_t *task, int fd, void *node, uint64_t flags,
                          uint64_t offset);
int task_fd_unshare(task_t *task);
int task_fd_lock(task_t *task);
void task_fd_unlock(int locked);
int task_fd_ensure_capacity(task_t *task, int min_fd);
void task_fd_reclaim_unused(task_t *task);
void task_fd_free(task_t *task, int fd);
task_fd_t *task_fd_get(task_t *task, int fd);
int task_fd_lock_foreign(task_t *task);
typedef struct task_fd_io task_fd_io_t;

typedef struct task_fd_io_link {
    uint64_t identity;
    task_fd_io_t *io;
    struct task_fd_io_link *next;
    struct task_fd_io_link **prev;
} task_fd_io_link_t;

struct task_fd_io {
    task_t *owner;
    wait_queue_t waiters;
    uint64_t start;
    uint64_t end;
    task_fd_io_link_t links[2];
};

void task_fd_io_begin(task_fd_io_t *io, task_fd_t *first, task_fd_t *second);
void task_fd_io_begin_node(task_fd_io_t *io, struct vfs_node *node);
void task_fd_io_begin_node_access(task_fd_io_t *io, struct vfs_node *node);
void task_fd_io_begin_node_range(task_fd_io_t *io, struct vfs_node *node,
                                 uint64_t start, uint64_t end);
void task_fd_io_end(task_fd_io_t *io);

uint64_t task_fd_status_flags(task_fd_t *fd);
void task_fd_set_status_flags(task_fd_t *fd, uint64_t flags);
int task_fd_position_share(task_fd_t *source, task_fd_t *copy);
int task_fd_position_release(task_fd_t *fd);
void file_flock_release(uint64_t identity, struct vfs_node *node);
uint64_t task_fd_position_get(task_fd_t *fd);
void task_fd_position_set(task_fd_t *fd, uint64_t value);
void task_fd_position_add(task_fd_t *fd, uint64_t value);
int task_fd_position_is_eof(task_fd_t *fd);
void task_fd_position_mark_eof(task_fd_t *fd);
void task_fd_close_all(task_t *task);
void task_fd_close_cloexec(task_t *task);
struct task_cwd_move;
char *task_cwd_path(const task_t *task, const char *suffix);
int task_prepare_cwd_move(const char *from, const char *to,
                          struct task_cwd_move **moves);
void task_finish_cwd_move(struct task_cwd_move *moves, int moved);
int task_set_cwd(task_t *task, const char *cwd);
int task_copy_cwd(task_t *task, const task_t *source);
int task_set_root(task_t *task, const char *root);

#define TASK_FORK_SHARE_FILES 4
#define TASK_FORK_THREAD 8
#define TASK_FORK_VFORK 16
#define TASK_FORK_CHILD_SETTID 32
#define TASK_FORK_CHILD_CLEARTID 64

pid_t task_fork(registers_t *parent_regs, int options,
                uint64_t child_stack, uint64_t tls_base,
                int *parent_tid, int *child_tid, int exit_signal);
int task_exec(const uint8_t *bin_start, uint64_t bin_size, registers_t *regs);
int task_exec_with_args(const uint8_t *bin_start, uint64_t bin_size, registers_t *regs,
                        int argc, char **argv, int envc, char **envp);
int task_exec_node_with_args(struct vfs_node *node, registers_t *regs,
                             int argc, char **argv, int envc, char **envp);
int task_exec_node_with_owned_args(struct vfs_node *node, registers_t *regs,
                                   int argc, char **argv,
                                   int envc, char **envp);
pid_t task_create_thread_with_arg(void *(*entry)(void *), void *arg);

bool task_is_kernel_pid(int32_t pid);
void task_set_vring(task_t *task, uint8_t vring_minor);

int deliver_signal_to_task(task_t *target, int sig);
int deliver_signal_to_pgrp(pid_t pgid, int sig);
void signal_deliver_pending(registers_t *regs);
void signal_deliver_syscall(registers_t *regs, uint64_t number, int restartable);
void signals_init_task(struct task *task);
int signals_copy_task(task_t *child, task_t *parent);
int task_has_pending_signals(void);
void task_free_signal_data(task_t *task);

void exec_cleanup_defer(task_t *task);
void exec_cleanup_drain(void);
void task_reclaim_exited_now(void);
int task_set_cpu_affinity(task_t *task, uint32_t mask);
uint64_t task_get_cpu_affinity64(task_t *task);
int task_set_cpu_affinity64(task_t *task, uint64_t mask);
uint32_t task_get_cpu_affinity(task_t *task);
int task_set_cpu_affinity_mask(task_t *task, const uint64_t *words, int nwords);
int task_get_cpu_affinity_mask(task_t *task, uint64_t *words, int nwords);
int task_oom_kill_one(void);

#endif
