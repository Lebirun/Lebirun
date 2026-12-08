#include <string.h>

#include <lebirun/seccomp.h>
#include <lebirun/task.h>
#include <lebirun/uaccess.h>

#include "host.h"

enum {
    LOAD_WORD = 0x20,
    JUMP_IF_EQUAL = 0x15,
    RETURN = 0x06,
    ALLOW = 0x7fff0000,
    DENY = 0x00050000
};

struct filter_instruction {
    uint16_t code;
    uint8_t on_true;
    uint8_t on_false;
    uint32_t value;
};

struct filter_program {
    uint16_t len;
    const struct filter_instruction *instructions;
};

static task_ext_t extensions[2];

int copy_from_user(void *dest, const void *src, size_t size)
{
    memcpy(dest, src, size);
    return 0;
}

task_ext_t *task_ext_get(task_t *task, int create)
{
    (void)create;
    assert(task->id < sizeof(extensions) / sizeof(*extensions));
    return &extensions[task->id];
}

int deliver_signal_to_task(task_t *task, int signal)
{
    assert(task && signal == 31);
    return 0;
}

static void test_stacked_filters_and_fork_lifetime(void)
{
    const struct filter_instruction first[] = {
        {LOAD_WORD, 0, 0, 0},
        {JUMP_IF_EQUAL, 0, 1, 25},
        {RETURN, 0, 0, DENY | 13},
        {RETURN, 0, 0, ALLOW}
    };
    const struct filter_instruction second[] = {
        {LOAD_WORD, 0, 0, 16},
        {JUMP_IF_EQUAL, 0, 1, 23},
        {RETURN, 0, 0, DENY | 1},
        {RETURN, 0, 0, ALLOW}
    };
    struct filter_program program = {4, first};
    task_t parent = {.id = 0};
    task_t child = {.id = 1};

    assert(seccomp_install(&parent, &program) == 0);
    program.instructions = second;
    assert(seccomp_install(&parent, &program) == 0);
    assert(seccomp_check(&parent, 25, 0, 0, 0, 0, 0, 0, 0) == -13);
    assert(seccomp_check(&parent, 26, 0, 23, 0, 0, 0, 0, 0) == -1);
    assert(seccomp_check(&parent, 26, 0, 0, 0, 0, 0, 0, 0) == 0);
    assert(seccomp_fork(&parent, &child) == 0);
    seccomp_release_task(&parent);
    assert(extensions[parent.id].seccomp_filter == NULL);
    assert(seccomp_check(&child, 25, 0, 0, 0, 0, 0, 0, 0) == -13);
    assert(seccomp_check(&child, 26, 0, 23, 0, 0, 0, 0, 0) == -1);
    seccomp_release_task(&child);
    assert(extensions[child.id].seccomp_filter == NULL);
}

static void test_empty_filter_rejected(void)
{
    struct filter_program program = {0};
    task_t task = {.id = 0};

    assert(seccomp_install(&task, &program) == -22);
    assert(extensions[task.id].seccomp_filter == NULL);
}

int main(void)
{
    RUN(test_stacked_filters_and_fork_lifetime);
    RUN(test_empty_filter_rejected);
    return 0;
}
