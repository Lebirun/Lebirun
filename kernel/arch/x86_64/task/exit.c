#include "task_priv.h"

task_t* dead_queue_head = NULL;

static void task_wake_parent_waiter_locked(task_t *task) {
    task_t *parent;

    if (!task || task->ppid <= 0) return;
    parent = all_tasks_head;
    while (parent) {
        if (!task_ptr_valid(parent)) break;
        if ((parent->thread ? parent->ppid : parent->pid) == task->ppid &&
            parent->waiting_for_any_child && parent->state == TASK_BLOCKED)
            task_mark_ready_locked(parent);
        parent = parent->all_next;
    }
}

static void task_usage_add(task_usage_t *usage, task_t *task) {
    usage->utime += task->utime;
    usage->stime += task->stime;
    if (task->maxrss_kb > usage->maxrss) usage->maxrss = task->maxrss_kb;
    usage->minflt += task->minor_faults;
    usage->majflt += task->major_faults;
    usage->nvcsw += task->voluntary_context_switches;
    usage->nivcsw += task->involuntary_context_switches;
}

int task_get_usage(pid_t pid, int thread, int children, task_usage_t *usage) {
    task_t *leader;
    task_t *task;

    memset(usage, 0, sizeof(*usage));
    lock_scheduler();
    leader = pid ? task_find(pid) : thread ? current_task : task_find(getpid());
    if (!leader || (!thread && leader->thread) ||
        (pid && task_process_exited(leader))) {
        unlock_scheduler();
        return -1;
    }
    if (children) {
        usage->utime = leader->child_utime;
        usage->stime = leader->child_stime;
        usage->maxrss = leader->child_maxrss_kb;
    } else {
        if (!thread && leader->exited_threads_usage)
            *usage = *leader->exited_threads_usage;
        task_usage_add(usage, leader);
        if (!thread && leader->live_threads) {
            for (task = all_tasks_head; task && task_ptr_valid(task); task = task->all_next) {
                if (task->thread && task->ppid == leader->pid && task->state != TASK_DEAD)
                    task_usage_add(usage, task);
            }
        }
    }
    unlock_scheduler();
    return 0;
}

int task_process_exited(task_t *task) {
    return task->state == TASK_DEAD &&
           !__atomic_load_n(&task->live_threads, __ATOMIC_ACQUIRE);
}

static task_t *task_finish_process_locked(task_t *task) {
    task_t *parent;

    if (!task_process_exited(task)) return NULL;
    parent = task_find(task->ppid);
    if (parent) {
        if ((!task->clone_exit_signal || task->clone_exit_signal == TASK_SIGCHLD) &&
            __atomic_load_n(&parent->sigchld_reap, __ATOMIC_ACQUIRE))
            task->waited = 1;
    }
    task_wake_parent_waiter_locked(task);
    task->refs++;
    return task;
}

static task_t *task_finish_death_locked(task_t *task) {
    task_t *thread;

    task_debug_exit(task);
    task->vfork_pending = 0;
    waitq_wake_all(&task->join_waiters);
    if (task->thread) {
        task->waited = 1;
        thread = task;
        task = task_find(thread->ppid);
        if (!task) return NULL;
        if (task->exited_threads_usage)
            task_usage_add(task->exited_threads_usage, thread);
        __atomic_sub_fetch(&task->live_threads, 1, __ATOMIC_RELEASE);
        if (task->exec_owner) waitq_wake_all(&task->join_waiters);
    }
    return task_finish_process_locked(task);
}

static void task_notify_death(task_t *task) {
    task_t *parent;

    if (!task) return;
    parent = task_find_retain(task->ppid);
    if (parent) {
        if (task->clone_exit_signal != UINT8_MAX)
            signal_notify_child(parent, task);
        task_release_ref(parent);
    }
    task_release_ref(task);
}

static void task_clear_tid(task_t *task) {
    int *address;
    int value;

    address = task->clear_child_tid;
    if (!address) return;
    task->clear_child_tid = NULL;
    value = 0;
    if (copy_to_user(address, &value, sizeof(value)) == 0)
        task_futex_wake_in(task, address, 1);
}

int task_exec_promote_locked(task_t *task, task_t *leader) {
    task_t *child;
    pid_t old_tid;
    void *timer_data;

    if ((__atomic_load_n(&task->exit_code, __ATOMIC_ACQUIRE) & TASK_EXIT_PENDING) ||
        leader->exec_owner != task->pid) return -KERR_EINTR;
    old_tid = task->pid;
    task->pid = leader->pid;
    task->ppid = leader->ppid;
    task->creator_tid = leader->creator_tid;
    task->clone_exit_signal = leader->clone_exit_signal;
    task->pgid = leader->pgid;
    task->sid = leader->sid;
    task->start_tick = leader->start_tick;
    task->child_utime = leader->child_utime;
    task->child_stime = leader->child_stime;
    task->child_maxrss_kb = leader->child_maxrss_kb;
    timer_data = task->timer_data;
    task->timer_data = leader->timer_data;
    leader->timer_data = timer_data;
    task->alarm_tick = leader->alarm_tick;
    leader->alarm_tick = 0;
    task->exited_threads_usage = leader->exited_threads_usage;
    leader->exited_threads_usage = NULL;
    if (task->exited_threads_usage)
        task_usage_add(task->exited_threads_usage, leader);
    task->thread = 0;
    task->live_threads = 0;
    leader->pid = old_tid;
    leader->ppid = task->pid;
    leader->thread = 1;
    leader->waited = 1;
    leader->live_threads = 0;
    leader->exec_owner = 0;
    signal_rebind_exec(task, old_tid);
    for (child = all_tasks_head; child && task_ptr_valid(child); child = child->all_next) {
        if (!child->thread && child->ppid == task->pid)
            child->creator_tid = task->pid;
    }
    return 0;
}

int task_exec_thread_group(task_t *task) {
    task_t *leader;
    task_t *peer;
    int siblings;
    int result;
    pid_t process;
    pid_t old_tid;

    lock_scheduler();
    leader = task->thread ? task_find(task->ppid) : task;
    if (!leader || leader->exec_owner ||
        (__atomic_load_n(&task->exit_code, __ATOMIC_ACQUIRE) & TASK_EXIT_PENDING)) {
        unlock_scheduler();
        return -KERR_EINTR;
    }
    if (leader == task && !leader->live_threads) {
        unlock_scheduler();
        return 0;
    }
    leader->exec_owner = task->pid;
    leader->refs++;
    process = leader->pid;
    for (peer = all_tasks_head; peer && task_ptr_valid(peer); peer = peer->all_next) {
        if (peer == task || peer->state == TASK_DEAD ||
            (peer->thread ? peer->ppid : peer->pid) != process) continue;
        if (!(__atomic_load_n(&peer->exit_code, __ATOMIC_ACQUIRE) & TASK_EXIT_PENDING))
            __atomic_store_n(&peer->exit_code, TASK_EXIT_PENDING, __ATOMIC_RELEASE);
        if (peer->state == TASK_BLOCKED || peer->state == TASK_STOPPED) {
            task_remove_wait_locked(peer);
            sleepq_remove(peer);
            peer->state = TASK_BLOCKED;
            task_mark_ready_locked(peer);
        }
    }
    siblings = task->thread ? 1 : 0;
    while ((leader->live_threads > (unsigned int)siblings ||
            (task != leader && leader->state != TASK_DEAD)) &&
           !(__atomic_load_n(&task->exit_code, __ATOMIC_ACQUIRE) & TASK_EXIT_PENDING)) {
        waitq_add(&leader->join_waiters, task);
        unlock_scheduler();
        schedule();
        lock_scheduler();
    }
    waitq_remove(&leader->join_waiters, task);
    while (task != leader && task_is_current_on_any_cpu(leader) &&
           !(__atomic_load_n(&task->exit_code, __ATOMIC_ACQUIRE) & TASK_EXIT_PENDING)) {
        unlock_scheduler();
        schedule();
        lock_scheduler();
    }
    result = (__atomic_load_n(&task->exit_code, __ATOMIC_ACQUIRE) & TASK_EXIT_PENDING) ?
             -KERR_EINTR : 0;
    unlock_scheduler();
    if (!result && task != leader) {
        old_tid = task->pid;
        task_clear_tid(task);
        syscall_robust_list_exit(task);
        result = pidfd_transfer_exec(task, leader);
        if (!result) epoll_adopt_exec_pid(old_tid, task->pid);
    }
    lock_scheduler();
    leader->exec_owner = 0;
    leader->refs--;
    unlock_scheduler();
    if (task != leader) reap_request();
    return result;
}

void task_job_stop(int sig) {
    if (!current_task) return;
    lock_scheduler();
    current_task->job_stop_signal = (uint8_t)sig;
    current_task->job_event = 1;
    current_task->state = TASK_STOPPED;
    waitq_wake_all(&current_task->join_waiters);
    task_wake_parent_waiter_locked(current_task);
    unlock_scheduler();
}

int task_job_continue(task_t *task) {
    int stopped;

    if (!task) return 0;
    lock_scheduler();
    stopped = task->job_stop_signal != 0;
    if (stopped) {
        task->job_stop_signal = 0;
        task->job_event = 2;
        if (task->state == TASK_STOPPED) {
            task->state = TASK_BLOCKED;
            task_mark_ready_locked(task);
        }
        waitq_wake_all(&task->join_waiters);
        task_wake_parent_waiter_locked(task);
    }
    unlock_scheduler();
    return stopped;
}

int task_pgrp_orphaned(pid_t pgid) {
    task_t *t;
    task_t *p;
    int orphaned;

    orphaned = 1;
    lock_scheduler();
    for (t = all_tasks_head; t && task_ptr_valid(t) && orphaned;
         t = t->all_next) {
        if (t->pgid != pgid || t->state == TASK_DEAD) continue;
        for (p = all_tasks_head; p && task_ptr_valid(p); p = p->all_next) {
            if (p->pid != t->ppid) continue;
            if (p->state != TASK_DEAD && p->pgid != pgid && p->sid == t->sid)
                orphaned = 0;
            break;
        }
    }
    unlock_scheduler();
    return orphaned;
}

int task_wait_child(pid_t pid, pid_t pgid, int options,
                    int (*report)(pid_t, const task_wait_result_t *, void *),
                    void *context) {
    task_t *child;
    task_t *wait_target;
    pid_t found;
    uint64_t status;
    int consume;
    int signal;
    pid_t parent_pid;
    int clone_child;
    int exited;
    int error;
    task_wait_result_t result;
    task_usage_t usage;

    if (!current_task) return -KERR_ECHILD;
    parent_pid = getpid();
    consume = !(options & TASK_WNOWAIT);
    for (;;) {
        lock_scheduler();
        found = 0;
        wait_target = NULL;
        for (child = all_tasks_head; child && task_ptr_valid(child);
             child = child->all_next) {
            if (child->ppid != parent_pid || child->thread ||
                ((options & TASK_WNOTHREAD) &&
                 (child->creator_tid ? child->creator_tid : child->ppid) !=
                    current_task->pid) ||
                (pid > 0 && child->pid != pid) ||
                (pgid > 0 && child->pgid != pgid) ||
                (task_process_exited(child) && child->waited))
                continue;
            clone_child = child->clone_exit_signal &&
                          child->clone_exit_signal != TASK_SIGCHLD;
            if (!(options & TASK_WALL) && !task_is_traced(child) &&
                clone_child != !!(options & TASK_WCLONE))
                continue;
            found = child->pid;
            exited = task_process_exited(child);
            if (!exited) wait_target = child;
            signal = options & (TASK_WSTOPPED | TASK_WTRACE) ?
                     task_trace_wait_stop(child, 0) : 0;
            if (signal) {
                status = TASK_WAIT_STOPPED | TASK_WAIT_TRAPPED | (uint64_t)signal;
            } else if (exited && (options & TASK_WEXITED)) {
                status = child->exit_code;
            } else if (child->job_event == 1 && child->state == TASK_STOPPED &&
                       (options & TASK_WSTOPPED)) {
                status = TASK_WAIT_STOPPED | child->job_stop_signal;
            } else if (child->job_event == 2 && (options & TASK_WCONTINUED)) {
                status = TASK_WAIT_CONTINUED;
            } else {
                continue;
            }
            memset(&usage, 0, sizeof(usage));
            if (child->exited_threads_usage) usage = *child->exited_threads_usage;
            task_usage_add(&usage, child);
            result.status = status;
            result.uid = child->uid;
            result.utime = usage.utime + child->child_utime;
            result.stime = usage.stime + child->child_stime;
            result.maxrss = usage.maxrss > child->child_maxrss_kb ?
                            usage.maxrss : child->child_maxrss_kb;
            result.minflt = usage.minflt;
            result.majflt = usage.majflt;
            result.nvcsw = usage.nvcsw;
            result.nivcsw = usage.nivcsw;
            error = report(found, &result, context);
            if (!error && consume) {
                if (signal) task_trace_wait_stop(child, 1);
                else if (exited) {
                    child->waited = 1;
                    child = task_find(parent_pid);
                    if (child) {
                        child->child_utime += result.utime;
                        child->child_stime += result.stime;
                        if (child->child_maxrss_kb < result.maxrss)
                            child->child_maxrss_kb = result.maxrss;
                    }
                }
                else child->job_event = 0;
            }
            unlock_scheduler();
            if (error) return error;
            if (consume) reap_dead_tasks();
            return found;
        }
        if (!found || (options & TASK_WNOHANG) || task_has_pending_signals()) {
            unlock_scheduler();
            if (!found) return -KERR_ECHILD;
            return options & TASK_WNOHANG ? 0 : -KERR_EINTR;
        }
        current_task->join_target = wait_target;
        if (wait_target) wait_target->join_refs++;
        current_task->waiting_for_any_child = 1;
        current_task->state = TASK_BLOCKED;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (task_has_pending_signals()) current_task->state = TASK_RUNNING;
        unlock_scheduler();
        schedule();
        lock_scheduler();
        if (wait_target && current_task->join_target == wait_target)
            wait_target->join_refs--;
        current_task->join_target = NULL;
        current_task->waiting_for_any_child = 0;
        unlock_scheduler();
    }
}

void task_exit(uint64_t exit_code) {
    task_exit_deferred(exit_code);
    schedule();
    for (;;) asm volatile ("hlt");
}

void task_exit_group(uint64_t exit_code) {
    task_t *peer;
    pid_t pid;

    pid = getpid();
    lock_scheduler();
    for (peer = all_tasks_head; peer && task_ptr_valid(peer); peer = peer->all_next) {
        if (peer == current_task || peer->state == TASK_DEAD ||
            (peer->thread ? peer->ppid : peer->pid) != pid) continue;
        if (!(__atomic_load_n(&peer->exit_code, __ATOMIC_ACQUIRE) & TASK_EXIT_PENDING))
            __atomic_store_n(&peer->exit_code, exit_code | TASK_EXIT_PENDING,
                             __ATOMIC_RELEASE);
        if (peer->state == TASK_BLOCKED || peer->state == TASK_STOPPED) {
            task_remove_wait_locked(peer);
            sleepq_remove(peer);
            peer->state = TASK_BLOCKED;
            task_mark_ready_locked(peer);
        }
    }
    unlock_scheduler();
    task_exit(exit_code);
}

void task_exit_deferred(uint64_t exit_code) {
    cpu_info_t *cpu;
    task_t *task;
    task_t *exited;

    cpu = smp_this_cpu();
    task = cpu ? cpu->running_task : current_task;
    if (!task) return;
    task_clear_tid(task);
    syscall_robust_list_exit(task);
    console_release_graphics_owner(task->pid);
    tty_vt_release_owner(task->pid);
    evdev_release_grabs(task->pid);
    lock_scheduler();
    if (task->state == TASK_DEAD) {
        unlock_scheduler();
        return;
    }
    if (__atomic_load_n(&task->exit_code, __ATOMIC_ACQUIRE) & TASK_EXIT_PENDING)
        exit_code = task->exit_code & ~TASK_EXIT_PENDING;
    task->exit_code = exit_code;
    sleepq_remove(task);
    task_remove_wait_locked(task);
    if (task->join_target) {
        if (task->join_target->join_refs) task->join_target->join_refs--;
        waitq_remove(&task->join_target->join_waiters, task);
    }
    task->join_target = NULL;
    task->waiting_for_any_child = 0;
    task->state = TASK_DEAD;
    remove_task_from_runqueue(task);
    task->wait_next = dead_queue_head;
    dead_queue_head = task;
    exited = task_finish_death_locked(task);
    unlock_scheduler();
    task_notify_death(exited);
    reap_request();
}

void task_free_user_memory(task_t* t) {
    task_vm_t *vm;
    int freed;

    if (!t) return;
    vm = t->vm;
    if (vm != &task_vm_none &&
        __atomic_load_n(&vm->refs, __ATOMIC_ACQUIRE) > 1) {
        if (__atomic_sub_fetch(&vm->refs, 1, __ATOMIC_ACQ_REL) > 0) {
            t->vm = &task_vm_none;
            t->pml4_phys = 0;
            return;
        }
        __atomic_store_n(&vm->refs, 1, __ATOMIC_RELEASE);
    }

    task_clear_file_mappings(t);

    if (t->pml4_phys) {
        freed = task_free_pml4_if_unowned(t, t->pml4_phys);
        if (!freed) return;
        t->pml4_phys = 0;
        pfa_ref_gc();
    }

    vm->user_pages_count = 0;
    if (vm != &task_vm_none) {
        shm_close_vm(vm);
        kfree(vm);
        t->vm = &task_vm_none;
    }
}

static void task_release_exit_resources(task_t *t) {
    int freed;

    if (!t || t->resources_released) return;
    if (task_is_current_on_any_cpu(t) || task_debug_busy(t)) return;
    task_debug_release(t);

    t->syscall_frame = NULL;

    if (t->exec_old_pml4) {
        freed = task_free_exec_old_pml4_if_unowned(t, t->exec_old_pml4);
        if (!freed) return;
        t->exec_old_pml4 = 0;
    }
    t->exec_old_pages_count = 0;
    task_free_user_memory(t);
    if (t->pml4_phys) return;
    t->cr3 = 0;
    t->regs.entry_cr3 = 0;
    t->regs.return_cr3 = 0;
    t->regs.saved_entry_cr3 = 0;
    event_descriptors_close_task(t->pid);
    task_fd_detach(t);
    socket_close_task(t);
    file_locks_release_process(t->pid);
    copy_file_range_release_task(t);
    task_fd_close_all(t);
    task_fd_free_table(t);
    task_affinity_free(t);
    task_free_signal_data(t);
    task_rlimit_free(t);
    posix_timers_release_task(t);
    seccomp_release_task(t);
    vfs_mnt_ns_release(t);
    if (t->task_ext) {
        kfree(t->task_ext);
        t->task_ext = NULL;
    }
    if (t->timer_data) {
        kfree(t->timer_data);
        t->timer_data = NULL;
    }
    creds_release_task(t);
    task_free_cwd(t);
    if (t->exit_code == (TASK_EXIT_SIGNAL | 9)) heap_reclaim_unused();
    t->resources_released = 1;
}

void task_vm_abandon(task_t *t) {
    if (t->vm == &task_vm_none) return;
    if (__atomic_sub_fetch(&t->vm->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        task_clear_file_mappings(t);
        shm_close_vm(t->vm);
        kfree(t->vm);
    }
    t->vm = &task_vm_none;
}

static void task_release_dead_resources(task_t *t) {
    if (!t) return;

    task_release_exit_resources(t);
    if (!t->resources_released) return;
    task_free_fpu_state(t);
    if (t->kernel_stack_base) {
        kstack_free(t->kernel_stack_base);
        t->kernel_stack_base = NULL;
        t->kernel_stack_size = 0;
    }
}

void reap_dead_tasks(void) {
    task_t *t;
    task_t *keep = NULL;
    task_t *next;
    task_t *k;
    task_t *knext;
    int current_on_cpu;
    int retry_needed;

    if (!dead_queue_head) return;
    retry_needed = 0;
    lock_scheduler();
    t = dead_queue_head;
    dead_queue_head = NULL;
    unlock_scheduler();

    while (t && task_ptr_valid(t)) {
        next = t->wait_next;
        t->wait_next = NULL;
        if (!task_process_exited(t)) {
            t->wait_next = keep;
            keep = t;
            t = next;
            continue;
        }
        pidfd_notify_exit(t);

        current_on_cpu = task_is_current_on_any_cpu(t);
        if (current_on_cpu || t->join_refs != 0 || t->in_wait_queue ||
            t->refs != 0 ||
            (t->ppid > 0 && !t->waited && task_find(t->ppid))) {
            if (current_on_cpu || t->join_refs != 0 || t->in_wait_queue ||
                t->refs != 0)
                retry_needed = 1;
            if (!current_on_cpu && t != current_task && t->refs == 0) {
                task_release_dead_resources(t);
            }
            t->wait_next = keep;
            keep = t;
            t = next;
            continue;
        }

        task_release_dead_resources(t);
        if (!t->resources_released) {
            retry_needed = 1;
            t->wait_next = keep;
            keep = t;
            t = next;
            continue;
        }

        lock_scheduler();
        if (t->refs != 0) {
            retry_needed = 1;
            t->wait_next = keep;
            keep = t;
            t = next;
            unlock_scheduler();
            continue;
        }
        task_reclaim_forget(t);
        if (t->all_prev) t->all_prev->all_next = t->all_next;
        else if (all_tasks_head == t) all_tasks_head = t->all_next;
        if (t->all_next) t->all_next->all_prev = t->all_prev;
        unlock_scheduler();

        kfree(t->exited_threads_usage);
        kfree(t);
        t = next;
    }

    if (keep) {
        lock_scheduler();
        k = keep;
        while (k && task_ptr_valid(k)) {
            knext = k->wait_next;
            k->wait_next = dead_queue_head;
            dead_queue_head = k;
            if (!k->waited) task_wake_parent_waiter_locked(k);
            k = knext;
        }
        unlock_scheduler();
    }
    if (retry_needed)
        reap_request();
}

void reap_request(void) {
    __atomic_fetch_or(&task_deferred_pending, TASK_DEFERRED_REAP,
                      __ATOMIC_RELEASE);
}

void exec_drain_request(void) {
    __atomic_fetch_or(&task_deferred_pending, TASK_DEFERRED_EXEC_DRAIN,
                      __ATOMIC_RELEASE);
}

static void task_reclaim_exited(int reclaim_heap) {
    exec_cleanup_drain();
    reap_dead_tasks();
    pfa_ref_gc();
    if (reclaim_heap) heap_reclaim_unused();
    exec_cleanup_drain();
    pfa_ref_gc();
}

void task_reclaim_exited_now(void) {
    task_reclaim_exited(1);
}

void task_kill(task_t* task, uint64_t exit_code) {
    task_t *exited;

    if (!task) return;
    if (task == current_task) {
        task_exit(exit_code);
        return;
    }
    lock_scheduler();
    if (task->state == TASK_DEAD || task_debug_defer_kill(task, exit_code)) {
        unlock_scheduler();
        return;
    }
    if (task->is_user &&
        (task_is_current_on_any_cpu(task) || task->syscall_frame ||
         task->running_cpu < -1)) {
        if (exit_code == (TASK_EXIT_SIGNAL | 9) ||
            !(__atomic_load_n(&task->exit_code, __ATOMIC_ACQUIRE) & TASK_EXIT_PENDING))
            __atomic_store_n(&task->exit_code, exit_code | TASK_EXIT_PENDING,
                             __ATOMIC_RELEASE);
        if (task->state == TASK_BLOCKED || task->state == TASK_STOPPED) {
            task_remove_wait_locked(task);
            sleepq_remove(task);
            task->state = TASK_BLOCKED;
            task_mark_ready_locked(task);
        }
        unlock_scheduler();
        return;
    }
    syscall_robust_list_exit(task);
    task->exit_code = exit_code;
    sleepq_remove(task);
    task_remove_wait_locked(task);
    if (task->join_target) {
        if (task->join_target->join_refs) task->join_target->join_refs--;
        waitq_remove(&task->join_target->join_waiters, task);
    }
    task->join_target = NULL;
    task->waiting_for_any_child = 0;
    task->state = TASK_DEAD;
    remove_task_from_runqueue(task);
    task->wait_next = dead_queue_head;
    dead_queue_head = task;
    exited = task_finish_death_locked(task);
    unlock_scheduler();
    task_notify_death(exited);
    reap_request();
}
