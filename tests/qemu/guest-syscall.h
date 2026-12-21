#ifndef LEBIRUN_TEST_GUEST_SYSCALL_H
#define LEBIRUN_TEST_GUEST_SYSCALL_H

#include "syscall-numbers.h"

__asm__(".global _start\n"
        "_start:\n"
        "movq %rsp, %rdi\n"
        "andq $-16, %rsp\n"
        "call guest_main\n"
        "ud2\n");

static long kernel_call(long number, long a, long b, long c, long d, long e, long f)
{
    register long sixth __asm__("rbp") = f;
    long result;

    __asm__ volatile ("int $0x80" : "=a"(result)
                      : "a"(number | LEBIRUN_SYSCALL_FLAG),
                        "b"(a), "c"(b), "d"(c), "S"(d), "D"(e), "r"(sixth)
                      : "cc", "memory");
    return result;
}

#define CALL6(name, a, b, c, d, e, f) \
    kernel_call(SYSCALL_##name, (long)(a), (long)(b), (long)(c), \
                (long)(d), (long)(e), (long)(f))
#define CALL3(name, a, b, c) CALL6(name, a, b, c, 0, 0, 0)
#define CALL2(name, a, b) CALL3(name, a, b, 0)
#define CALL1(name, a) CALL2(name, a, 0)
#define CALL0(name) CALL1(name, 0)
#define SAY(s) CALL3(WRITE, 1, s, sizeof(s) - 1)

#define CHECK(expr) do { \
    if (!(expr)) { \
        SAY("LEBIRUN-TEST CHECK " #expr "\n"); \
        return 1; \
    } \
} while (0)

enum { ERR_INTERRUPTED = -4 };

static long wait_for_child(long child, int *status)
{
    long result;

    do {
        result = CALL3(WAITPID, child, status, 0);
    } while (result == ERR_INTERRUPTED);
    return result;
}

#endif
