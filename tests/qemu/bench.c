#include <stdint.h>

#include <lebirun/power.h>
#include <lebirun/timekeeping.h>
#include <lebirun/vfs.h>

#include "guest-syscall.h"

enum {
    PAGE_BYTES = 4096,
    PROT_READ = 1,
    PROT_RW = 3,
    MAP_PRIVATE_ANONYMOUS = 0x22,
    AF_UNIX = 1,
    AF_INET = 2,
    SOCK_STREAM = 1,
    SOCK_DGRAM = 2,
    SOCK_NONBLOCK = 0x800,
    POLLIN = 1
};

struct bench_time {
    long seconds;
    long nanoseconds;
};

static int getpid_syscall(unsigned iterations)
{
    while (iterations--) {
        CHECK(CALL0(GETPID) == 1);
    }
    return 0;
}

static int clock_gettime_monotonic(unsigned iterations)
{
    struct bench_time time;

    while (iterations--) {
        CHECK(CALL2(CLOCK_GETTIME, TIMEKEEPING_CLOCK_MONOTONIC, &time) == 0);
    }
    return 0;
}

static int scheduler_yield(unsigned iterations)
{
    while (iterations--) {
        CHECK(CALL0(YIELD) == 0);
    }
    return 0;
}

static int pipe_write_read_1b(unsigned iterations)
{
    int ends[2];
    char byte;

    CHECK(CALL1(PIPE, ends) == 0);
    while (iterations--) {
        CHECK(CALL3(WRITE, ends[1], "p", 1) == 1);
        CHECK(CALL3(READ, ends[0], &byte, 1) == 1 && byte == 'p');
    }
    CHECK(CALL1(VFS_CLOSE, ends[0]) == 0);
    CHECK(CALL1(VFS_CLOSE, ends[1]) == 0);
    return 0;
}

static int mmap_fault_unmap_4k(unsigned iterations)
{
    long address;
    volatile unsigned char *page;

    while (iterations--) {
        address = CALL6(MMAP2, 0, PAGE_BYTES, PROT_RW, MAP_PRIVATE_ANONYMOUS, -1, 0);
        CHECK(address > 0);
        page = (volatile unsigned char *)address;
        page[0] = 1;
        CHECK(CALL2(MUNMAP, page, PAGE_BYTES) == 0);
    }
    return 0;
}

static int mprotect_toggle_4k(unsigned iterations)
{
    long address;
    volatile unsigned char *page;

    address = CALL6(MMAP2, 0, PAGE_BYTES, PROT_RW, MAP_PRIVATE_ANONYMOUS, -1, 0);
    CHECK(address > 0);
    page = (volatile unsigned char *)address;
    page[0] = 1;
    while (iterations--) {
        CHECK(CALL3(MPROTECT, page, PAGE_BYTES, PROT_READ) == 0);
        CHECK(CALL3(MPROTECT, page, PAGE_BYTES, PROT_RW) == 0);
    }
    CHECK(page[0] == 1 && CALL2(MUNMAP, page, PAGE_BYTES) == 0);
    return 0;
}

static int memfd_write_read_4k(unsigned iterations)
{
    static const char input[PAGE_BYTES] = {[0] = 'a', [PAGE_BYTES - 1] = 'z'};
    char output[PAGE_BYTES];
    long fd;

    fd = CALL2(MEMFD_CREATE, "benchmark", 0);
    CHECK(fd >= 0);
    while (iterations--) {
        CHECK(CALL6(PWRITE64, fd, input, sizeof(input), 0, 0, 0) == sizeof(input));
        CHECK(CALL6(PREAD64, fd, output, sizeof(output), 0, 0, 0) == sizeof(output));
        CHECK(output[0] == 'a' && output[PAGE_BYTES - 1] == 'z');
    }
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    return 0;
}

static int tmpfs_create_close_unlink(unsigned iterations)
{
    const char path[] = "/tmp/benchmark-file";
    long fd;

    while (iterations--) {
        fd = CALL3(VFS_OPEN, path, VFS_O_WRONLY | VFS_O_CREAT | VFS_O_EXCL, 0600);
        CHECK(fd >= 0);
        CHECK(CALL1(VFS_CLOSE, fd) == 0);
        CHECK(CALL1(VFS_UNLINK, path) == 0);
    }
    return 0;
}

static int eventfd_signal_read(unsigned iterations)
{
    const uint64_t signal_value = 1;
    uint64_t value;
    long fd;

    fd = CALL2(EVENTFD2, 0, VFS_O_NONBLOCK);
    CHECK(fd >= 0);
    while (iterations--) {
        CHECK(CALL3(WRITE, fd, &signal_value, sizeof(signal_value)) == sizeof(signal_value));
        CHECK(CALL3(READ, fd, &value, sizeof(value)) == sizeof(value) && value == signal_value);
    }
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    return 0;
}

static int epoll_ready_event(unsigned iterations)
{
    enum { EPOLL_CTL_ADD = 1 };
    struct __attribute__((packed)) { uint32_t events; uint64_t data; } interest = {POLLIN, 123}, event;
    long epoll_fd;
    long event_fd;

    event_fd = CALL2(EVENTFD2, 1, VFS_O_NONBLOCK);
    CHECK(event_fd >= 0);
    epoll_fd = CALL1(EPOLL_CREATE1, 0);
    CHECK(epoll_fd >= 0);
    CHECK(CALL6(EPOLL_CTL, epoll_fd, EPOLL_CTL_ADD, event_fd, &interest, 0, 0) == 0);
    while (iterations--) {
        CHECK(CALL6(EPOLL_WAIT, epoll_fd, &event, 1, 0, 0, 0) == 1);
        CHECK(event.events == POLLIN && event.data == interest.data);
    }
    CHECK(CALL1(VFS_CLOSE, epoll_fd) == 0 && CALL1(VFS_CLOSE, event_fd) == 0);
    return 0;
}

static int unix_stream_send_recv_64b(unsigned iterations)
{
    static const char message[64] = {[0] = 'u', [63] = 's'};
    char data[sizeof(message)];
    int ends[2];

    CHECK(CALL6(SOCKETPAIR, AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, ends, 0, 0) == 0);
    while (iterations--) {
        CHECK(CALL6(SENDTO, ends[0], message, sizeof(message), 0, 0, 0) == sizeof(message));
        CHECK(CALL6(RECVFROM, ends[1], data, sizeof(data), 0, 0, 0) == sizeof(data));
        CHECK(data[0] == 'u' && data[sizeof(data) - 1] == 's');
    }
    CHECK(CALL1(VFS_CLOSE, ends[0]) == 0 && CALL1(VFS_CLOSE, ends[1]) == 0);
    return 0;
}

static int udp_loopback_send_poll_recv_64b(unsigned iterations)
{
    static const char message[64] = {[0] = 'u', [63] = 'd'};
    struct {
        uint16_t family, port;
        uint8_t address[4], padding[8];
    } local = {AF_INET, 0, {127, 0, 0, 1}, {0}};
    struct { int fd; short events, returned; } ready;
    uint32_t length = sizeof(local);
    char data[sizeof(message)];
    long sender;
    long receiver;

    sender = CALL3(SOCKET, AF_INET, SOCK_DGRAM, 0);
    receiver = CALL3(SOCKET, AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    CHECK(sender >= 0 && receiver >= 0);
    CHECK(CALL3(BIND, receiver, &local, length) == 0);
    CHECK(CALL3(GETSOCKNAME, receiver, &local, &length) == 0);
    CHECK(length == sizeof(local) && local.port != 0);
    ready.fd = (int)receiver;
    ready.events = POLLIN;
    ready.returned = 0;
    while (iterations--) {
        CHECK(CALL6(SENDTO, sender, message, sizeof(message), 0, &local, length) == sizeof(message));
        CHECK(CALL3(POLL, &ready, 1, 2000) == 1 && (ready.returned & POLLIN));
        CHECK(CALL6(RECVFROM, receiver, data, sizeof(data), 0, 0, 0) == sizeof(data));
        CHECK(data[0] == 'u' && data[sizeof(data) - 1] == 'd');
    }
    CHECK(CALL1(VFS_CLOSE, sender) == 0 && CALL1(VFS_CLOSE, receiver) == 0);
    return 0;
}

static int fork_exit_wait(unsigned iterations)
{
    long child;
    int status;

    while (iterations--) {
        child = CALL0(FORK);
        if (child == 0) {
            CALL1(EXIT, 0);
            __builtin_trap();
        }
        CHECK(child > 1 && wait_for_child(child, &status) == child && status == 0);
    }
    return 0;
}

static char *append_decimal(char *output, uint64_t value)
{
    char digits[20];
    unsigned count = 0;

    do {
        digits[count++] = '0' + value % 10;
        value /= 10;
    } while (value);
    while (count) *output++ = digits[--count];
    return output;
}

static int measure(const char *prefix, unsigned iterations, int (*workload)(unsigned))
{
    struct bench_time start;
    struct bench_time end;
    long elapsed;
    char line[128];
    char *output = line;

    if (workload(1)) return 1;
    CHECK(CALL2(CLOCK_GETTIME, TIMEKEEPING_CLOCK_MONOTONIC, &start) == 0);
    if (workload(iterations)) return 1;
    CHECK(CALL2(CLOCK_GETTIME, TIMEKEEPING_CLOCK_MONOTONIC, &end) == 0);
    elapsed = (end.seconds - start.seconds) * 1000000000L + end.nanoseconds - start.nanoseconds;
    CHECK(elapsed > 0);
    while (*prefix) *output++ = *prefix++;
    output = append_decimal(output, iterations);
    *output++ = ' ';
    output = append_decimal(output, (uint64_t)elapsed);
    *output++ = '\n';
    CHECK(CALL3(WRITE, 1, line, output - line) == output - line);
    return 0;
}

#define RUN_BENCH(workload, iterations, label) do { \
    SAY("\nLEBIRUN-BENCH RUN " #workload "\n"); \
    if (measure("LEBIRUN-BENCH RESULT " #workload " ", iterations, workload)) goto shutdown; \
} while (0)

__attribute__((noreturn, used)) void guest_main(const long *stack)
{
    (void)stack;
    SAY("\nLEBIRUN-BENCH START\n");
    RUN_BENCH(getpid_syscall, 100000, "Get process ID");
    RUN_BENCH(clock_gettime_monotonic, 50000, "Read monotonic clock");
    RUN_BENCH(scheduler_yield, 10000, "Yield the CPU");
    RUN_BENCH(fork_exit_wait, 128, "Fork / exit / wait");
    RUN_BENCH(mmap_fault_unmap_4k, 4096, "Map / fault / unmap (4 KiB)");
    RUN_BENCH(mprotect_toggle_4k, 4096, "Toggle page write access (4 KiB)");
    RUN_BENCH(memfd_write_read_4k, 4096, "Memory file write / read (4 KiB)");
    RUN_BENCH(tmpfs_create_close_unlink, 4096, "Tmpfs create / close / unlink");
    RUN_BENCH(pipe_write_read_1b, 10000, "Pipe write / read (1 B)");
    RUN_BENCH(eventfd_signal_read, 10000, "Eventfd signal / read");
    RUN_BENCH(epoll_ready_event, 10000, "Epoll wait on ready eventfd");
    RUN_BENCH(unix_stream_send_recv_64b, 4096, "Unix stream send / receive (64 B)");
    RUN_BENCH(udp_loopback_send_poll_recv_64b, 4096, "UDP loopback send / poll / receive (64 B)");
    SAY("LEBIRUN-BENCH COMPLETE\n");
shutdown:
    CALL1(REBOOT, POWER_CMD_SHUTDOWN);
    SAY("LEBIRUN-TEST FAIL shutdown returned\n");
    __builtin_trap();
}
