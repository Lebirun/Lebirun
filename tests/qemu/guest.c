#include <stddef.h>
#include <stdint.h>

#include <lebirun/power.h>
#include <lebirun/timekeeping.h>
#include <lebirun/tty.h>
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
    MAP_FIXED_NOREPLACE = 0x100000,
    POLLIN = 1,
    AF_UNIX = 1,
    AF_INET = 2,
    SOCK_STREAM = 1,
    SOCK_DGRAM = 2,
    SOCK_NONBLOCK = 0x800,
    EXEC_INHERITED_FD = 40,
    EXEC_CLOEXEC_FD = 41
};

struct poll_fd {
    int fd;
    short events;
    short returned;
};

struct ipv4_socket_address {
    uint16_t family;
    uint16_t port;
    uint8_t address[4];
    uint8_t padding[8];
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

static int test_squashfs(void)
{
    char buffer[4];
    long fd;

    fd = CALL3(VFS_OPEN, "/fixture", VFS_O_RDONLY, 0);
    CHECK(fd >= 0);
    CHECK(CALL3(READ, fd, buffer, sizeof(buffer)) == sizeof(buffer));
    CHECK(buffer[0] == 'l' && buffer[1] == 'e' && buffer[2] == 'b' && buffer[3] == '\n');
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    return 0;
}

static int test_procfs(void)
{
    char buffer[4];
    long fd;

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

    SAY("LEBIRUN-TEST STEP mount /dev/sr0\n");
    CHECK(CALL6(VFS_MOUNT, "/dev/sr0", "/mnt/iso", "iso9660", VFS_MS_RDONLY, 0, 0) == 0);
    SAY("LEBIRUN-TEST STEP open ISO fixture\n");
    fd = CALL3(VFS_OPEN, "/mnt/iso/probe.txt", VFS_O_RDONLY, 0);
    CHECK(fd >= 0);
    SAY("LEBIRUN-TEST STEP read ISO fixture\n");
    CHECK(CALL3(READ, fd, data, sizeof(data) - 1) == sizeof(data) - 1);
    data[8] = '\0';
    CHECK(string_equal(data, "optical\n"));
    CHECK(CALL3(READ, fd, data, 1) == 0);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    SAY("LEBIRUN-TEST STEP unmount ISO\n");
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

static int test_installed_ext4_root(void)
{
    const char marker[] = "installed root\n";
    const char payload[] = "installed-persisted\n";
    char data[sizeof(payload)];
    long fd;

    fd = CALL3(VFS_OPEN, "/installed-fixture", VFS_O_RDONLY, 0);
    CHECK(fd >= 0);
    CHECK(CALL3(READ, fd, data, sizeof(data) - 1) == sizeof(marker) - 1);
    data[sizeof(marker) - 1] = '\0';
    CHECK(string_equal(data, marker));
    CHECK(CALL1(VFS_CLOSE, fd) == 0);

    fd = CALL3(VFS_OPEN, "/persist.tmp", VFS_O_CREAT | VFS_O_EXCL | VFS_O_WRONLY, 0600);
    CHECK(fd >= 0);
    CHECK(CALL3(WRITE, fd, payload, sizeof(payload) - 1) == sizeof(payload) - 1);
    CHECK(CALL1(FSYNC, fd) == 0);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL2(RENAME, "/persist.tmp", "/persisted") == 0);
    CHECK(CALL3(VFS_OPEN, "/persist.tmp", VFS_O_RDONLY, 0) == -2);
    fd = CALL3(VFS_OPEN, "/persisted", VFS_O_RDONLY, 0);
    CHECK(fd >= 0);
    CHECK(CALL3(READ, fd, data, sizeof(data) - 1) == sizeof(payload) - 1);
    data[sizeof(data) - 1] = '\0';
    CHECK(string_equal(data, payload));
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL0(SYNC) == 0);
    return 0;
}

static int test_nvme_raw_io(void)
{
    const char expected[] = "nvme-input\n";
    const char output[] = "nvme-output\n";
    char data[sizeof(expected)];
    long fd;

    fd = CALL3(VFS_OPEN, "/dev/nvme0n1", VFS_O_RDWR, 0);
    CHECK(fd >= 0);
    CHECK(CALL3(LSEEK, fd, 1024, 0) == 1024);
    CHECK(CALL3(READ, fd, data, sizeof(data) - 1) == sizeof(data) - 1);
    data[sizeof(data) - 1] = '\0';
    CHECK(string_equal(data, expected));
    CHECK(CALL3(LSEEK, fd, 1536, 0) == 1536);
    CHECK(CALL3(WRITE, fd, output, sizeof(output) - 1) == sizeof(output) - 1);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    return 0;
}

static int test_usb_fat_io(void)
{
    const char expected[] = "usb-input\n";
    const char output[] = "usb-output\n";
    char data[sizeof(expected)];
    long fd;

    CHECK(CALL6(VFS_MOUNT, "/dev/sdb", "/mnt/fat", "fat", 0, 0, 0) == 0);
    fd = CALL3(VFS_OPEN, "/mnt/fat/input.txt", VFS_O_RDONLY, 0);
    CHECK(fd >= 0);
    CHECK(CALL3(READ, fd, data, sizeof(data) - 1) == sizeof(data) - 1);
    data[sizeof(data) - 1] = '\0';
    CHECK(string_equal(data, expected));
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    fd = CALL3(VFS_OPEN, "/mnt/fat/output.txt", VFS_O_CREAT | VFS_O_EXCL | VFS_O_WRONLY, 0600);
    CHECK(fd >= 0);
    CHECK(CALL3(WRITE, fd, output, sizeof(output) - 1) == sizeof(output) - 1);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL1(VFS_UMOUNT, "/mnt/fat") == 0);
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

static int test_punch_hole_updates_shared_mapping(void)
{
    enum { KEEP_SIZE = 1, PUNCH_HOLE = 2 };
    const char path[] = "/tmp/punch-hole";
    volatile unsigned char *region;
    unsigned char data[128];
    long fd;
    long address;
    int i;

    fd = CALL3(VFS_OPEN, path, VFS_O_CREAT | VFS_O_EXCL | VFS_O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(CALL2(FTRUNCATE, fd, 3 * PAGE_BYTES) == 0);
    CHECK(CALL6(PWRITE64, fd, "l", 1, PAGE_BYTES - 1, 0, 0) == 1);
    for (i = 0; i < (int)sizeof(data); i++) data[i] = 'm';
    CHECK(CALL6(PWRITE64, fd, data, sizeof(data), PAGE_BYTES, 0, 0) == sizeof(data));
    CHECK(CALL6(PWRITE64, fd, "r", 1, 2 * PAGE_BYTES, 0, 0) == 1);
    address = CALL6(MMAP2, 0, 3 * PAGE_BYTES, 1, MAP_SHARED, fd, 0);
    CHECK(address > 0);
    region = (volatile unsigned char *)address;
    CHECK(region[PAGE_BYTES - 1] == 'l' && region[PAGE_BYTES] == 'm');
    CHECK(region[2 * PAGE_BYTES] == 'r');
    CHECK(CALL6(FALLOCATE, fd, PUNCH_HOLE, PAGE_BYTES, PAGE_BYTES, 0, 0) == -22);
    CHECK(region[PAGE_BYTES] == 'm');
    CHECK(CALL6(FALLOCATE, fd, KEEP_SIZE | PUNCH_HOLE, PAGE_BYTES, PAGE_BYTES, 0, 0) == 0);
    CHECK(CALL3(LSEEK, fd, 0, 2) == 3 * PAGE_BYTES);
    CHECK(CALL6(PREAD64, fd, data, sizeof(data), PAGE_BYTES, 0, 0) == sizeof(data));
    for (i = 0; i < (int)sizeof(data); i++) CHECK(data[i] == 0);
    for (i = PAGE_BYTES; i < 2 * PAGE_BYTES; i++) CHECK(region[i] == 0);
    CHECK(region[PAGE_BYTES - 1] == 'l' && region[2 * PAGE_BYTES] == 'r');
    CHECK(CALL2(MUNMAP, region, 3 * PAGE_BYTES) == 0);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL1(VFS_UNLINK, path) == 0);
    return 0;
}

static int test_directory_iteration_and_links(void)
{
    struct __attribute__((packed)) {
        uint64_t inode;
        int64_t next;
        uint16_t length;
        uint8_t type;
        char name[];
    } *entry;
    char buffer[96];
    long bytes;
    long fd;
    long pos;
    size_t i;
    unsigned seen = 0;

    CHECK(CALL2(VFS_MKDIR, "/tmp/test-dir", 0700) == 0);
    fd = CALL3(VFS_OPEN, "/tmp/test-dir/original", VFS_O_CREAT | VFS_O_EXCL | VFS_O_WRONLY, 0600);
    CHECK(fd >= 0);
    CHECK(CALL3(WRITE, fd, "x", 1) == 1 && CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL2(LINK, "/tmp/test-dir/original", "/tmp/test-dir/hard") == 0);
    CHECK(CALL2(SYMLINK, "hard", "/tmp/test-dir/sym") == 0);
    CHECK(CALL1(VFS_UNLINK, "/tmp/test-dir/original") == 0);
    fd = CALL3(VFS_OPEN, "/tmp/test-dir/sym", VFS_O_RDONLY, 0);
    CHECK(fd >= 0);
    CHECK(CALL3(READ, fd, buffer, 1) == 1 && buffer[0] == 'x');
    CHECK(CALL1(VFS_CLOSE, fd) == 0);

    fd = CALL3(VFS_OPEN, "/tmp/test-dir", VFS_O_DIRECTORY, 0);
    CHECK(fd >= 0);
    do {
        bytes = CALL3(GETDENTS64, fd, buffer, sizeof(buffer));
        CHECK(bytes >= 0 && (size_t)bytes <= sizeof(buffer));
        for (pos = 0; pos < bytes; pos += entry->length) {
            entry = (void *)(buffer + pos);
            CHECK(bytes - pos > (long)sizeof(*entry));
            CHECK(entry->length > sizeof(*entry) && entry->length <= bytes - pos);
            for (i = 0; i < entry->length - sizeof(*entry) && entry->name[i]; i++) {}
            CHECK(i < entry->length - sizeof(*entry));
            CHECK(!string_equal(entry->name, "original"));
            if (string_equal(entry->name, "hard")) {
                CHECK(!(seen & 1));
                seen |= 1;
            } else if (string_equal(entry->name, "sym")) {
                CHECK(!(seen & 2));
                seen |= 2;
            }
        }
    } while (bytes);
    CHECK(seen == 3 && CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL1(VFS_UNLINK, "/tmp/test-dir/sym") == 0);
    CHECK(CALL1(VFS_UNLINK, "/tmp/test-dir/hard") == 0);
    CHECK(CALL3(UNLINKAT, -100, "/tmp/test-dir", 0x200) == 0);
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

static int test_pty_canonical_io(void)
{
    struct termios mode;
    struct winsize size = {30, 100, 0, 0};
    struct winsize observed;
    struct poll_fd ready;
    char path[24] = "/dev/pts/";
    char digits[10];
    char data[2];
    long master;
    long slave;
    int number;
    int unlock = 0;
    size_t i = 9;
    size_t count = 0;

    master = CALL3(VFS_OPEN, "/dev/ptmx", VFS_O_RDWR | VFS_O_NOCTTY | VFS_O_NONBLOCK, 0);
    CHECK(master >= 0);
    CHECK(CALL3(IOCTL, master, TIOCGPTN, &number) == 0 && number >= 0);
    do {
        digits[count++] = '0' + number % 10;
        number /= 10;
    } while (number);
    while (count) path[i++] = digits[--count];
    path[i] = '\0';
    CHECK(CALL3(IOCTL, master, TIOCSPTLCK, &unlock) == 0);
    slave = CALL3(VFS_OPEN, path, VFS_O_RDWR | VFS_O_NOCTTY | VFS_O_NONBLOCK, 0);
    CHECK(slave >= 0);
    CHECK(CALL3(IOCTL, slave, TCGETS, &mode) == 0);
    mode.c_lflag = (mode.c_lflag | ICANON) & ~ECHO;
    CHECK(CALL3(IOCTL, slave, TCSETS, &mode) == 0);
    CHECK(CALL3(IOCTL, master, TIOCSWINSZ, &size) == 0);
    CHECK(CALL3(IOCTL, slave, TIOCGWINSZ, &observed) == 0);
    CHECK(observed.ws_row == 30 && observed.ws_col == 100);
    ready.fd = (int)slave;
    ready.events = POLLIN;
    CHECK(CALL3(WRITE, master, "p", 1) == 1);
    CHECK(CALL3(POLL, &ready, 1, 0) == 0);
    CHECK(CALL3(WRITE, master, "\n", 1) == 1);
    CHECK(CALL3(POLL, &ready, 1, 0) == 1 && (ready.returned & POLLIN));
    CHECK(CALL3(READ, slave, data, sizeof(data)) == sizeof(data));
    CHECK(data[0] == 'p' && data[1] == '\n');
    CHECK(CALL3(WRITE, slave, "r", 1) == 1);
    CHECK(CALL3(READ, master, data, 1) == 1 && data[0] == 'r');
    CHECK(CALL1(VFS_CLOSE, slave) == 0 && CALL1(VFS_CLOSE, master) == 0);
    return 0;
}

static int test_flock_survives_duplicate_close(void)
{
    const char path[] = "/tmp/flock-lifetime";
    long owner;
    long copy;
    long contender;

    owner = CALL3(VFS_OPEN, path, VFS_O_CREAT | VFS_O_EXCL | VFS_O_RDWR, 0600);
    contender = CALL3(VFS_OPEN, path, VFS_O_RDWR, 0);
    CHECK(owner >= 0 && contender >= 0);
    CHECK(CALL2(FLOCK, owner, 2 | 4) == 0);
    copy = CALL1(DUP, owner);
    CHECK(copy >= 0 && CALL1(VFS_CLOSE, owner) == 0);
    CHECK(CALL2(FLOCK, contender, 2 | 4) == -11);
    CHECK(CALL1(VFS_CLOSE, copy) == 0);
    CHECK(CALL2(FLOCK, contender, 2 | 4) == 0);
    CHECK(CALL1(VFS_CLOSE, contender) == 0 && CALL1(VFS_UNLINK, path) == 0);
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

static int test_concurrent_file_append(void)
{
    enum { WRITERS = 4, WRITES = 64, RECORD_SIZE = 64 };
    const char path[] = "/tmp/concurrent-append";
    unsigned char record[RECORD_SIZE];
    int next_record[WRITERS] = {0};
    long children[WRITERS];
    long bytes;
    long fd;
    int start[2];
    int status;
    int writer;
    int i;
    int j;

    fd = CALL3(VFS_OPEN, path, VFS_O_CREAT | VFS_O_EXCL | VFS_O_RDONLY, 0600);
    CHECK(fd >= 0);
    CHECK(CALL1(PIPE, start) == 0);
    for (writer = 0; writer < WRITERS; writer++) {
        children[writer] = CALL0(FORK);
        if (children[writer] == 0) {
            CALL1(VFS_CLOSE, start[1]);
            CALL1(VFS_CLOSE, fd);
            fd = CALL3(VFS_OPEN, path, VFS_O_APPEND | VFS_O_WRONLY, 0);
            if (fd < 0 || CALL3(READ, start[0], record, 1) != 1) CALL1(EXIT, 1);
            for (j = 0; j < RECORD_SIZE; j++) record[j] = (unsigned char)('a' + writer);
            for (i = 0; i < WRITES; i++) {
                record[1] = (unsigned char)i;
                if (CALL3(WRITE, fd, record, sizeof(record)) != sizeof(record)) CALL1(EXIT, 2);
            }
            CALL1(EXIT, CALL1(VFS_CLOSE, fd) != 0);
            __builtin_trap();
        }
        CHECK(children[writer] > 1);
    }
    CHECK(CALL1(VFS_CLOSE, start[0]) == 0);
    for (writer = 0; writer < WRITERS; writer++) record[writer] = 's';
    CHECK(CALL3(WRITE, start[1], record, WRITERS) == WRITERS);
    CHECK(CALL1(VFS_CLOSE, start[1]) == 0);
    for (writer = 0; writer < WRITERS; writer++)
        CHECK(wait_for_child(children[writer], &status) == children[writer] && status == 0);
    for (i = 0; i < WRITERS * WRITES; i++) {
        bytes = CALL3(READ, fd, record, sizeof(record));
        CHECK(bytes == sizeof(record));
        writer = record[0] - 'a';
        CHECK(writer >= 0 && writer < WRITERS);
        CHECK(record[1] == next_record[writer]++);
        for (j = 2; j < RECORD_SIZE; j++) CHECK(record[j] == record[0]);
    }
    CHECK(CALL3(READ, fd, record, 1) == 0);
    for (writer = 0; writer < WRITERS; writer++) CHECK(next_record[writer] == WRITES);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL1(VFS_UNLINK, path) == 0);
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
    long fd;
    long waited;
    int status;

    fd = CALL2(MEMFD_CREATE, "exec-fixture", 0);
    CHECK(fd >= 0);
    CHECK(CALL3(WRITE, fd, "x", 1) == 1 && CALL3(LSEEK, fd, 0, 0) == 0);
    CHECK(CALL2(DUP2, fd, EXEC_INHERITED_FD) == EXEC_INHERITED_FD);
    CHECK(CALL2(DUP2, fd, EXEC_CLOEXEC_FD) == EXEC_CLOEXEC_FD);
    CHECK(CALL3(FCNTL, EXEC_CLOEXEC_FD, 2, 1) == 0);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    child = CALL0(FORK);
    if (child == 0) {
        if (CALL3(FCNTL, EXEC_INHERITED_FD, 1, 0) != 0 ||
            CALL3(FCNTL, EXEC_CLOEXEC_FD, 1, 0) != 1) {
            SAY("LEBIRUN-TEST CHECK fork did not preserve descriptor flags\n");
            CALL1(EXIT, 1);
        }
        CALL3(EXECVE, args[0], args, env);
        SAY("LEBIRUN-TEST CHECK execve returned\n");
        CALL1(EXIT, 127);
        __builtin_trap();
    }
    CHECK(child > 1);
    waited = wait_for_child(child, &status);
    CHECK(CALL3(FCNTL, EXEC_CLOEXEC_FD, 1, 0) == 1);
    CHECK(CALL1(VFS_CLOSE, EXEC_INHERITED_FD) == 0);
    CHECK(CALL1(VFS_CLOSE, EXEC_CLOEXEC_FD) == 0);
    CHECK(waited == child && status == (41 << 8));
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

static int test_shared_futex_wakeup(void)
{
    const struct { long seconds, nanoseconds; } timeout = {2, 0};
    int *word;
    long address;
    long child;
    long result;
    int attempts;
    int status;

    address = CALL6(MMAP2, 0, PAGE_BYTES, PROT_RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(address > 0);
    word = (int *)address;
    *word = 27;
    CHECK(CALL6(FUTEX, word, 0, 0, &timeout, 0, 0) == -11);
    child = CALL0(FORK);
    if (child == 0) {
        result = CALL6(FUTEX, word, 0, 27, &timeout, 0, 0);
        CALL1(EXIT, result != 0);
        __builtin_trap();
    }
    CHECK(child > 1);
    for (attempts = 0; attempts < 100; attempts++) {
        result = CALL3(FUTEX, word, 1, 1);
        CHECK(result >= 0);
        if (result != 0) break;
        CALL1(SLEEP, 10);
    }
    CHECK(result == 1);
    CHECK(wait_for_child(child, &status) == child && status == 0);
    CHECK(CALL3(FUTEX, word, 1, 1) == 0);
    CHECK(CALL2(MUNMAP, word, PAGE_BYTES) == 0);
    return 0;
}

static int test_sysv_shm_removed_lifetime(void)
{
    const int key = 0x4c45;
    volatile unsigned char *region;
    long segment;
    long address;
    long child;
    int status;

    segment = CALL3(SHMGET, key, PAGE_BYTES, 01000 | 02000 | 0600);
    CHECK(segment >= 0);
    CHECK(CALL3(SHMGET, key, PAGE_BYTES, 0) == segment);
    address = CALL3(SHMAT, segment, 0, 0);
    CHECK(address > 0);
    region = (volatile unsigned char *)address;
    CHECK(region[0] == 0);
    region[0] = 11;
    CHECK(CALL3(SHMCTL, segment, 0, 0) == 0);
    CHECK(CALL3(SHMGET, key, PAGE_BYTES, 0) == -2);
    CHECK(CALL3(SHMAT, segment, 0, 0) == -22);
    child = CALL0(FORK);
    if (child == 0) {
        if (region[0] != 11) CALL1(EXIT, 1);
        region[0] = 22;
        CALL1(EXIT, CALL1(SHMDT, region) != 0);
        __builtin_trap();
    }
    CHECK(child > 1);
    CHECK(wait_for_child(child, &status) == child && status == 0);
    CHECK(region[0] == 22 && CALL1(SHMDT, region) == 0);
    CHECK(CALL3(SHMCTL, segment, 0, 0) == -22);
    return 0;
}

static int test_copy_on_write_reclaim_race(void)
{
    enum { PAGES = 64, WORKERS = 3, ROUNDS = 4 };
    volatile unsigned char *region;
    long address;
    long children[WORKERS];
    int start[2];
    int status;
    int round;
    int worker;
    int page;
    char token;

    address = CALL6(MMAP2, 0, PAGES * PAGE_BYTES, PROT_RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(address > 0);
    region = (volatile unsigned char *)address;
    for (round = 0; round < ROUNDS; round++) {
        for (page = 0; page < PAGES; page++) region[page * PAGE_BYTES] = 5;
        CHECK(CALL1(PIPE, start) == 0);
        for (worker = 0; worker < WORKERS; worker++) {
            children[worker] = CALL0(FORK);
            if (children[worker] == 0) {
                CALL1(VFS_CLOSE, start[1]);
                if (CALL3(READ, start[0], &token, 1) != 1) CALL1(EXIT, 1);
                for (page = 0; page < PAGES; page++) {
                    if (region[page * PAGE_BYTES] != 5) CALL1(EXIT, 2);
                    region[page * PAGE_BYTES] = (unsigned char)(worker + 20);
                }
                if (CALL3(MADVISE, region, PAGE_BYTES, 4) != 0 ||
                    region[0] != 0 || region[PAGE_BYTES] != worker + 20)
                    CALL1(EXIT, 3);
                CALL1(EXIT, 0);
                __builtin_trap();
            }
            CHECK(children[worker] > 1);
        }
        CHECK(CALL1(VFS_CLOSE, start[0]) == 0);
        CHECK(CALL3(WRITE, start[1], "go!", WORKERS) == WORKERS);
        CHECK(CALL1(VFS_CLOSE, start[1]) == 0);
        for (page = 0; page < PAGES; page++) region[page * PAGE_BYTES] = 9;
        for (worker = 0; worker < WORKERS; worker++)
            CHECK(wait_for_child(children[worker], &status) == children[worker] && status == 0);
        for (page = 0; page < PAGES; page++) CHECK(region[page * PAGE_BYTES] == 9);
    }
    CHECK(CALL2(MUNMAP, region, PAGES * PAGE_BYTES) == 0);
    return 0;
}

static int test_file_refault_during_truncate(void)
{
    enum { ROUNDS = 64 };
    const char path[] = "/tmp/refault-truncate";
    volatile unsigned char *region;
    int start[2];
    int status;
    int i;
    char token;
    long address;
    long child;
    long fd;

    fd = CALL3(VFS_OPEN, path, VFS_O_CREAT | VFS_O_EXCL | VFS_O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(CALL3(WRITE, fd, "x", 1) == 1 && CALL2(FTRUNCATE, fd, 2 * PAGE_BYTES) == 0);
    address = CALL6(MMAP2, 0, 2 * PAGE_BYTES, 1, MAP_SHARED, fd, 0);
    CHECK(address > 0);
    region = (volatile unsigned char *)address;
    CHECK(CALL1(PIPE, start) == 0);
    child = CALL0(FORK);
    if (child == 0) {
        CALL1(VFS_CLOSE, start[1]);
        if (CALL3(READ, start[0], &token, 1) != 1) CALL1(EXIT, 1);
        for (i = 0; i < ROUNDS; i++) {
            if (CALL3(MADVISE, region, PAGE_BYTES, 4) != 0 || region[0] != 'x')
                CALL1(EXIT, 2);
            CALL0(YIELD);
        }
        CALL1(EXIT, 0);
        __builtin_trap();
    }
    CHECK(child > 1 && CALL1(VFS_CLOSE, start[0]) == 0);
    CHECK(CALL3(WRITE, start[1], "g", 1) == 1 && CALL1(VFS_CLOSE, start[1]) == 0);
    for (i = 0; i < ROUNDS; i++) {
        CHECK(CALL2(FTRUNCATE, fd, PAGE_BYTES) == 0);
        CHECK(CALL2(FTRUNCATE, fd, 2 * PAGE_BYTES) == 0);
        CHECK(CALL6(PWRITE64, fd, "t", 1, PAGE_BYTES, 0, 0) == 1);
        CALL0(YIELD);
    }
    CHECK(wait_for_child(child, &status) == child && status == 0);
    CHECK(region[0] == 'x' && region[PAGE_BYTES] == 't');
    CHECK(CALL2(MUNMAP, region, 2 * PAGE_BYTES) == 0);
    CHECK(CALL1(VFS_CLOSE, fd) == 0 && CALL1(VFS_UNLINK, path) == 0);
    return 0;
}

static int remap_middle_page(volatile unsigned char *region, unsigned char value)
{
    volatile unsigned char *middle = region + PAGE_BYTES;
    const int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE;
    int cycle;

    middle[0] = value;
    for (cycle = 0; cycle < 32; cycle++) {
        CHECK(CALL6(MMAP2, middle, PAGE_BYTES, PROT_RW, flags, -1, 0) == -17);
        CHECK(middle[0] == value);
        CHECK(CALL2(MUNMAP, middle, PAGE_BYTES) == 0);
        CHECK(CALL6(MMAP2, middle, PAGE_BYTES, PROT_RW, flags, -1, 0) == (long)middle);
        CHECK(middle[0] == 0 && middle[PAGE_BYTES - 1] == 0);
        middle[0] = value;
        CALL0(YIELD);
        CHECK(middle[0] == value);
        CHECK(region[0] == 41 && region[2 * PAGE_BYTES] == 71);
    }
    return 0;
}

static int test_address_reuse_in_forked_processes(void)
{
    volatile unsigned char *region;
    long address;
    long child;
    int result;
    int status;

    address = CALL6(MMAP2, 0, 3 * PAGE_BYTES, PROT_RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(address > 0);
    region = (volatile unsigned char *)address;
    region[0] = 41;
    region[PAGE_BYTES] = 51;
    region[2 * PAGE_BYTES] = 71;
    child = CALL0(FORK);
    if (child == 0) {
        result = remap_middle_page(region, 61);
        CALL1(EXIT, result);
        __builtin_trap();
    }
    CHECK(child > 1);
    result = remap_middle_page(region, 81);
    CHECK(wait_for_child(child, &status) == child && status == 0);
    CHECK(result == 0 && region[PAGE_BYTES] == 81);
    CHECK(CALL2(MUNMAP, region, 3 * PAGE_BYTES) == 0);
    return 0;
}

static int test_mapping_resize_and_protection(void)
{
    volatile unsigned char *page;
    long address;
    long child;
    int status;

    address = CALL6(MMAP2, 0, PAGE_BYTES, PROT_RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(address > 0);
    page = (volatile unsigned char *)address;
    page[0] = 17;
    page[PAGE_BYTES - 1] = 91;
    address = CALL6(MREMAP, page, PAGE_BYTES, 2 * PAGE_BYTES, 1, 0, 0);
    CHECK(address > 0);
    page = (volatile unsigned char *)address;
    CHECK(page[0] == 17 && page[PAGE_BYTES - 1] == 91 && page[PAGE_BYTES] == 0);
    page[PAGE_BYTES] = 18;
    CHECK(CALL3(MPROTECT, page + PAGE_BYTES, PAGE_BYTES, 1) == 0);
    child = CALL0(FORK);
    if (child == 0) {
        page[PAGE_BYTES] = 19;
        CALL1(EXIT, 0);
        __builtin_trap();
    }
    CHECK(child > 1);
    CHECK(wait_for_child(child, &status) == child && (status & 0x7f) == 11);
    CHECK(page[PAGE_BYTES] == 18);
    CHECK(CALL2(MUNMAP, page, 2 * PAGE_BYTES) == 0);
    return 0;
}

static int test_random_device_and_syscall(void)
{
    unsigned char data[514];
    unsigned i;
    unsigned changed = 0;
    long fd;

    for (i = 0; i < sizeof(data); i++) data[i] = 0x5a;
    CHECK(CALL3(GETRANDOM, data + 1, sizeof(data) - 2, 4) == -22);
    CHECK(CALL3(GETRANDOM, data + 1, sizeof(data) - 2, 0) == sizeof(data) - 2);
    CHECK(data[0] == 0x5a && data[sizeof(data) - 1] == 0x5a);
    for (i = 1; i < sizeof(data) - 1; i++)
        if (data[i] != 0x5a) changed |= i <= 256 ? 1 : 2;
    CHECK(changed == 3);
    fd = CALL3(VFS_OPEN, "/dev/urandom", VFS_O_RDONLY, 0);
    CHECK(fd >= 0);
    CHECK(CALL3(READ, fd, data, sizeof(data)) == sizeof(data));
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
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

static int test_scheduler_cpu_affinity(void)
{
    uint64_t original;
    uint64_t allowed;
    uint64_t observed;
    unsigned cpu;
    unsigned target;
    long child;
    int status;
    int tries;

    CHECK(CALL3(SCHED_GETAFFINITY, 0, sizeof(original), &original) == sizeof(original));
    CHECK(original == 1 || original == 15);
    if (original == 1) SAY("LEBIRUN-TEST CPUS 1\n");
    else SAY("LEBIRUN-TEST CPUS 4\n");
    target = original == 1 ? 0 : 1;
    allowed = 1ULL << target;
    child = CALL0(FORK);
    if (child == 0) {
        if (CALL3(SCHED_SETAFFINITY, 0, sizeof(allowed), &allowed) != 0 ||
            CALL3(SCHED_GETAFFINITY, 0, sizeof(observed), &observed) != sizeof(observed) ||
            observed != allowed)
            CALL1(EXIT, 1);
        for (tries = 0; tries < 100; tries++) {
            if (CALL1(GETCPU, &cpu) == 0 && cpu == target) CALL1(EXIT, 0);
            CALL1(SLEEP, 10);
        }
        CALL1(EXIT, 2);
        __builtin_trap();
    }
    CHECK(child > 1);
    CHECK(wait_for_child(child, &status) == child && status == 0);
    CHECK(CALL3(SCHED_GETAFFINITY, 0, sizeof(observed), &observed) == sizeof(observed));
    CHECK(observed == original);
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

static long resident_pages(void)
{
    char data[64];
    long fd;
    long bytes;
    long pages;
    long i;

    fd = CALL3(VFS_OPEN, "/proc/self/statm", VFS_O_RDONLY, 0);
    if (fd < 0) return fd;
    bytes = CALL3(READ, fd, data, sizeof(data));
    if (CALL1(VFS_CLOSE, fd) != 0 || bytes <= 0 || (size_t)bytes > sizeof(data)) return -1;
    i = 0;
    while (i < bytes && data[i] >= '0' && data[i] <= '9') i++;
    if (i == 0 || i + 1 >= bytes || data[i] != ' ') return -1;
    pages = 0;
    for (i++; i < bytes && data[i] >= '0' && data[i] <= '9'; i++)
        pages = pages * 10 + data[i] - '0';
    return pages ? pages : -1;
}

static int test_resident_pages_reclaimed_after_unmap(void)
{
    enum { NUM_PAGES = 64 };
    volatile unsigned char *region;
    long address;
    long base;
    long resident;
    long released;
    int cycle;
    int i;

    for (cycle = 0; cycle < 2; cycle++) {
        base = resident_pages();
        CHECK(base > 0);
        address = CALL6(MMAP2, 0, NUM_PAGES * PAGE_BYTES, PROT_RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(address > 0);
        region = (volatile unsigned char *)address;
        for (i = 0; i < NUM_PAGES; i++) {
            CHECK(region[i * PAGE_BYTES] == 0);
            region[i * PAGE_BYTES] = 1;
        }
        resident = resident_pages();
        CHECK(CALL2(MUNMAP, region, NUM_PAGES * PAGE_BYTES) == 0);
        released = resident_pages();
        CHECK(resident >= base + NUM_PAGES && released > 0 && released < resident);
        if (cycle == 1) CHECK(released == base);
    }
    return 0;
}

static int test_page_residency_across_vma_split(void)
{
    enum { PAGES = 70, DISCARDED = 65, HOLE = 64, MADV_DONTNEED = 4 };
    volatile unsigned char *region;
    unsigned char residency[PAGES];
    long address;
    int i;

    address = CALL6(MMAP2, 0, PAGES * PAGE_BYTES, PROT_RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(address > 0);
    region = (volatile unsigned char *)address;
    region[0] = 3;
    region[DISCARDED * PAGE_BYTES] = 4;
    region[(PAGES - 1) * PAGE_BYTES] = 5;
    CHECK(CALL3(MINCORE, region, PAGES * PAGE_BYTES, residency) == 0);
    for (i = 0; i < PAGES; i++)
        CHECK(residency[i] == (i == 0 || i == DISCARDED || i == PAGES - 1));
    CHECK(CALL3(MADVISE, region + DISCARDED * PAGE_BYTES, PAGE_BYTES, MADV_DONTNEED) == 0);
    CHECK(CALL2(MUNMAP, region + HOLE * PAGE_BYTES, PAGE_BYTES) == 0);
    residency[0] = 0xff;
    CHECK(CALL3(MINCORE, region, PAGES * PAGE_BYTES, residency) == -12);
    CHECK(residency[0] == 0xff);
    CHECK(CALL3(MINCORE, region, HOLE * PAGE_BYTES, residency) == 0 && residency[0] == 1);
    CHECK(CALL3(MINCORE, region + DISCARDED * PAGE_BYTES,
                (PAGES - DISCARDED) * PAGE_BYTES, residency) == 0);
    CHECK(residency[0] == 0 && residency[PAGES - DISCARDED - 1] == 1);
    CHECK(region[0] == 3 && region[DISCARDED * PAGE_BYTES] == 0);
    CHECK(region[(PAGES - 1) * PAGE_BYTES] == 5);
    CHECK(CALL2(MUNMAP, region, PAGES * PAGE_BYTES) == 0);
    return 0;
}

static int test_map_failure_at_address_space_limit(void)
{
    const uint64_t budget = 8 * 1024 * 1024;
    struct {
        uint64_t current;
        uint64_t maximum;
    } original, limit;
    volatile unsigned char *region;
    long address;
    long child;
    int status;
    int result;

    CHECK(CALL2(GETRLIMIT, 9, &original) == 0);
    child = CALL0(FORK);
    if (child == 0) {
        result = 1;
        limit.current = budget;
        limit.maximum = original.maximum;
        if (CALL2(SETRLIMIT, 9, &limit) == 0) {
            address = CALL6(MMAP2, 0, PAGE_BYTES, PROT_RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (address > 0) {
                region = (volatile unsigned char *)address;
                region[0] = 37;
                if (CALL6(MREMAP, region, PAGE_BYTES, budget, 1, 0, 0) == -12 &&
                    CALL6(MMAP2, 0, budget, PROT_RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == -12 &&
                    region[0] == 37 && CALL2(MUNMAP, region, PAGE_BYTES) == 0)
                    result = 0;
            }
        }
        CALL1(EXIT, result);
        __builtin_trap();
    }
    CHECK(child > 1 && wait_for_child(child, &status) == child && status == 0);
    CHECK(CALL2(GETRLIMIT, 9, &limit) == 0);
    CHECK(limit.current == original.current && limit.maximum == original.maximum);
    return 0;
}

static long physical_memory_free(void)
{
    struct {
        uint64_t uptime_and_load[4];
        uint64_t total;
        uint64_t free;
        uint64_t other_memory[4];
        uint16_t processes;
        uint64_t high_memory[2];
        uint32_t mem_unit;
    } info;

    if (CALL1(SYSINFO, &info) != 0 || info.mem_unit != 1 || info.free > info.total)
        return -1;
    return (long)info.free;
}

static int test_parallel_memory_pressure_and_reclaim(void)
{
    enum { WORKERS = 4, ALLOCATION = 16 * 1024 * 1024 };
    const long half_working_set = WORKERS * ALLOCATION / 2;
    volatile unsigned char *memory;
    long children[WORKERS];
    long initial;
    long peak;
    long reclaimed;
    long address;
    long bytes;
    struct poll_fd progress;
    int ready[2];
    int release[2];
    int status;
    int worker;
    int offset;
    int tries;
    char token;

    initial = physical_memory_free();
    CHECK(initial > WORKERS * ALLOCATION);
    CHECK(CALL1(PIPE, ready) == 0 && CALL1(PIPE, release) == 0);
    for (worker = 0; worker < WORKERS; worker++) {
        children[worker] = CALL0(FORK);
        if (children[worker] == 0) {
            CALL1(VFS_CLOSE, ready[0]);
            CALL1(VFS_CLOSE, release[1]);
            address = CALL6(MMAP2, 0, ALLOCATION, PROT_RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (address <= 0) CALL1(EXIT, 1);
            memory = (volatile unsigned char *)address;
            for (offset = 0; offset < ALLOCATION; offset += PAGE_BYTES) {
                if (memory[offset] != 0) CALL1(EXIT, 2);
                memory[offset] = (unsigned char)(worker + 1);
            }
            if (CALL3(WRITE, ready[1], "r", 1) != 1 || CALL1(VFS_CLOSE, ready[1]) != 0 ||
                CALL3(READ, release[0], &token, 1) != 1)
                CALL1(EXIT, 3);
            for (offset = 0; offset < ALLOCATION; offset += PAGE_BYTES)
                if (memory[offset] != worker + 1) CALL1(EXIT, 4);
            CALL1(EXIT, 0);
            __builtin_trap();
        }
        CHECK(children[worker] > 1);
    }
    CHECK(CALL1(VFS_CLOSE, ready[1]) == 0 && CALL1(VFS_CLOSE, release[0]) == 0);
    progress.fd = ready[0];
    progress.events = POLLIN;
    for (worker = 0; worker < WORKERS; worker++) {
        do {
            bytes = CALL3(POLL, &progress, 1, 15000);
        } while (bytes == ERR_INTERRUPTED);
        if (bytes != 1) break;
        do {
            bytes = CALL3(READ, ready[0], &token, 1);
        } while (bytes == ERR_INTERRUPTED);
        if (bytes != 1 || token != 'r') break;
    }
    peak = physical_memory_free();
    if (worker == WORKERS)
        CHECK(CALL3(WRITE, release[1], "go!!", WORKERS) == WORKERS);
    CHECK(CALL1(VFS_CLOSE, ready[0]) == 0 && CALL1(VFS_CLOSE, release[1]) == 0);
    CHECK(worker == WORKERS);
    for (worker = 0; worker < WORKERS; worker++)
        CHECK(wait_for_child(children[worker], &status) == children[worker] && status == 0);
    CHECK(peak >= 0 && initial - peak >= half_working_set);
    for (tries = 0; tries < 100; tries++) {
        reclaimed = physical_memory_free();
        if (reclaimed - peak >= half_working_set) break;
        CALL1(SLEEP, 10);
    }
    CHECK(reclaimed - peak >= half_working_set);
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
    struct ipv4_socket_address local = {AF_INET, 0, {127, 0, 0, 1}, {0}};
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

static int test_ipv4_tcp_request_reply(void)
{
    struct ipv4_socket_address local = {AF_INET, 0, {127, 0, 0, 1}, {0}};
    struct poll_fd ready;
    uint32_t length = sizeof(local);
    long listener;
    long client;
    long server;
    char byte;

    listener = CALL3(SOCKET, AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(listener >= 0);
    CHECK(CALL3(BIND, listener, &local, sizeof(local)) == 0);
    CHECK(CALL2(LISTEN, listener, 2) == 0);
    CHECK(CALL3(GETSOCKNAME, listener, &local, &length) == 0 && local.port != 0);
    client = CALL3(SOCKET, AF_INET, SOCK_STREAM, 0);
    CHECK(client >= 0 && CALL3(CONNECT, client, &local, length) == 0);
    ready.fd = (int)listener;
    ready.events = POLLIN;
    CHECK(CALL3(POLL, &ready, 1, 2000) == 1 && (ready.returned & POLLIN));
    server = CALL3(ACCEPT, listener, 0, 0);
    CHECK(server >= 0);
    CHECK(CALL6(SENDTO, client, "q", 1, 0, 0, 0) == 1);
    ready.fd = (int)server;
    CHECK(CALL3(POLL, &ready, 1, 2000) == 1 && (ready.returned & POLLIN));
    CHECK(CALL6(RECVFROM, server, &byte, 1, 0, 0, 0) == 1 && byte == 'q');
    CHECK(CALL6(SENDTO, server, "r", 1, 0, 0, 0) == 1);
    ready.fd = (int)client;
    CHECK(CALL3(POLL, &ready, 1, 2000) == 1 && (ready.returned & POLLIN));
    CHECK(CALL6(RECVFROM, client, &byte, 1, 0, 0, 0) == 1 && byte == 'r');
    CHECK(CALL1(VFS_CLOSE, client) == 0);
    CHECK(CALL1(VFS_CLOSE, server) == 0 && CALL1(VFS_CLOSE, listener) == 0);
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

#define RUN_LIVE(test) do { if (!installed) RUN(test); } while (0)
#define RUN_INSTALLED(test) do { if (installed) RUN(test); } while (0)

__attribute__((noreturn, used)) void guest_main(const long *stack)
{
    const char *const *argv = (const char *const *)(stack + 1);
    int failed = 0;
    int installed;
    long marker;
    char inherited;

    if (stack[0] == 2 && string_equal(argv[1], "exec-child")) {
        if (CALL3(READ, EXEC_INHERITED_FD, &inherited, 1) != 1 || inherited != 'x') {
            SAY("LEBIRUN-TEST CHECK inherited descriptor lost its data\n");
            CALL1(EXIT, 1);
        }
        if (CALL3(FCNTL, EXEC_CLOEXEC_FD, 1, 0) != -9) {
            SAY("LEBIRUN-TEST CHECK close-on-exec descriptor remained open\n");
            CALL1(EXIT, 2);
        }
        CALL1(EXIT, 41);
        __builtin_trap();
    }

    marker = CALL3(VFS_OPEN, "/installed-fixture", VFS_O_RDONLY, 0);
    installed = marker >= 0;
    if (installed) CALL1(VFS_CLOSE, marker);
    SAY("\nLEBIRUN-TEST START\n");
    RUN(test_pid_and_credentials);
    RUN(test_procfs);
    RUN_LIVE(test_squashfs);
    RUN_LIVE(test_overlay_copy_up_and_whiteout);
    RUN_INSTALLED(test_installed_ext4_root);
    RUN(test_atapi_iso9660_mount);
    RUN_LIVE(test_sata_partition_ext4_persistence);
    RUN(test_nvme_raw_io);
    RUN(test_usb_fat_io);
    RUN(test_tmpfs_file_lifetime);
    RUN(test_sparse_file_truncate);
    RUN(test_punch_hole_updates_shared_mapping);
    RUN(test_directory_iteration_and_links);
    RUN(test_file_permissions_after_setuid);
    RUN(test_inotify_create_and_delete);
    RUN(test_devfs);
    RUN(test_pty_canonical_io);
    RUN(test_flock_survives_duplicate_close);
    RUN(test_random_device_and_syscall);
    RUN(test_pipe_readiness_and_dup);
    RUN(test_concurrent_pipe_writers);
    RUN(test_concurrent_file_append);
    RUN(test_clock_and_sleep);
    RUN(test_scheduler_cpu_affinity);
    RUN(test_timerfd_epoll_readiness);
    RUN(test_mmu_and_fork);
    RUN(test_anonymous_page_discard);
    RUN(test_resident_pages_reclaimed_after_unmap);
    RUN(test_page_residency_across_vma_split);
    RUN(test_map_failure_at_address_space_limit);
    RUN(test_parallel_memory_pressure_and_reclaim);
    RUN(test_mapping_resize_and_protection);
    RUN(test_exec_and_wait);
    RUN(test_signal_and_reaping);
    RUN(test_file_mapping_writeback);
    RUN(test_concurrent_shared_mapping);
    RUN(test_shared_futex_wakeup);
    RUN(test_sysv_shm_removed_lifetime);
    RUN(test_copy_on_write_reclaim_race);
    RUN(test_file_refault_during_truncate);
    RUN(test_address_reuse_in_forked_processes);
    RUN(test_socket_transport);
    RUN(test_ipv4_udp_loopback);
    RUN(test_ipv4_tcp_request_reply);
    RUN(test_event_descriptor);
    if (failed) SAY("LEBIRUN-TEST COMPLETE FAIL\n");
    else SAY("LEBIRUN-TEST COMPLETE PASS\n");
    CALL1(REBOOT, POWER_CMD_SHUTDOWN);
    SAY("LEBIRUN-TEST FAIL shutdown returned\n");
    __builtin_trap();
}
