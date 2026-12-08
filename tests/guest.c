#include <stddef.h>
#include <stdint.h>

#include <lebirun/power.h>
#include <lebirun/timekeeping.h>
#include <lebirun/vfs.h>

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

enum {
    ERR_INTERRUPTED = -4,
    PAGE_BYTES = 4096,
    PROT_RW = 3,
    MAP_SHARED = 1,
    MAP_PRIVATE = 2,
    MAP_ANONYMOUS = 0x20,
    POLLIN = 1,
    AF_UNIX = 1,
    AF_INET = 2,
    SOCK_STREAM = 1,
    SOCK_DGRAM = 2,
    SOCK_NONBLOCK = 0x800
};

struct poll_fd {
    int fd;
    short events;
    short returned;
};

static int string_equal(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static long wait_for_child(long child, int *status)
{
    long result;

    do {
        result = CALL3(WAITPID, child, status, 0);
    } while (result == ERR_INTERRUPTED);
    return result;
}

static int test_pid_and_credentials(void)
{
    CHECK(CALL0(GETPID) == 1);
    CHECK(CALL0(GETUID) == 0 && CALL0(GETEUID) == 0);
    CHECK(CALL0(GETGID) == 0 && CALL0(GETEGID) == 0);
    return 0;
}

static int test_squashfs_and_mounts(void)
{
    char buffer[4];
    long fd;

    fd = CALL3(VFS_OPEN, "/fixture", VFS_O_RDONLY, 0);
    CHECK(fd >= 0);
    CHECK(CALL3(READ, fd, buffer, sizeof(buffer)) == sizeof(buffer));
    CHECK(buffer[0] == 'l' && buffer[1] == 'e' && buffer[2] == 'b' && buffer[3] == '\n');
    CHECK(CALL1(VFS_CLOSE, fd) == 0);

    fd = CALL3(VFS_OPEN, "/proc/self/status", VFS_O_RDONLY, 0);
    CHECK(fd >= 0);
    CHECK(CALL3(READ, fd, buffer, sizeof(buffer)) == sizeof(buffer));
    CHECK(buffer[0] == 'N' && buffer[1] == 'a' && buffer[2] == 'm' && buffer[3] == 'e');
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    return 0;
}

static int test_overlay_copy_up_and_whiteout(void)
{
    const char path[] = "/overlay-fixture";
    char content[9];
    long fd;
    long original;

    original = CALL3(VFS_OPEN, path, VFS_O_RDONLY, 0);
    CHECK(original >= 0);
    CHECK(CALL3(READ, original, content, sizeof(content)) == sizeof(content));
    CHECK(content[0] == 'o' && content[7] == 'l' && content[8] == '\n');
    CHECK(CALL1(VFS_CLOSE, original) == 0);
    fd = CALL3(VFS_OPEN, path, VFS_O_RDWR, 0);
    CHECK(fd >= 0);
    CHECK(CALL3(WRITE, fd, "O", 1) == 1);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    fd = CALL3(VFS_OPEN, path, VFS_O_RDONLY, 0);
    CHECK(fd >= 0);
    CHECK(CALL3(READ, fd, content, sizeof(content)) == sizeof(content));
    CHECK(content[0] == 'O' && content[1] == 'r' && content[7] == 'l' && content[8] == '\n');
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL1(VFS_UNLINK, path) == 0);
    CHECK(CALL3(VFS_OPEN, path, VFS_O_RDONLY, 0) == -2);
    return 0;
}

static int test_atapi_iso9660_mount(void)
{
    char data[9];
    long fd;

    CHECK(CALL6(VFS_MOUNT, "/dev/sr0", "/mnt/iso", "iso9660", VFS_MS_RDONLY, 0, 0) == 0);
    fd = CALL3(VFS_OPEN, "/mnt/iso/probe.txt", VFS_O_RDONLY, 0);
    CHECK(fd >= 0);
    CHECK(CALL3(READ, fd, data, sizeof(data) - 1) == sizeof(data) - 1);
    data[8] = '\0';
    CHECK(string_equal(data, "optical\n"));
    CHECK(CALL3(READ, fd, data, 1) == 0);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL1(VFS_UMOUNT, "/mnt/iso") == 0);
    return 0;
}

static int test_sata_partition_ext4_persistence(void)
{
    const char contents[] = "lebirun-persisted\n";
    char data[sizeof(contents)];
    long fd;

    CHECK(CALL6(VFS_MOUNT, "/dev/sda1", "/mnt/ext4", "ext4", 0, 0, 0) == 0);
    fd = CALL3(VFS_OPEN, "/mnt/ext4/fixture", VFS_O_RDONLY, 0);
    CHECK(fd >= 0);
    CHECK(CALL3(READ, fd, data, 13) == 13);
    data[13] = '\0';
    CHECK(string_equal(data, "disk fixture\n"));
    CHECK(CALL1(VFS_CLOSE, fd) == 0);

    fd = CALL3(VFS_OPEN, "/mnt/ext4/persist.tmp", VFS_O_CREAT | VFS_O_EXCL | VFS_O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(CALL3(WRITE, fd, contents, sizeof(contents) - 1) == sizeof(contents) - 1);
    CHECK(CALL1(FSYNC, fd) == 0);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL2(RENAME, "/mnt/ext4/persist.tmp", "/mnt/ext4/persisted") == 0);
    CHECK(CALL1(VFS_UMOUNT, "/mnt/ext4") == 0);

    CHECK(CALL6(VFS_MOUNT, "/dev/sda1", "/mnt/ext4", "ext4", 0, 0, 0) == 0);
    CHECK(CALL3(VFS_OPEN, "/mnt/ext4/persist.tmp", VFS_O_RDONLY, 0) == -2);
    fd = CALL3(VFS_OPEN, "/mnt/ext4/persisted", VFS_O_RDONLY, 0);
    CHECK(fd >= 0);
    CHECK(CALL3(READ, fd, data, sizeof(data) - 1) == sizeof(data) - 1);
    data[sizeof(data) - 1] = '\0';
    CHECK(string_equal(data, contents));
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL1(VFS_UMOUNT, "/mnt/ext4") == 0);
    return 0;
}

static int test_tmpfs_file_lifetime(void)
{
    char buffer[4];
    long fd;

    fd = CALL3(VFS_OPEN, "/tmp/test-file", VFS_O_CREAT | VFS_O_EXCL | VFS_O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(CALL3(WRITE, fd, "abcd", 4) == 4);
    CHECK(CALL2(FTRUNCATE, fd, 2) == 0);
    CHECK(CALL2(FTRUNCATE, fd, 4) == 0);
    CHECK(CALL3(LSEEK, fd, 0, 0) == 0);
    CHECK(CALL2(RENAME, "/tmp/test-file", "/tmp/renamed") == 0);
    CHECK(CALL3(VFS_OPEN, "/tmp/test-file", VFS_O_RDONLY, 0) == -2);
    CHECK(CALL1(VFS_UNLINK, "/tmp/renamed") == 0);
    CHECK(CALL3(READ, fd, buffer, sizeof(buffer)) == sizeof(buffer));
    CHECK(buffer[0] == 'a' && buffer[1] == 'b' && buffer[2] == 0 && buffer[3] == 0);
    CHECK(CALL3(READ, fd, buffer, 1) == 0);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    return 0;
}

static int test_sparse_file_truncate(void)
{
    const long offset = 3 * PAGE_BYTES + 7;
    char bytes[5];
    long fd;

    fd = CALL3(VFS_OPEN, "/tmp/test-sparse", VFS_O_CREAT | VFS_O_EXCL | VFS_O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(CALL3(LSEEK, fd, offset, 0) == offset);
    CHECK(CALL3(WRITE, fd, "xy", 2) == 2);
    CHECK(CALL3(LSEEK, fd, PAGE_BYTES, 0) == PAGE_BYTES);
    CHECK(CALL3(READ, fd, bytes, 2) == 2 && bytes[0] == 0 && bytes[1] == 0);
    CHECK(CALL2(FTRUNCATE, fd, offset + 1) == 0);
    CHECK(CALL2(FTRUNCATE, fd, offset + 2) == 0);
    CHECK(CALL3(LSEEK, fd, offset - 3, 0) == offset - 3);
    CHECK(CALL3(READ, fd, bytes, sizeof(bytes)) == sizeof(bytes));
    CHECK(bytes[0] == 0 && bytes[1] == 0 && bytes[2] == 0 && bytes[3] == 'x' && bytes[4] == 0);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL1(VFS_UNLINK, "/tmp/test-sparse") == 0);
    return 0;
}

static int test_file_permissions_after_setuid(void)
{
    const char path[] = "/tmp/test-private";
    long child;
    long fd;
    int status;
    char value;

    fd = CALL3(VFS_OPEN, path, VFS_O_CREAT | VFS_O_EXCL | VFS_O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(CALL3(WRITE, fd, "p", 1) == 1);
    CHECK(CALL3(LSEEK, fd, 0, 0) == 0);
    child = CALL0(FORK);
    if (child == 0) {
        if (CALL1(SETUID, 1000) != 0 || CALL0(GETEUID) != 1000)
            CALL1(EXIT, 1);
        if (CALL3(VFS_OPEN, path, VFS_O_RDONLY, 0) != -13 || CALL1(SETUID, 0) != -1)
            CALL1(EXIT, 2);
        if (CALL3(READ, fd, &value, 1) != 1 || value != 'p')
            CALL1(EXIT, 3);
        CALL1(EXIT, 0);
        __builtin_trap();
    }
    CHECK(child > 1);
    CHECK(wait_for_child(child, &status) == child && status == 0);
    CHECK(CALL0(GETEUID) == 0);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL1(VFS_UNLINK, path) == 0);
    return 0;
}

static int test_inotify_create_and_delete(void)
{
    enum { CREATE_EVENT = 0x100, DELETE_EVENT = 0x200 };
    struct {
        int32_t watch;
        uint32_t mask;
        uint32_t cookie;
        uint32_t length;
        char name[64];
    } event;
    struct poll_fd watched;
    long fd;
    long watch;
    long notification;
    long size;

    notification = CALL1(INOTIFY_INIT1, VFS_O_NONBLOCK);
    CHECK(notification >= 0);
    watch = CALL3(INOTIFY_ADD_WATCH, notification, "/tmp", CREATE_EVENT | DELETE_EVENT);
    CHECK(watch >= 0);
    watched.fd = (int)notification;
    watched.events = POLLIN;
    CHECK(CALL3(POLL, &watched, 1, 0) == 0);
    fd = CALL3(VFS_OPEN, "/tmp/notify-target", VFS_O_CREAT | VFS_O_EXCL | VFS_O_WRONLY, 0600);
    CHECK(fd >= 0 && CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL3(POLL, &watched, 1, 0) == 1 && (watched.returned & POLLIN));
    size = CALL3(READ, notification, &event, sizeof(event));
    CHECK(size >= (long)(offsetof(__typeof__(event), name) + sizeof("notify-target")));
    CHECK(event.watch == watch && event.mask == CREATE_EVENT);
    CHECK(event.length >= sizeof("notify-target") && event.length <= sizeof(event.name));
    CHECK(event.name[sizeof("notify-target") - 1] == '\0' && string_equal(event.name, "notify-target"));
    CHECK(CALL1(VFS_UNLINK, "/tmp/notify-target") == 0);
    size = CALL3(READ, notification, &event, sizeof(event));
    CHECK(size >= (long)(offsetof(__typeof__(event), name) + sizeof("notify-target")));
    CHECK(event.watch == watch && event.mask == DELETE_EVENT);
    CHECK(event.length >= sizeof("notify-target") && event.length <= sizeof(event.name));
    CHECK(event.name[sizeof("notify-target") - 1] == '\0' && string_equal(event.name, "notify-target"));
    CHECK(CALL1(VFS_CLOSE, notification) == 0);
    return 0;
}

static int test_devfs(void)
{
    unsigned char bytes[8];
    long fd;
    size_t i;

    fd = CALL3(VFS_OPEN, "/dev/zero", VFS_O_RDONLY, 0);
    CHECK(fd >= 0);
    for (i = 0; i < sizeof(bytes); i++) bytes[i] = 0xff;
    CHECK(CALL3(READ, fd, bytes, sizeof(bytes)) == sizeof(bytes));
    for (i = 0; i < sizeof(bytes); i++) CHECK(bytes[i] == 0);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);

    fd = CALL3(VFS_OPEN, "/dev/null", VFS_O_RDWR, 0);
    CHECK(fd >= 0);
    CHECK(CALL3(WRITE, fd, bytes, sizeof(bytes)) == sizeof(bytes));
    CHECK(CALL3(READ, fd, bytes, sizeof(bytes)) == 0);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    return 0;
}

static int test_pipe_readiness_and_dup(void)
{
    struct poll_fd read_end;
    int ends[2];
    long duplicate;
    char byte;

    CHECK(CALL2(PIPE2, ends, VFS_O_NONBLOCK) == 0);
    read_end.fd = ends[0];
    read_end.events = POLLIN;
    CHECK(CALL3(POLL, &read_end, 1, 0) == 0 && read_end.returned == 0);
    duplicate = CALL1(DUP, ends[1]);
    CHECK(duplicate >= 0);
    CHECK(CALL1(VFS_CLOSE, ends[1]) == 0);
    CHECK(CALL3(WRITE, duplicate, "p", 1) == 1);
    CHECK(CALL3(POLL, &read_end, 1, 0) == 1 && (read_end.returned & POLLIN));
    CHECK(CALL3(READ, ends[0], &byte, 1) == 1 && byte == 'p');
    CHECK(CALL1(VFS_CLOSE, duplicate) == 0);
    CHECK(CALL3(READ, ends[0], &byte, 1) == 0);
    CHECK(CALL1(VFS_CLOSE, ends[0]) == 0);
    return 0;
}

static int test_concurrent_pipe_writers(void)
{
    enum { WRITERS = 2, WRITES = 128, RECORD_SIZE = 64 };
    int ends[2];
    int counts[WRITERS] = {0};
    long children[WRITERS];
    char record[RECORD_SIZE];
    long received;
    size_t have;
    int status;
    int i;
    int j;

    CHECK(CALL1(PIPE, ends) == 0);
    for (i = 0; i < WRITERS; i++) {
        children[i] = CALL0(FORK);
        if (children[i] == 0) {
            CALL1(VFS_CLOSE, ends[0]);
            for (j = 0; j < RECORD_SIZE; j++) record[j] = (char)('a' + i);
            for (j = 0; j < WRITES; j++) {
                if (CALL3(WRITE, ends[1], record, sizeof(record)) != sizeof(record))
                    CALL1(EXIT, 1);
            }
            CALL1(EXIT, 0);
            __builtin_trap();
        }
        CHECK(children[i] > 1);
    }
    CHECK(CALL1(VFS_CLOSE, ends[1]) == 0);
    for (i = 0; i < WRITERS * WRITES; i++) {
        have = 0;
        while (have < sizeof(record)) {
            received = CALL3(READ, ends[0], record + have, sizeof(record) - have);
            if (received == ERR_INTERRUPTED) continue;
            CHECK(received > 0 && (size_t)received <= sizeof(record) - have);
            have += (size_t)received;
        }
        CHECK(record[0] >= 'a' && record[0] < 'a' + WRITERS);
        for (j = 1; j < RECORD_SIZE; j++) CHECK(record[j] == record[0]);
        counts[record[0] - 'a']++;
    }
    do {
        received = CALL3(READ, ends[0], record, 1);
    } while (received == ERR_INTERRUPTED);
    CHECK(received == 0);
    CHECK(CALL1(VFS_CLOSE, ends[0]) == 0);
    for (i = 0; i < WRITERS; i++) {
        CHECK(counts[i] == WRITES);
        CHECK(wait_for_child(children[i], &status) == children[i] && status == 0);
    }
    return 0;
}

static int test_mmu_and_fork(void)
{
    volatile unsigned char *private_page;
    volatile unsigned char *shared_page;
    long result;
    long child;
    int status;

    result = CALL6(MMAP2, 0, PAGE_BYTES, PROT_RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(result > 0);
    private_page = (volatile unsigned char *)result;
    result = CALL6(MMAP2, 0, PAGE_BYTES, PROT_RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(result > 0);
    shared_page = (volatile unsigned char *)result;
    CHECK(private_page[0] == 0 && shared_page[PAGE_BYTES - 1] == 0);
    private_page[0] = 27;
    child = CALL0(FORK);
    if (child == 0) {
        if (private_page[0] != 27) CALL1(EXIT, 1);
        private_page[0] = 42;
        shared_page[PAGE_BYTES - 1] = 99;
        CALL1(EXIT, 23);
        __builtin_trap();
    }
    CHECK(child > 1);
    CHECK(CALL3(WAITPID, child, &status, 0) == child && status == (23 << 8));
    CHECK(private_page[0] == 27 && shared_page[PAGE_BYTES - 1] == 99);
    CHECK(CALL3(MPROTECT, private_page, PAGE_BYTES, 1) == 0 && private_page[0] == 27);
    CHECK(CALL2(MUNMAP, private_page, PAGE_BYTES) == 0);
    CHECK(CALL2(MUNMAP, shared_page, PAGE_BYTES) == 0);
    return 0;
}

static int test_exec_and_wait(void)
{
    const char *args[] = {"/init", "exec-child", NULL};
    const char *env[] = {NULL};
    long child;
    int status;

    child = CALL0(FORK);
    if (child == 0) {
        CALL3(EXECVE, args[0], args, env);
        CALL1(EXIT, 127);
        __builtin_trap();
    }
    CHECK(child > 1);
    CHECK(CALL3(WAITPID, child, &status, 0) == child && status == (41 << 8));
    return 0;
}

static int test_signal_and_reaping(void)
{
    const int terminate = 15;
    long child;
    int status;

    child = CALL0(FORK);
    if (child == 0) {
        for (;;) CALL0(PAUSE);
    }
    CHECK(child > 1);
    CHECK(CALL2(KILL, child, terminate) == 0);
    CHECK(CALL3(WAITPID, child, &status, 0) == child && status == terminate);
    CHECK(CALL3(WAITPID, child, &status, 0) == -10);
    return 0;
}

static int test_file_mapping_writeback(void)
{
    volatile char *mapping;
    long address;
    long fd;
    char byte;

    fd = CALL3(VFS_OPEN, "/tmp/test-map", VFS_O_CREAT | VFS_O_EXCL | VFS_O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(CALL3(WRITE, fd, "abc", 3) == 3);
    address = CALL6(MMAP2, 0, PAGE_BYTES, PROT_RW, MAP_SHARED, fd, 0);
    CHECK(address > 0);
    mapping = (volatile char *)address;
    CHECK(mapping[0] == 'a' && mapping[1] == 'b' && mapping[2] == 'c');
    mapping[1] = 'z';
    CHECK(CALL3(MSYNC, mapping, PAGE_BYTES, 4) == 0);
    CHECK(CALL2(MUNMAP, mapping, PAGE_BYTES) == 0);
    CHECK(CALL3(LSEEK, fd, 1, 0) == 1);
    CHECK(CALL3(READ, fd, &byte, 1) == 1 && byte == 'z');
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL1(VFS_UNLINK, "/tmp/test-map") == 0);
    return 0;
}

static int test_concurrent_shared_mapping(void)
{
    enum { WORKERS = 2, INCREMENTS = 4096 };
    uint32_t *counter;
    long children[WORKERS];
    long address;
    char start;
    int gate[2];
    int status;
    int i;
    int j;

    address = CALL6(MMAP2, 0, PAGE_BYTES, PROT_RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(address > 0);
    counter = (uint32_t *)address;
    CHECK(__atomic_load_n(counter, __ATOMIC_RELAXED) == 0);
    CHECK(CALL1(PIPE, gate) == 0);
    for (i = 0; i < WORKERS; i++) {
        children[i] = CALL0(FORK);
        if (children[i] == 0) {
            CALL1(VFS_CLOSE, gate[1]);
            if (CALL3(READ, gate[0], &start, 1) != 1) CALL1(EXIT, 1);
            for (j = 0; j < INCREMENTS; j++) {
                __atomic_fetch_add(counter, 1, __ATOMIC_RELAXED);
                if (j % 64 == 0) CALL0(YIELD);
            }
            CALL1(EXIT, 0);
            __builtin_trap();
        }
        CHECK(children[i] > 1);
    }
    CHECK(CALL1(VFS_CLOSE, gate[0]) == 0);
    CHECK(CALL3(WRITE, gate[1], "go", WORKERS) == WORKERS);
    CHECK(CALL1(VFS_CLOSE, gate[1]) == 0);
    for (i = 0; i < WORKERS; i++)
        CHECK(wait_for_child(children[i], &status) == children[i] && status == 0);
    CHECK(__atomic_load_n(counter, __ATOMIC_RELAXED) == WORKERS * INCREMENTS);
    CHECK(CALL2(MUNMAP, counter, PAGE_BYTES) == 0);
    return 0;
}

static int test_clock_and_sleep(void)
{
    struct { long seconds, nanoseconds; } before, after;

    CHECK(CALL2(CLOCK_GETTIME, TIMEKEEPING_CLOCK_MONOTONIC, &before) == 0);
    CHECK(CALL1(SLEEP, 30) == 0);
    CHECK(CALL2(CLOCK_GETTIME, TIMEKEEPING_CLOCK_MONOTONIC, &after) == 0);
    CHECK(after.nanoseconds >= 0 && after.nanoseconds < 1000000000);
    CHECK(after.seconds > before.seconds ||
          (after.seconds == before.seconds && after.nanoseconds > before.nanoseconds));
    return 0;
}

static int test_anonymous_page_discard(void)
{
    volatile unsigned char *region;
    long address;
    int page;

    address = CALL6(MMAP2, 0, 3 * PAGE_BYTES, PROT_RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(address > 0);
    region = (volatile unsigned char *)address;
    for (page = 0; page < 3; page++) {
        CHECK(region[page * PAGE_BYTES] == 0);
        region[page * PAGE_BYTES] = (unsigned char)(page + 1);
    }
    CHECK(CALL3(MADVISE, region + PAGE_BYTES, PAGE_BYTES, 4) == 0);
    CHECK(region[0] == 1 && region[PAGE_BYTES] == 0 && region[2 * PAGE_BYTES] == 3);
    region[PAGE_BYTES] = 9;
    CHECK(region[PAGE_BYTES] == 9);
    CHECK(CALL2(MUNMAP, region, 3 * PAGE_BYTES) == 0);
    return 0;
}

static int test_timerfd_epoll_readiness(void)
{
    const struct { long seconds, nanoseconds; } timer[] = {{0, 0}, {0, 50000000}};
    struct __attribute__((packed)) { uint32_t events; uint64_t data; } event = {POLLIN, 1234};
    uint64_t expirations;
    long epoll_fd;
    long timer_fd;

    timer_fd = CALL2(TIMERFD_CREATE, TIMEKEEPING_CLOCK_MONOTONIC, VFS_O_NONBLOCK);
    CHECK(timer_fd >= 0);
    epoll_fd = CALL1(EPOLL_CREATE1, 0);
    CHECK(epoll_fd >= 0);
    CHECK(CALL6(EPOLL_CTL, epoll_fd, 1, timer_fd, &event, 0, 0) == 0);
    CHECK(CALL6(EPOLL_WAIT, epoll_fd, &event, 1, 0, 0, 0) == 0);
    CHECK(CALL3(TIMERFD_SETTIME, timer_fd, 0, timer) == 0);
    CHECK(CALL6(EPOLL_WAIT, epoll_fd, &event, 1, 2000, 0, 0) == 1);
    CHECK(event.events == POLLIN && event.data == 1234);
    CHECK(CALL3(READ, timer_fd, &expirations, sizeof(expirations)) == sizeof(expirations));
    CHECK(expirations == 1);
    CHECK(CALL6(EPOLL_WAIT, epoll_fd, &event, 1, 0, 0, 0) == 0);
    CHECK(CALL1(VFS_CLOSE, timer_fd) == 0);
    CHECK(CALL1(VFS_CLOSE, epoll_fd) == 0);
    return 0;
}

static int test_socket_transport(void)
{
    int ends[2];
    char byte;

    CHECK(CALL6(SOCKETPAIR, AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, ends, 0, 0) == 0);
    CHECK(CALL6(SENDTO, ends[0], "s", 1, 0, 0, 0) == 1);
    CHECK(CALL6(RECVFROM, ends[1], &byte, 1, 0, 0, 0) == 1 && byte == 's');
    CHECK(CALL1(VFS_CLOSE, ends[0]) == 0);
    CHECK(CALL6(RECVFROM, ends[1], &byte, 1, 0, 0, 0) == 0);
    CHECK(CALL1(VFS_CLOSE, ends[1]) == 0);
    return 0;
}

static int test_ipv4_udp_loopback(void)
{
    struct {
        uint16_t family;
        uint16_t port;
        uint8_t address[4];
        uint8_t padding[8];
    } local = {AF_INET, 0, {127, 0, 0, 1}, {0}};
    struct poll_fd ready;
    uint32_t length = sizeof(local);
    long sender;
    long receiver;
    char data[4];

    sender = CALL3(SOCKET, AF_INET, SOCK_DGRAM, 0);
    receiver = CALL3(SOCKET, AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    CHECK(sender >= 0 && receiver >= 0);
    CHECK(CALL3(BIND, receiver, &local, sizeof(local)) == 0);
    CHECK(CALL3(GETSOCKNAME, receiver, &local, &length) == 0);
    CHECK(length == sizeof(local) && local.port != 0);
    CHECK(CALL6(SENDTO, sender, "udp", sizeof(data), 0, &local, length) == sizeof(data));
    ready.fd = (int)receiver;
    ready.events = POLLIN;
    CHECK(CALL3(POLL, &ready, 1, 2000) == 1 && (ready.returned & POLLIN));
    CHECK(CALL6(RECVFROM, receiver, data, sizeof(data), 0, 0, 0) == sizeof(data));
    CHECK(data[3] == '\0' && string_equal(data, "udp"));
    CHECK(CALL1(VFS_CLOSE, sender) == 0 && CALL1(VFS_CLOSE, receiver) == 0);
    return 0;
}

static int test_event_descriptor(void)
{
    uint64_t value;
    long fd;

    fd = CALL2(EVENTFD2, 5, VFS_O_NONBLOCK);
    CHECK(fd >= 0);
    CHECK(CALL3(READ, fd, &value, sizeof(value)) == sizeof(value) && value == 5);
    CHECK(CALL3(READ, fd, &value, sizeof(value)) == -11);
    value = 7;
    CHECK(CALL3(WRITE, fd, &value, sizeof(value)) == sizeof(value));
    value = 0;
    CHECK(CALL3(READ, fd, &value, sizeof(value)) == sizeof(value) && value == 7);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    return 0;
}

#define RUN(test) do { \
    SAY("\nLEBIRUN-TEST RUN " #test "\n"); \
    if (test()) { \
        SAY("LEBIRUN-TEST FAIL " #test "\n"); \
        failed = 1; \
    } else { \
        SAY("LEBIRUN-TEST PASS " #test "\n"); \
    } \
} while (0)

__attribute__((noreturn, used)) void guest_main(const long *stack)
{
    const char *const *argv = (const char *const *)(stack + 1);
    int failed = 0;

    if (stack[0] == 2 && string_equal(argv[1], "exec-child")) {
        CALL1(EXIT, 41);
        __builtin_trap();
    }

    SAY("\nLEBIRUN-TEST START\n");
    RUN(test_pid_and_credentials);
    RUN(test_squashfs_and_mounts);
    RUN(test_overlay_copy_up_and_whiteout);
    RUN(test_atapi_iso9660_mount);
    RUN(test_sata_partition_ext4_persistence);
    RUN(test_tmpfs_file_lifetime);
    RUN(test_sparse_file_truncate);
    RUN(test_file_permissions_after_setuid);
    RUN(test_inotify_create_and_delete);
    RUN(test_devfs);
    RUN(test_pipe_readiness_and_dup);
    RUN(test_concurrent_pipe_writers);
    RUN(test_clock_and_sleep);
    RUN(test_timerfd_epoll_readiness);
    RUN(test_mmu_and_fork);
    RUN(test_anonymous_page_discard);
    RUN(test_exec_and_wait);
    RUN(test_signal_and_reaping);
    RUN(test_file_mapping_writeback);
    RUN(test_concurrent_shared_mapping);
    RUN(test_socket_transport);
    RUN(test_ipv4_udp_loopback);
    RUN(test_event_descriptor);
    if (failed) SAY("LEBIRUN-TEST COMPLETE FAIL\n");
    else SAY("LEBIRUN-TEST COMPLETE PASS\n");
    CALL1(REBOOT, POWER_CMD_SHUTDOWN);
    SAY("LEBIRUN-TEST FAIL shutdown returned\n");
    __builtin_trap();
}
