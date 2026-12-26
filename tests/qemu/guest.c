#include <stddef.h>
#include <stdint.h>

#include <lebirun/power.h>
#include <lebirun/timekeeping.h>
#include <lebirun/tty.h>
#include <lebirun/vfs.h>

#include "guest-syscall.h"

enum {
    PAGE_BYTES = 4096,
    PROT_RW = 3,
    MAP_SHARED = 1,
    MAP_PRIVATE = 2,
    MAP_ANONYMOUS = 0x20,
    MAP_FIXED_NOREPLACE = 0x100000,
    POLLIN = 1,
    POLLPRI = 2,
    POLLHUP = 16,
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

static int test_smaps_rollup(void)
{
    const char *paths[] = { "/proc/self/smaps_rollup", "/proc/1/smaps_rollup" };
    const char fields[] = "Rss:";
    char buffer[384];
    long fd;
    long count;
    long i;
    int field;
    unsigned int path;

    for (path = 0; path < sizeof(paths) / sizeof(paths[0]); path++) {
        fd = CALL3(VFS_OPEN, paths[path], VFS_O_RDONLY, 0);
        CHECK(fd >= 0);
        count = CALL3(READ, fd, buffer, sizeof(buffer));
        CHECK(count > 0 && count < (long)sizeof(buffer));
        for (i = 0; i + 5 < count && buffer[i] != '\n'; i++) ;
        CHECK(i + 5 < count && buffer[i] == '\n');
        i++;
        for (field = 0; fields[field]; field++)
            CHECK(buffer[i++] == fields[field]);
        while (i < count && buffer[i] == ' ') i++;
        CHECK(i < count && buffer[i] >= '1' && buffer[i] <= '9');
        CHECK(CALL3(READ, fd, buffer, sizeof(buffer)) == 0);
        CHECK(CALL1(VFS_CLOSE, fd) == 0);
    }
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
    CHECK(CALL2(LINK, "/mnt/ext4/persist.tmp", "/mnt/ext4/persist.tmp") == -17);
    CHECK(CALL1(FDATASYNC, fd) == 0);
    CHECK(CALL1(FSYNC, fd) == 0);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL2(RENAME, "/mnt/ext4/persist.tmp", "/mnt/ext4/persisted") == 0);
    CHECK(CALL1(VFS_UMOUNT, "/mnt/ext4") == 0);

    CHECK(CALL6(VFS_MOUNT, "/dev/sda1", "/mnt/ext4", "ext4", VFS_MS_RDONLY, 0, 0) == 0);
    CHECK(CALL3(VFS_OPEN, "/mnt/ext4/persist.tmp", VFS_O_RDONLY, 0) == -2);
    CHECK(CALL3(VFS_OPEN, "/mnt/ext4/persist.tmp", VFS_O_CREAT | VFS_O_WRONLY, 0600) == -30);
    CHECK(CALL3(VFS_OPEN, "/mnt/ext4/persisted", VFS_O_RDWR, 0) == -30);
    CHECK(CALL2(RENAME, "/mnt/ext4/persisted", "/mnt/ext4/persist.tmp") == -30);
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

static int mount_namespace_child(int ready, int release)
{
    const char directory[] = "/tmp/test-mount-ns";
    const char path[] = "/tmp/test-mount-ns/private";
    const char original[] = "/tmp/test-mount-ns/original";
    char token;
    long fd;

    CHECK(CALL1(UNSHARE, 0x00020000) == 0);
    CHECK(CALL6(VFS_MOUNT, 0, directory, "tmpfs", 0, 0, 0) == 0);
    CHECK(CALL3(VFS_OPEN, original, VFS_O_RDONLY, 0) == -2);
    fd = CALL3(VFS_OPEN, path, VFS_O_CREAT | VFS_O_EXCL | VFS_O_WRONLY, 0600);
    CHECK(fd >= 0);
    CHECK(CALL3(WRITE, fd, "private", 7) == 7 && CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL2(LINK, path, "/tmp/test-cross-mount-link") == -18);
    CHECK(CALL3(WRITE, ready, "r", 1) == 1 && CALL1(VFS_CLOSE, ready) == 0);
    CHECK(CALL3(READ, release, &token, 1) == 1 && token == 'g');
    CHECK(CALL1(VFS_CLOSE, release) == 0);
    CHECK(CALL1(VFS_UMOUNT, directory) == 0);
    CHECK(CALL3(VFS_OPEN, path, VFS_O_RDONLY, 0) == -2);
    return 0;
}

static int test_mount_namespace_isolation(void)
{
    const char original[] = "/tmp/test-mount-ns/original";
    int ready[2];
    int release[2];
    int status;
    char token;
    long child;
    long lookup;
    long fd;

    CHECK(CALL2(VFS_MKDIR, "/tmp/test-mount-ns", 0700) == 0);
    fd = CALL3(VFS_OPEN, original, VFS_O_CREAT | VFS_O_EXCL | VFS_O_WRONLY, 0600);
    CHECK(fd >= 0);
    CHECK(CALL3(WRITE, fd, "o", 1) == 1 && CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL1(PIPE, ready) == 0 && CALL1(PIPE, release) == 0);
    child = CALL0(FORK);
    if (child == 0) {
        CALL1(VFS_CLOSE, ready[0]);
        CALL1(VFS_CLOSE, release[1]);
        CALL1(EXIT, mount_namespace_child(ready[1], release[0]));
        __builtin_trap();
    }
    CHECK(child > 1);
    CHECK(CALL1(VFS_CLOSE, ready[1]) == 0 && CALL1(VFS_CLOSE, release[0]) == 0);
    CHECK(CALL3(READ, ready[0], &token, 1) == 1 && token == 'r');
    CHECK(CALL1(VFS_CLOSE, ready[0]) == 0);
    lookup = CALL3(VFS_OPEN, "/tmp/test-mount-ns/private", VFS_O_RDONLY, 0);
    if (lookup >= 0) CALL1(VFS_CLOSE, lookup);
    fd = CALL3(VFS_OPEN, original, VFS_O_RDONLY, 0);
    CHECK(CALL3(WRITE, release[1], "g", 1) == 1 && CALL1(VFS_CLOSE, release[1]) == 0);
    CHECK(wait_for_child(child, &status) == child && status == 0);
    CHECK(lookup == -2);
    CHECK(fd >= 0 && CALL3(READ, fd, &token, 1) == 1 && token == 'o');
    CHECK(CALL1(VFS_CLOSE, fd) == 0 && CALL1(VFS_UNLINK, original) == 0);
    CHECK(CALL3(UNLINKAT, -100, "/tmp/test-mount-ns", 0x200) == 0);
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

static int check_sparse_seek(const char *path)
{
    const long data = 3 * PAGE_BYTES;
    const long end = 7 * PAGE_BYTES;
    volatile unsigned char *mapping;
    long address;
    long fd;

    fd = CALL3(VFS_OPEN, path, VFS_O_CREAT | VFS_O_EXCL | VFS_O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(CALL3(LSEEK, fd, 0, VFS_SEEK_DATA) == -6);
    CHECK(CALL3(LSEEK, fd, 0, VFS_SEEK_HOLE) == -6);
    CHECK(CALL3(LSEEK, fd, -1, VFS_SEEK_DATA) == -22);
    CHECK(CALL3(LSEEK, fd, data + 7, VFS_SEEK_SET) == data + 7);
    CHECK(CALL3(WRITE, fd, "x", 1) == 1);
    CHECK(CALL2(FTRUNCATE, fd, end) == 0);
    CHECK(CALL3(LSEEK, fd, 1, VFS_SEEK_HOLE) == 1);
    CHECK(CALL3(LSEEK, fd, 0, VFS_SEEK_DATA) == data);
    CHECK(CALL3(LSEEK, fd, data + 8, VFS_SEEK_DATA) == data + 8);
    CHECK(CALL3(LSEEK, fd, data, VFS_SEEK_HOLE) == data + PAGE_BYTES);
    CHECK(CALL3(LSEEK, fd, data + PAGE_BYTES, VFS_SEEK_DATA) == -6);
    CHECK(CALL3(LSEEK, fd, 0, VFS_SEEK_CUR) == data + PAGE_BYTES);
    CHECK(CALL3(LSEEK, fd, end, VFS_SEEK_HOLE) == -6);
    address = CALL6(MMAP2, 0, end, PROT_RW, MAP_SHARED, fd, 0);
    CHECK(address > 0);
    mapping = (volatile unsigned char *)address;
    mapping[PAGE_BYTES] = 'y';
    CHECK(CALL3(LSEEK, fd, 0, VFS_SEEK_DATA) == PAGE_BYTES);
    CHECK(CALL3(LSEEK, fd, PAGE_BYTES, VFS_SEEK_HOLE) == 2 * PAGE_BYTES);
    CHECK(CALL2(MUNMAP, address, end) == 0);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL1(VFS_UNLINK, path) == 0);
    return 0;
}

static int test_tmpfs_sparse_seek(void)
{
    return check_sparse_seek("/tmp/test-sparse-seek");
}

static int test_ext4_sparse_seek(void)
{
    return check_sparse_seek("/test-sparse-seek");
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

static int test_directory_relative_paths(void)
{
    enum { AT_REMOVEDIR = 0x200 };
    char data[3] = {0, 0, '!'};
    long tmp;
    long dir;
    long fd;

    tmp = CALL3(VFS_OPEN, "/tmp", VFS_O_DIRECTORY, 0);
    CHECK(tmp >= 0);
    CHECK(CALL3(MKDIRAT, tmp, "relative-paths", 0700) == 0);
    dir = CALL6(OPENAT, tmp, "relative-paths", VFS_O_DIRECTORY, 0, 0, 0);
    CHECK(dir >= 0);
    fd = CALL6(OPENAT, dir, "source", VFS_O_CREAT | VFS_O_EXCL | VFS_O_WRONLY, 0600, 0, 0);
    CHECK(fd >= 0);
    CHECK(CALL3(WRITE, fd, "x", 1) == 1 && CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL6(RENAMEAT, dir, "source", dir, "target", 0, 0) == 0);
    CHECK(CALL6(OPENAT, dir, "source", VFS_O_RDONLY, 0, 0, 0) == -2);
    CHECK(CALL3(OPENAT, -1, "target", VFS_O_RDONLY) == -9);
    CHECK(CALL3(OPENAT, dir, "", VFS_O_RDONLY) == -2);
    CHECK(CALL3(VFS_OPEN, "", VFS_O_RDONLY, 0) == -2);
    CHECK(CALL3(SYMLINKAT, "", dir, "link") == -2);
    CHECK(CALL3(SYMLINKAT, "target", dir, "link") == 0);
    CHECK(CALL6(READLINKAT, dir, "link", data, 0, 0, 0) == -22);
    CHECK(CALL6(READLINKAT, dir, "link", data, 2, 0, 0) == 2);
    CHECK(data[0] == 't' && data[1] == 'a' && data[2] == '!');
    fd = CALL6(OPENAT, dir, "link", VFS_O_RDONLY, 0, 0, 0);
    CHECK(fd >= 0);
    CHECK(CALL3(OPENAT, fd, "target", VFS_O_RDONLY) == -20);
    CHECK(CALL6(LINKAT, dir, "link", dir, "hardlink", 0, 0) == 0);
    CHECK(CALL6(READLINKAT, dir, "hardlink", data, 2, 0, 0) == 2);
    CHECK(CALL3(UNLINKAT, dir, "link", 0) == 0);
    CHECK(CALL3(UNLINKAT, dir, "target", 0) == 0);
    CHECK(CALL3(MKNODAT, dir, "hardlink", 0010600) == -17);
    CHECK(CALL3(UNLINKAT, dir, "hardlink", 0) == 0);
    CHECK(CALL3(READ, fd, data, 1) == 1 && data[0] == 'x');
    CHECK(CALL1(VFS_CLOSE, fd) == 0 && CALL1(VFS_CLOSE, dir) == 0);
    CHECK(CALL3(UNLINKAT, tmp, "relative-paths", AT_REMOVEDIR) == 0);
    CHECK(CALL1(VFS_CLOSE, tmp) == 0);
    return 0;
}

static int test_file_permissions_after_setuid(void)
{
    const char path[] = "/tmp/test-private";
    long child;
    long fd;
    long directory;
    int status;
    char value;

    fd = CALL3(VFS_OPEN, path, VFS_O_CREAT | VFS_O_EXCL | VFS_O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(CALL3(WRITE, fd, "p", 1) == 1);
    CHECK(CALL3(LSEEK, fd, 0, 0) == 0);
    CHECK(CALL2(VFS_MKDIR, "/tmp/test-private-dir", 0700) == 0);
    directory = CALL3(VFS_OPEN, "/tmp/test-private-dir", VFS_O_DIRECTORY, 0);
    CHECK(directory >= 0);
    child = CALL0(FORK);
    if (child == 0) {
        if (CALL1(SETUID, 1000) != 0 || CALL0(GETEUID) != 1000)
            CALL1(EXIT, 1);
        if (CALL3(VFS_OPEN, path, VFS_O_RDONLY, 0) != -13 || CALL1(SETUID, 0) != -1)
            CALL1(EXIT, 2);
        if (CALL3(READ, fd, &value, 1) != 1 || value != 'p')
            CALL1(EXIT, 3);
        if (CALL1(FCHDIR, directory) != -13)
            CALL1(EXIT, 4);
        CALL1(EXIT, 0);
        __builtin_trap();
    }
    CHECK(child > 1);
    CHECK(wait_for_child(child, &status) == child && status == 0);
    CHECK(CALL0(GETEUID) == 0);
    CHECK(CALL1(VFS_CLOSE, directory) == 0);
    CHECK(CALL3(UNLINKAT, -100, "/tmp/test-private-dir", 0x200) == 0);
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

static int test_pty_terminal_io(void)
{
    struct termios mode;
    struct winsize size = {30, 100, 0, 0};
    struct winsize observed;
    struct poll_fd ready;
    char path[24] = "/dev/pts/";
    char digits[10];
    unsigned char data[2];
    long master;
    long slave;
    long duplicate;
    int number;
    int unlock = 0;
    int nonblocking = 1;
    int packet;
    int enabled;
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
    duplicate = CALL1(DUP, slave);
    CHECK(duplicate >= 0);
    CHECK(CALL3(FCNTL, duplicate, 4, 0) == 0);
    CHECK(CALL3(FCNTL, slave, 3, 0) == VFS_O_RDWR);
    CHECK(CALL3(IOCTL, slave, FIONBIO, &nonblocking) == 0);
    CHECK(CALL3(FCNTL, duplicate, 3, 0) == (VFS_O_RDWR | VFS_O_NONBLOCK));
    CHECK(CALL3(READ, duplicate, data, sizeof(data)) == -11);
    CHECK(CALL1(VFS_CLOSE, duplicate) == 0);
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
    packet = 1;
    CHECK(CALL3(IOCTL, slave, TIOCPKT, &packet) == -25);
    CHECK(CALL3(IOCTL, master, TIOCPKT, &packet) == 0);
    CHECK(CALL3(IOCTL, master, TIOCGPKT, &enabled) == 0 && enabled == 1);
    CHECK(CALL3(WRITE, slave, "r", 1) == 1);
    CHECK(CALL3(READ, master, data, 1) == 1 && data[0] == TIOCPKT_DATA);
    CHECK(CALL3(READ, master, data, 2) == 2);
    CHECK(data[0] == TIOCPKT_DATA && data[1] == 'r');

    ready.fd = (int)master;
    ready.events = POLLIN | POLLPRI;
    CHECK(CALL3(WRITE, master, "\023", 1) == 1);
    CHECK(CALL3(POLL, &ready, 1, 0) == 1 && (ready.returned & POLLPRI));
    CHECK(CALL3(READ, master, data, 2) == 1 && data[0] == TIOCPKT_STOP);
    CHECK(CALL3(WRITE, slave, "r", 1) == -11);
    CHECK(CALL3(WRITE, master, "\021", 1) == 1);
    CHECK(CALL3(READ, master, data, 2) == 1 && data[0] == TIOCPKT_START);
    CHECK(CALL3(WRITE, slave, "r", 1) == 1);
    CHECK(CALL3(IOCTL, slave, TCFLSH, TCIOFLUSH) == 0);
    CHECK(CALL3(READ, master, data, 2) == 1);
    CHECK(data[0] == (TIOCPKT_FLUSHREAD | TIOCPKT_FLUSHWRITE));
    CHECK(CALL3(READ, master, data, 2) == -11);

    mode.c_iflag &= ~IXON;
    mode.c_lflag &= ~ICANON;
    CHECK(CALL3(IOCTL, slave, TCSETS, &mode) == 0);
    CHECK(CALL3(READ, master, data, 2) == 1 && data[0] == TIOCPKT_NOSTOP);
    CHECK(CALL3(WRITE, master, "\023", 1) == 1);
    CHECK(CALL3(READ, slave, data, 2) == 1 && data[0] == 19);
    packet = 0;
    CHECK(CALL3(IOCTL, master, TIOCPKT, &packet) == 0);
    CHECK(CALL3(IOCTL, master, TIOCGPKT, &enabled) == 0 && enabled == 0);
    CHECK(CALL3(WRITE, slave, "r", 1) == 1);
    CHECK(CALL3(READ, master, data, 2) == 1 && data[0] == 'r');

    CHECK(CALL1(VFS_CLOSE, master) == 0);
    ready.fd = (int)slave;
    ready.events = POLLIN;
    CHECK(CALL3(POLL, &ready, 1, 0) == 1 && (ready.returned & POLLHUP));
    CHECK(CALL3(READ, slave, data, 2) == 0);
    CHECK(CALL1(VFS_CLOSE, slave) == 0);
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

static int test_poll_pipe_hangup_and_invalid_fd(void)
{
    enum { POLLNVAL = 32 };
    struct poll_fd watched[] = {{-1, POLLIN, POLLIN}, {0, POLLIN, 0}, {0, POLLIN, 0}};
    struct __attribute__((packed)) { uint32_t events; uint64_t data; } event = {POLLIN, 1234};
    int64_t timeout[2] = {0, 0};
    unsigned long reads;
    long epoll_fd;
    int ends[2];
    char byte;

    CHECK(CALL2(PIPE2, ends, VFS_O_NONBLOCK | VFS_O_CLOEXEC) == 0);
    CHECK(CALL3(FCNTL, ends[0], 3, 0) == (VFS_O_RDONLY | VFS_O_NONBLOCK));
    CHECK(CALL3(FCNTL, ends[1], 3, 0) == (VFS_O_WRONLY | VFS_O_NONBLOCK));
    epoll_fd = CALL1(EPOLL_CREATE1, 0);
    CHECK(epoll_fd >= 0);
    CHECK(CALL6(EPOLL_CTL, epoll_fd, 1, ends[0], &event, 0, 0) == 0);
    CHECK(CALL3(FCNTL, ends[0], 1, 0) == 1 && CALL3(FCNTL, ends[1], 1, 0) == 1);
    CHECK(CALL3(READ, ends[0], &byte, 1) == -11);
    CHECK(CALL3(WRITE, ends[1], "p", 1) == 1);
    CHECK(CALL1(VFS_CLOSE, ends[1]) == 0);
    watched[1].fd = ends[0];
    watched[2].fd = ends[1];
    CHECK(CALL3(POLL, watched, 3, 0) == 2);
    CHECK(watched[0].returned == 0);
    CHECK(watched[1].returned == (POLLIN | POLLHUP));
    CHECK(watched[2].returned == POLLNVAL);
    CHECK(CALL3(READ, ends[0], &byte, 1) == 1 && byte == 'p');
    CHECK(CALL3(READ, ends[0], &byte, 1) == 0);
    CHECK(CALL3(POLL, &watched[1], 1, 0) == 1 && watched[1].returned == POLLHUP);
    CHECK(CALL6(EPOLL_WAIT, epoll_fd, &event, 1, 0, 0, 0) == 1);
    CHECK(event.events == POLLHUP && event.data == 1234);
    CHECK(ends[0] < (int)(8 * sizeof(reads)));
    reads = 1UL << ends[0];
    CHECK(CALL6(SELECT, ends[0] + 1, &reads, 0, 0, timeout, 0) == 1);
    CHECK(reads == (1UL << ends[0]));
    watched[1].events = 0;
    CHECK(CALL3(POLL, &watched[1], 1, 0) == 1 && watched[1].returned == POLLHUP);
    CHECK(CALL1(VFS_CLOSE, epoll_fd) == 0);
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

static int test_named_pipe_open_and_hangup(void)
{
    const char directory[] = "/tmp/leb-fifo-test";
    const char path[] = "/tmp/leb-fifo-test/pipe";
    struct poll_fd watched;
    long reader;
    long writer;
    long child;
    long waited;
    int status;
    int i;
    char byte;

    CHECK(CALL2(VFS_MKDIR, directory, 0700) == 0);
    CHECK(CALL6(VFS_MOUNT, 0, directory, "tmpfs", 0, 0, 0) == 0);
    CHECK(CALL3(MKNODAT, -100, path, 0010600) == 0);
    CHECK(CALL3(VFS_OPEN, path, VFS_O_WRONLY | VFS_O_NONBLOCK, 0) == -6);
    reader = CALL3(VFS_OPEN, path, VFS_O_RDONLY | VFS_O_NONBLOCK, 0);
    CHECK(reader >= 0);
    watched.fd = (int)reader;
    watched.events = POLLIN;
    CHECK(CALL3(POLL, &watched, 1, 0) == 0 && watched.returned == 0);
    CHECK(CALL3(READ, reader, &byte, 1) == 0);
    writer = CALL3(VFS_OPEN, path, VFS_O_WRONLY | VFS_O_NONBLOCK, 0);
    CHECK(writer >= 0 && CALL1(VFS_CLOSE, writer) == 0);
    CHECK(CALL3(POLL, &watched, 1, 0) == 1 && watched.returned == POLLHUP);
    CHECK(CALL1(VFS_CLOSE, reader) == 0);

    child = CALL0(FORK);
    if (child == 0) {
        reader = CALL3(VFS_OPEN, path, VFS_O_RDONLY, 0);
        status = reader < 0 || CALL3(READ, reader, &byte, 1) != 1 || byte != 'p';
        CALL1(EXIT, status);
        __builtin_trap();
    }
    CHECK(child > 1);
    writer = -6;
    for (i = 0; i < 200 && writer == -6; i++) {
        writer = CALL3(VFS_OPEN, path, VFS_O_WRONLY | VFS_O_NONBLOCK, 0);
        if (writer == -6) CALL1(SLEEP, 5);
    }
    if (writer >= 0) {
        CHECK(CALL3(WRITE, writer, "p", 1) == 1);
        CHECK(CALL1(VFS_CLOSE, writer) == 0);
    }
    waited = 0;
    for (i = 0; i < 200 && waited == 0; i++) {
        waited = CALL3(WAITPID, child, &status, 1);
        if (waited == 0) CALL1(SLEEP, 5);
    }
    if (waited == 0) {
        CALL2(KILL, child, 9);
        CALL3(WAITPID, child, &status, 0);
    }
    CHECK(writer >= 0 && waited == child && status == 0);
    CHECK(CALL1(VFS_UNLINK, path) == 0);
    CHECK(CALL1(VFS_UMOUNT, directory) == 0);
    CHECK(CALL3(UNLINKAT, -100, directory, 0x200) == 0);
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

static void report_stress_round(unsigned round)
{
    char message[] = "LEBIRUN-TEST STRESS round 0000000000\n";
    size_t i;

    for (i = sizeof(message) - 3; round; i--) {
        message[i] = (char)('0' + round % 10);
        round /= 10;
    }
    CALL3(WRITE, 1, message, sizeof(message) - 1);
}

static int test_copy_on_write_reclaim_race(void)
{
    enum { PAGES = 64, WORKERS = 3 };
    uint32_t sequence = TEST_SEED;
    volatile unsigned char *region;
    long address;
    long children[WORKERS];
    int start[2];
    int status;
    int round;
    int worker;
    int page;
    int first;
    int stride;
    int offset;
    int neighbor;
    char token;

    address = CALL6(MMAP2, 0, PAGES * PAGE_BYTES, PROT_RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(address > 0);
    region = (volatile unsigned char *)address;
    for (round = 0; round < TEST_STRESS_ROUNDS; round++) {
        if (round % 16 == 0) report_stress_round((unsigned)round + 1);
        sequence = sequence * 1664525u + 1013904223u;
        first = (sequence >> 24) % PAGES;
        stride = ((sequence >> 16) % PAGES) | 1;
        for (page = 0; page < PAGES; page++) region[page * PAGE_BYTES] = 5;
        CHECK(CALL1(PIPE, start) == 0);
        for (worker = 0; worker < WORKERS; worker++) {
            children[worker] = CALL0(FORK);
            if (children[worker] == 0) {
                CALL1(VFS_CLOSE, start[1]);
                if (CALL3(READ, start[0], &token, 1) != 1) CALL1(EXIT, 1);
                for (page = 0; page < PAGES; page++) {
                    offset = ((first + stride * page + 7 * worker) % PAGES) * PAGE_BYTES;
                    if (region[offset] != 5) CALL1(EXIT, 2);
                    region[offset] = (unsigned char)(worker + 20);
                }
                offset = first * PAGE_BYTES;
                neighbor = ((first + 1) % PAGES) * PAGE_BYTES;
                if (CALL3(MADVISE, region + offset, PAGE_BYTES, 4) != 0 ||
                    region[offset] != 0 || region[neighbor] != worker + 20)
                    CALL1(EXIT, 3);
                CALL1(EXIT, 0);
                __builtin_trap();
            }
            CHECK(children[worker] > 1);
        }
        CHECK(CALL1(VFS_CLOSE, start[0]) == 0);
        CHECK(CALL3(WRITE, start[1], "go!", WORKERS) == WORKERS);
        CHECK(CALL1(VFS_CLOSE, start[1]) == 0);
        for (page = 0; page < PAGES; page++) {
            offset = ((first + stride * page) % PAGES) * PAGE_BYTES;
            region[offset] = 9;
        }
        for (worker = 0; worker < WORKERS; worker++)
            CHECK(wait_for_child(children[worker], &status) == children[worker] && status == 0);
        for (page = 0; page < PAGES; page++) CHECK(region[page * PAGE_BYTES] == 9);
    }
    CHECK(CALL2(MUNMAP, region, PAGES * PAGE_BYTES) == 0);
    return 0;
}

static int test_file_refault_during_truncate(void)
{
    const int rounds = 16 * TEST_STRESS_ROUNDS;
    const char path[] = "/tmp/refault-truncate";
    uint32_t sequence = TEST_SEED;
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
        for (i = 0; i < rounds; i++) {
            if (CALL3(MADVISE, region, PAGE_BYTES, 4) != 0 || region[0] != 'x')
                CALL1(EXIT, 2);
            sequence = sequence * 1664525u + 1013904223u;
            if (sequence & 0x80000000u) CALL0(YIELD);
        }
        CALL1(EXIT, 0);
        __builtin_trap();
    }
    CHECK(child > 1 && CALL1(VFS_CLOSE, start[0]) == 0);
    CHECK(CALL3(WRITE, start[1], "g", 1) == 1 && CALL1(VFS_CLOSE, start[1]) == 0);
    for (i = 0; i < rounds; i++) {
        if (i % 256 == 0) report_stress_round((unsigned)i + 1);
        CHECK(CALL2(FTRUNCATE, fd, PAGE_BYTES) == 0);
        CHECK(CALL2(FTRUNCATE, fd, 2 * PAGE_BYTES) == 0);
        CHECK(CALL6(PWRITE64, fd, "t", 1, PAGE_BYTES, 0, 0) == 1);
        sequence = sequence * 22695477u + 1u;
        if (sequence & 0x80000000u) CALL0(YIELD);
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

static long clone_shared_vm(void *stack, int (*entry)(void *), void *context)
{
    register void *child_context __asm__("r12") = context;
    register int (*child_entry)(void *) __asm__("r13") = entry;
    long result;

    __asm__ volatile ("int $0x80\n"
                      "testq %%rax, %%rax\n"
                      "jnz 1f\n"
                      "movq %%r12, %%rdi\n"
                      "call *%%r13\n"
                      "movl %%eax, %%ebx\n"
                      "movl %[exit], %%eax\n"
                      "int $0x80\n"
                      "ud2\n"
                      "1:"
                      : "=a"(result)
                      : "a"((long)(SYSCALL_CLONE | LEBIRUN_SYSCALL_FLAG)),
                        "b"(0x100L | 17L), "c"(stack), "d"(0L), "S"(0L), "D"(0L),
                        "r"(child_context), "r"(child_entry),
                        [exit] "i"(SYSCALL_EXIT | LEBIRUN_SYSCALL_FLAG)
                      : "cc", "memory");
    return result;
}

struct remap_exchange {
    volatile unsigned char *region;
    int start[2];
    int done[2];
    uint64_t worker_cpu;
};

static int observe_shared_vm_remaps(void *argument)
{
    struct remap_exchange *exchange = argument;
    int round;
    unsigned char expected;
    char token;

    CHECK(CALL1(VFS_CLOSE, exchange->start[1]) == 0);
    CHECK(CALL1(VFS_CLOSE, exchange->done[0]) == 0);
    CHECK(CALL3(SCHED_SETAFFINITY, 0, sizeof(exchange->worker_cpu), &exchange->worker_cpu) == 0);
    for (round = 0; round <= TEST_STRESS_ROUNDS; round++) {
        CHECK(CALL3(READ, exchange->start[0], &token, 1) == 1 && token == 'r');
        expected = round % 2 ? 'b' : 'a';
        CHECK(exchange->region[0] == expected);
        CHECK(CALL3(WRITE, exchange->done[1], "d", 1) == 1);
    }
    return 0;
}

static int shared_vm_remap_parent(void)
{
    enum { STACK_BYTES = 4 * PAGE_BYTES };
    struct remap_exchange exchange;
    volatile unsigned char *backing;
    const uint64_t first_cpu = 1;
    uint64_t cpus;
    long equivalent;
    long mapping;
    long stack;
    long worker;
    long fd;
    int round;
    int status;
    char token;

    CHECK(CALL3(SCHED_GETAFFINITY, 0, sizeof(cpus), &cpus) == sizeof(cpus));
    exchange.worker_cpu = cpus & 2 ? 2 : 1;
    CHECK(CALL3(SCHED_SETAFFINITY, 0, sizeof(first_cpu), &first_cpu) == 0);
    fd = CALL2(MEMFD_CREATE, "remap-backing", 0);
    CHECK(fd >= 0);
    CHECK(CALL2(FTRUNCATE, fd, 2 * PAGE_BYTES) == 0);
    equivalent = CALL6(MMAP2, 0, 2 * PAGE_BYTES, PROT_RW, MAP_SHARED, fd, 0);
    CHECK(equivalent > 0);
    backing = (volatile unsigned char *)equivalent;
    backing[0] = 'a';
    backing[PAGE_BYTES] = 'b';
    mapping = CALL6(MMAP2, 0, PAGE_BYTES, 1, MAP_SHARED, fd, 0);
    CHECK(mapping > 0);
    exchange.region = (volatile unsigned char *)mapping;
    stack = CALL6(MMAP2, 0, STACK_BYTES, PROT_RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(stack > 0);
    CHECK(CALL1(PIPE, exchange.start) == 0 && CALL1(PIPE, exchange.done) == 0);
    worker = clone_shared_vm((void *)(stack + STACK_BYTES), observe_shared_vm_remaps, &exchange);
    CHECK(worker > 1);
    CHECK(CALL1(VFS_CLOSE, exchange.start[0]) == 0 && CALL1(VFS_CLOSE, exchange.done[1]) == 0);
    for (round = 0; round <= TEST_STRESS_ROUNDS; round++) {
        if (round) {
            CHECK(CALL2(MUNMAP, mapping, PAGE_BYTES) == 0);
            CHECK(CALL6(MMAP2, mapping, PAGE_BYTES, 1, MAP_SHARED | MAP_FIXED_NOREPLACE,
                        fd, round % 2) == mapping);
        }
        CHECK(CALL3(WRITE, exchange.start[1], "r", 1) == 1);
        CHECK(CALL3(READ, exchange.done[0], &token, 1) == 1 && token == 'd');
    }
    CHECK(wait_for_child(worker, &status) == worker && status == 0);
    CHECK(CALL1(VFS_CLOSE, exchange.start[1]) == 0 && CALL1(VFS_CLOSE, exchange.done[0]) == 0);
    CHECK(CALL2(MUNMAP, stack, STACK_BYTES) == 0);
    CHECK(CALL2(MUNMAP, mapping, PAGE_BYTES) == 0);
    CHECK(CALL2(MUNMAP, equivalent, 2 * PAGE_BYTES) == 0);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    return 0;
}

static int test_shared_vm_remap_visibility(void)
{
    long child;
    int status;

    child = CALL0(FORK);
    if (child == 0) {
        CALL1(EXIT, shared_vm_remap_parent());
        __builtin_trap();
    }
    CHECK(child > 1 && wait_for_child(child, &status) == child && status == 0);
    return 0;
}

static int test_fpu_state_across_context_switches(void)
{
    const uint64_t first_cpu = 1;
    uint64_t pattern[2];
    long children[2];
    int start[2];
    int status;
    int worker;
    int remaining;
    char token;

    CHECK(CALL1(PIPE, start) == 0);
    for (worker = 0; worker < 2; worker++) {
        children[worker] = CALL0(FORK);
        if (children[worker] == 0) {
            CALL1(VFS_CLOSE, start[1]);
            if (CALL3(SCHED_SETAFFINITY, 0, sizeof(first_cpu), &first_cpu) != 0 ||
                CALL3(READ, start[0], &token, 1) != 1) CALL1(EXIT, 1);
            pattern[0] = 0x13579bdf2468ace0ULL + worker;
            pattern[1] = ~pattern[0];
            remaining = 128;
            __asm__ volatile ("movdqu (%[pattern]), %%xmm15\n"
                              "1:\n"
                              "movl %[yield], %%eax\n"
                              "int $0x80\n"
                              "movdqu (%[pattern]), %%xmm14\n"
                              "pcmpeqb %%xmm15, %%xmm14\n"
                              "pmovmskb %%xmm14, %%eax\n"
                              "cmpl $65535, %%eax\n"
                              "jne 2f\n"
                              "subl $1, %[remaining]\n"
                              "jnz 1b\n"
                              "2:"
                              : [remaining] "+r"(remaining)
                              : [pattern] "r"(pattern),
                                [yield] "i"(SYSCALL_YIELD | LEBIRUN_SYSCALL_FLAG)
                              : "rax", "xmm14", "xmm15", "cc", "memory");
            CALL1(EXIT, remaining != 0);
            __builtin_trap();
        }
        CHECK(children[worker] > 1);
    }
    CHECK(CALL1(VFS_CLOSE, start[0]) == 0);
    CHECK(CALL3(WRITE, start[1], "go", 2) == 2 && CALL1(VFS_CLOSE, start[1]) == 0);
    for (worker = 0; worker < 2; worker++)
        CHECK(wait_for_child(children[worker], &status) == children[worker] && status == 0);
    return 0;
}

static int test_mapping_resize_and_protection(void)
{
    volatile unsigned char *page;
    volatile unsigned char stack_value;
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

    stack_value = 61;
    child = CALL0(FORK);
    if (child == 0) {
        if (stack_value != 61) CALL1(EXIT, 1);
        stack_value = 73;
        CALL1(EXIT, stack_value == 73 ? 0 : 1);
        __builtin_trap();
    }
    CHECK(child > 1);
    CHECK(wait_for_child(child, &status) == child && status == 0);
    CHECK(stack_value == 61);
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

static int pin_to_cpu(unsigned target)
{
    uint64_t allowed = 1ULL << target;
    uint64_t observed;
    struct { long seconds, nanoseconds; } start, now;
    unsigned cpu;
    int i;

    CHECK(CALL3(SCHED_SETAFFINITY, 0, sizeof(allowed), &allowed) == 0);
    CHECK(CALL3(SCHED_GETAFFINITY, 0, sizeof(observed), &observed) == sizeof(observed));
    CHECK(observed == allowed);
    CHECK(CALL2(CLOCK_GETTIME, TIMEKEEPING_CLOCK_MONOTONIC, &start) == 0);
    do {
        CHECK(CALL1(GETCPU, &cpu) == 0);
        if (cpu == target) return 0;
        for (i = 0; i < 256; i++) __asm__ volatile ("pause");
        CHECK(CALL2(CLOCK_GETTIME, TIMEKEEPING_CLOCK_MONOTONIC, &now) == 0);
    } while (now.seconds - start.seconds < 2 ||
             (now.seconds - start.seconds == 2 && now.nanoseconds < start.nanoseconds));
    SAY("LEBIRUN-TEST CHECK task did not migrate to the requested CPU\n");
    return 1;
}

static int test_scheduler_cpu_affinity(void)
{
    uint64_t original;
    uint64_t observed;
    long child;
    int status;

    CHECK(CALL3(SCHED_GETAFFINITY, 0, sizeof(original), &original) == sizeof(original));
    CHECK(original == 1 || original == 15);
    if (original == 1) SAY("LEBIRUN-TEST CPUS 1\n");
    else SAY("LEBIRUN-TEST CPUS 4\n");
    child = CALL0(FORK);
    if (child == 0) {
        CALL1(EXIT, pin_to_cpu(0) || (original != 1 && pin_to_cpu(1)));
        __builtin_trap();
    }
    CHECK(child > 1);
    CHECK(wait_for_child(child, &status) == child && status == 0);
    CHECK(CALL3(SCHED_GETAFFINITY, 0, sizeof(observed), &observed) == sizeof(observed));
    CHECK(observed == original);
    return 0;
}

static int exchange_wakeups(int fd, unsigned round, int parent)
{
    enum { EXCHANGES = 64, MSG_NOSIGNAL = 0x4000 };
    unsigned char sent;
    unsigned char received;
    unsigned char token;
    unsigned i;

    for (i = 0; i < EXCHANGES; i++) {
        token = (unsigned char)(TEST_SEED + round + i);
        sent = parent ? token : (unsigned char)~token;
        if (parent) CHECK(CALL6(SENDTO, fd, &sent, 1, MSG_NOSIGNAL, 0, 0) == 1);
        CHECK(CALL6(RECVFROM, fd, &received, 1, 0, 0, 0) == 1);
        CHECK(received == (unsigned char)(sent ^ 0xff));
        if (!parent) CHECK(CALL6(SENDTO, fd, &sent, 1, MSG_NOSIGNAL, 0, 0) == 1);
    }
    return 0;
}

static int scheduler_handoff_round(unsigned cpu, unsigned round)
{
    int ends[2];
    int failed;
    int status;
    long child;
    char trailing;

    CHECK(CALL6(SOCKETPAIR, AF_UNIX, SOCK_STREAM, 0, ends, 0, 0) == 0);
    child = CALL0(FORK);
    if (child == 0) {
        failed = CALL1(VFS_CLOSE, ends[0]) != 0 ||
                 pin_to_cpu(cpu) || exchange_wakeups(ends[1], round, 0);
        if (!failed) failed = CALL6(RECVFROM, ends[1], &trailing, 1, 0, 0, 0) != 0;
        CALL1(EXIT, failed);
        __builtin_trap();
    }
    failed = CALL1(VFS_CLOSE, ends[1]) != 0 ||
             child <= 1 || exchange_wakeups(ends[0], round, 1);
    if (CALL1(VFS_CLOSE, ends[0]) != 0) failed = 1;
    CHECK(child > 1 && wait_for_child(child, &status) == child && status == 0);
    return failed;
}

static int test_scheduler_wakeups_across_cpus(void)
{
    uint64_t original;
    unsigned round;
    unsigned cpu;
    int failed;

    CHECK(CALL3(SCHED_GETAFFINITY, 0, sizeof(original), &original) == sizeof(original));
    CHECK(original == 1 || original == 15);
    failed = pin_to_cpu(0);
    for (round = 0; !failed && round < TEST_STRESS_ROUNDS; round++) {
        if (round % 16 == 0) report_stress_round(round + 1);
        cpu = original == 1 ? 0 : 1 + (TEST_SEED % 3 + round) % 3;
        failed = scheduler_handoff_round(cpu, round);
    }
    CHECK(CALL3(SCHED_SETAFFINITY, 0, sizeof(original), &original) == 0);
    return failed;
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

static int memory_pressure_worker(long allocation, int worker, int ready, int release)
{
    volatile unsigned char *memory;
    long address;
    long offset;
    long read_result;
    unsigned char pattern;
    char token = (char)('1' + worker);

    address = CALL6(MMAP2, 0, allocation, PROT_RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(address > 0);
    memory = (volatile unsigned char *)address;
    for (offset = 0; offset < allocation; offset += PAGE_BYTES) {
        CHECK(memory[offset] == 0 && memory[offset + PAGE_BYTES - 1] == 0);
        pattern = (unsigned char)(offset / PAGE_BYTES + 37 * worker + 1);
        memory[offset] = pattern;
        memory[offset + PAGE_BYTES - 1] = (unsigned char)~pattern;
    }
    CHECK(CALL3(WRITE, ready, &token, 1) == 1 && CALL1(VFS_CLOSE, ready) == 0);
    read_result = CALL3(READ, release, &token, 1);
    if (read_result == 0) return 1;
    CHECK(read_result == 1);
    for (offset = allocation - PAGE_BYTES; offset >= 0; offset -= PAGE_BYTES) {
        pattern = (unsigned char)(offset / PAGE_BYTES + 37 * worker + 1);
        CHECK(memory[offset] == pattern && memory[offset + PAGE_BYTES - 1] == (unsigned char)~pattern);
    }
    return 0;
}

static int test_parallel_memory_pressure_and_reclaim(void)
{
    enum { WORKERS = 4, MAX_WORKER_BYTES = 32 * 1024 * 1024 };
    char readiness[] = "LEBIRUN-TEST STEP Memory pressure: 0/4 workers ready\n";
    char missing[] = "LEBIRUN-TEST STEP Memory pressure: worker 0 did not report ready\n";
    long children[WORKERS];
    long initial;
    long peak;
    long reclaimed;
    long allocation;
    long half_working_set;
    long bytes;
    struct poll_fd progress;
    int ready[2];
    int release[2];
    int status;
    int worker;
    int observed;
    unsigned ready_mask = 0;
    long released = 0;
    int joined = 1;
    int tries;
    char token;

    initial = physical_memory_free();
    CHECK(initial >= 64 * 1024 * 1024);
    allocation = initial / (2 * WORKERS);
    if (allocation > MAX_WORKER_BYTES) allocation = MAX_WORKER_BYTES;
    allocation -= allocation % PAGE_BYTES;
    half_working_set = WORKERS * allocation / 2;
    SAY("LEBIRUN-TEST STEP Memory pressure: waiting for four workers to fault in memory\n");
    CHECK(CALL1(PIPE, ready) == 0 && CALL1(PIPE, release) == 0);
    for (worker = 0; worker < WORKERS; worker++) {
        children[worker] = CALL0(FORK);
        if (children[worker] == 0) {
            CALL1(VFS_CLOSE, ready[0]);
            CALL1(VFS_CLOSE, release[1]);
            CALL1(EXIT, memory_pressure_worker(allocation, worker, ready[1], release[0]));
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
        if (bytes != 1) {
            if (bytes == 0) SAY("LEBIRUN-TEST CHECK Timed out waiting for memory-pressure workers\n");
            else SAY("LEBIRUN-TEST CHECK Polling the memory-pressure readiness pipe failed\n");
            break;
        }
        do {
            bytes = CALL3(READ, ready[0], &token, 1);
        } while (bytes == ERR_INTERRUPTED);
        if (bytes != 1 || token < '1' || token >= '1' + WORKERS ||
            (ready_mask & (1u << (token - '1')))) {
            SAY("LEBIRUN-TEST CHECK Missing or invalid worker readiness message\n");
            break;
        }
        ready_mask |= 1u << (token - '1');
    }
    observed = worker;
    readiness[sizeof("LEBIRUN-TEST STEP Memory pressure: ") - 1] = (char)('0' + observed);
    CALL3(WRITE, 1, readiness, sizeof(readiness) - 1);
    peak = physical_memory_free();
    if (observed == WORKERS) released = CALL3(WRITE, release[1], "go!!", WORKERS);
    CHECK(CALL1(VFS_CLOSE, ready[0]) == 0 && CALL1(VFS_CLOSE, release[1]) == 0);
    for (worker = 0; worker < WORKERS; worker++) {
        if (!(ready_mask & (1u << worker))) {
            missing[sizeof("LEBIRUN-TEST STEP Memory pressure: worker ") - 1] = (char)('1' + worker);
            CALL3(WRITE, 1, missing, sizeof(missing) - 1);
            CALL2(KILL, children[worker], 9);
        }
        if (wait_for_child(children[worker], &status) != children[worker] || status != 0) joined = 0;
    }
    if (observed != WORKERS) return 1;
    CHECK(released == WORKERS);
    CHECK(joined);
    CHECK(peak >= 0 && initial - peak >= half_working_set);
    for (tries = 0; tries < 100; tries++) {
        reclaimed = physical_memory_free();
        if (reclaimed - peak >= half_working_set) break;
        CALL1(SLEEP, 10);
    }
    CHECK(reclaimed - peak >= half_working_set);
    return 0;
}

static int test_memfd_seals_and_mapping_lifetime(void)
{
    enum { ADD_SEALS = 1033, GET_SEALS = 1034, SEAL_ALL = 31, SEAL_WRITE = 8 };
    volatile unsigned char *region;
    long address;
    long fd;
    long source;
    char data;

    fd = CALL2(MEMFD_CREATE, "sealed-mapping", 2);
    CHECK(fd >= 0);
    CHECK(CALL2(FTRUNCATE, fd, PAGE_BYTES) == 0);
    CHECK(CALL6(PWRITE64, fd, "a", 1, 0, 0, 0) == 1);
    address = CALL6(MMAP2, 0, PAGE_BYTES, PROT_RW, MAP_SHARED, fd, 0);
    CHECK(address > 0);
    region = (volatile unsigned char *)address;
    CHECK(region[0] == 'a');
    CHECK(CALL3(FCNTL, fd, ADD_SEALS, SEAL_WRITE) == -16);
    CHECK(CALL3(FCNTL, fd, GET_SEALS, 0) == 0);
    CHECK(CALL2(MUNMAP, region, PAGE_BYTES) == 0);
    CHECK(CALL3(FCNTL, fd, ADD_SEALS, SEAL_ALL) == 0);
    CHECK(CALL3(FCNTL, fd, GET_SEALS, 0) == SEAL_ALL);
    CHECK(CALL2(FTRUNCATE, fd, PAGE_BYTES - 1) == -1);
    CHECK(CALL2(FTRUNCATE, fd, PAGE_BYTES + 1) == -1);
    CHECK(CALL3(WRITE, fd, "b", 1) == -1);
    CHECK(CALL6(PWRITE64, fd, "b", 1, 0, 0, 0) == -1);
    source = CALL2(MEMFD_CREATE, "copy-source", 0);
    CHECK(source >= 0 && CALL6(PWRITE64, source, "b", 1, 0, 0, 0) == 1);
    CHECK(CALL6(COPY_FILE_RANGE, source, 0, fd, 0, 1, 0) == -1);
    CHECK(CALL3(LSEEK, source, 0, 1) == 0 && CALL3(LSEEK, fd, 0, 1) == 0);
    CHECK(CALL1(VFS_CLOSE, source) == 0);
    CHECK(CALL6(MMAP2, 0, PAGE_BYTES, PROT_RW, MAP_SHARED, fd, 0) == -13);
    address = CALL6(MMAP2, 0, PAGE_BYTES, PROT_RW, MAP_PRIVATE, fd, 0);
    CHECK(address > 0);
    region = (volatile unsigned char *)address;
    CHECK(region[0] == 'a');
    region[0] = 'c';
    CHECK(CALL6(PREAD64, fd, &data, 1, 0, 0, 0) == 1 && data == 'a');
    CHECK(CALL1(VFS_CLOSE, fd) == 0 && region[0] == 'c');
    CHECK(CALL2(MUNMAP, region, PAGE_BYTES) == 0);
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

static int signalfd_oneshot_child(void)
{
    const uint64_t mask = 1u << 9;
    const uint32_t oneshot = 1u << 30;
    struct __attribute__((packed)) { uint32_t events; uint64_t data; } event;
    uint32_t signal_info[32];
    long signal_fd;
    long epoll_fd;
    long pid;

    pid = CALL0(GETPID);
    CHECK(CALL3(RT_SIGPROCMASK, 0, &mask, 0) == 0);
    signal_fd = CALL6(SIGNALFD4, -1, &mask, sizeof(mask), VFS_O_NONBLOCK, 0, 0);
    epoll_fd = CALL1(EPOLL_CREATE1, 0);
    CHECK(signal_fd >= 0 && epoll_fd >= 0);
    event.events = POLLIN | oneshot;
    event.data = 1234;
    CHECK(CALL6(EPOLL_CTL, epoll_fd, 1, signal_fd, &event, 0, 0) == 0);
    CHECK(CALL6(EPOLL_WAIT, epoll_fd, &event, 1, 0, 0, 0) == 0);
    CHECK(CALL3(READ, signal_fd, signal_info, sizeof(signal_info)) == -11);
    CHECK(CALL2(KILL, pid, 10) == 0);
    CHECK(CALL6(EPOLL_WAIT, epoll_fd, &event, 1, 1000, 0, 0) == 1);
    CHECK(event.events == POLLIN && event.data == 1234);
    CHECK(CALL3(READ, signal_fd, signal_info, sizeof(signal_info)) == sizeof(signal_info));
    CHECK(signal_info[0] == 10 && signal_info[3] == (uint32_t)pid);
    CHECK(CALL2(KILL, pid, 10) == 0);
    CHECK(CALL6(EPOLL_WAIT, epoll_fd, &event, 1, 0, 0, 0) == 0);
    event.events = POLLIN | oneshot;
    event.data = 5678;
    CHECK(CALL6(EPOLL_CTL, epoll_fd, 3, signal_fd, &event, 0, 0) == 0);
    CHECK(CALL6(EPOLL_WAIT, epoll_fd, &event, 1, 0, 0, 0) == 1);
    CHECK(event.events == POLLIN && event.data == 5678);
    CHECK(CALL3(READ, signal_fd, signal_info, sizeof(signal_info)) == sizeof(signal_info));
    CHECK(signal_info[0] == 10);
    CHECK(CALL3(READ, signal_fd, signal_info, sizeof(signal_info)) == -11);
    CHECK(CALL1(VFS_CLOSE, epoll_fd) == 0 && CALL1(VFS_CLOSE, signal_fd) == 0);
    return 0;
}

static int test_signalfd_epoll_oneshot(void)
{
    long child;
    int status;

    child = CALL0(FORK);
    if (child == 0) {
        CALL1(EXIT, signalfd_oneshot_child());
        __builtin_trap();
    }
    CHECK(child > 1 && wait_for_child(child, &status) == child && status == 0);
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

static int test_socket_passes_unlinked_file(void)
{
    const char path[] = "/tmp/passed-fd";
    char data = 's';
    struct { void *base; size_t length; } iov = {&data, 1};
    struct {
        uint32_t length, padding;
        int level, type, fd;
    } control = {sizeof(control), 0, 1, 1, -1};
    struct {
        void *name;
        uint32_t name_length;
        void *iov;
        int iov_count, iov_padding;
        void *control;
        uint32_t control_length;
        int control_padding, flags;
    } msg = {0, 0, &iov, 1, 0, &control, sizeof(control), 0, 0};
    int ends[2];
    long fd;

    fd = CALL3(VFS_OPEN, path, VFS_O_CREAT | VFS_O_EXCL | VFS_O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(CALL3(WRITE, fd, "xyz", 3) == 3 && CALL3(LSEEK, fd, 1, 0) == 1);
    CHECK(CALL6(SOCKETPAIR, AF_UNIX, SOCK_STREAM, 0, ends, 0, 0) == 0);
    control.fd = (int)fd;
    CHECK(CALL3(SENDMSG, ends[0], &msg, 0) == 1);
    CHECK(CALL3(LSEEK, fd, 2, 0) == 2);
    CHECK(CALL1(VFS_UNLINK, path) == 0 && CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL3(VFS_OPEN, path, VFS_O_RDONLY, 0) == -2);
    control.fd = -1;
    data = 0;
    CHECK(CALL3(RECVMSG, ends[1], &msg, 0) == 1 && data == 's');
    CHECK(msg.flags == 0 && msg.control_length == sizeof(control));
    CHECK(control.length == sizeof(control) && control.level == 1 && control.type == 1);
    CHECK(control.fd >= 0);
    CHECK(CALL3(READ, control.fd, &data, 1) == 1 && data == 'z');
    CHECK(CALL3(READ, control.fd, &data, 1) == 0);
    CHECK(CALL1(VFS_CLOSE, control.fd) == 0);
    CHECK(CALL1(VFS_CLOSE, ends[0]) == 0 && CALL1(VFS_CLOSE, ends[1]) == 0);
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
    enum { POLLOUT = 4, SOL_SOCKET = 1, SO_ERROR = 4, CONNECT_IN_PROGRESS = -115 };
    struct ipv4_socket_address local = {AF_INET, 0, {127, 0, 0, 1}, {0}};
    struct poll_fd ready;
    uint32_t length = sizeof(local);
    uint32_t error_length = sizeof(int);
    int socket_error;
    long connected;
    long listener;
    long client;
    long server;
    char byte;

    listener = CALL3(SOCKET, AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(listener >= 0);
    CHECK(CALL3(BIND, listener, &local, sizeof(local)) == 0);
    CHECK(CALL2(LISTEN, listener, 2) == 0);
    CHECK(CALL3(GETSOCKNAME, listener, &local, &length) == 0 && local.port != 0);
    client = CALL3(SOCKET, AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(client >= 0);
    SAY("LEBIRUN-TEST STEP TCP loopback: start connection\n");
    connected = CALL3(CONNECT, client, &local, length);
    CHECK(connected == 0 || connected == CONNECT_IN_PROGRESS);
    SAY("LEBIRUN-TEST STEP TCP loopback: wait for connection\n");
    ready.fd = (int)client;
    ready.events = POLLOUT;
    CHECK(CALL3(POLL, &ready, 1, 2000) == 1 && (ready.returned & POLLOUT));
    CHECK(CALL6(GETSOCKOPT, client, SOL_SOCKET, SO_ERROR, &socket_error, &error_length, 0) == 0);
    CHECK(socket_error == 0);
    ready.fd = (int)listener;
    ready.events = POLLIN;
    CHECK(CALL3(POLL, &ready, 1, 2000) == 1 && (ready.returned & POLLIN));
    server = CALL6(ACCEPT4, listener, 0, 0, SOCK_NONBLOCK, 0, 0);
    CHECK(server >= 0);
    SAY("LEBIRUN-TEST STEP TCP loopback: exchange data\n");
    CHECK(CALL6(SENDTO, client, "q", 1, 0, 0, 0) == 1);
    ready.fd = (int)server;
    CHECK(CALL3(POLL, &ready, 1, 2000) == 1 && (ready.returned & POLLIN));
    CHECK(CALL6(RECVFROM, server, &byte, 1, 0, 0, 0) == 1 && byte == 'q');
    CHECK(CALL6(SENDTO, server, "r", 1, 0, 0, 0) == 1);
    ready.fd = (int)client;
    CHECK(CALL3(POLL, &ready, 1, 2000) == 1 && (ready.returned & POLLIN));
    CHECK(CALL6(RECVFROM, client, &byte, 1, 0, 0, 0) == 1 && byte == 'r');
    SAY("LEBIRUN-TEST STEP TCP loopback: close sockets\n");
    CHECK(CALL1(VFS_CLOSE, client) == 0);
    CHECK(CALL1(VFS_CLOSE, server) == 0 && CALL1(VFS_CLOSE, listener) == 0);
    return 0;
}

static int test_positioned_io_and_shared_offset(void)
{
    char data[2];
    long fd;
    long copy;

    fd = CALL2(MEMFD_CREATE, "positioned-io", 0);
    CHECK(fd >= 0);
    CHECK(CALL3(WRITE, fd, "abcd", 4) == 4);
    copy = CALL1(DUP, fd);
    CHECK(copy >= 0);
    CHECK(CALL3(LSEEK, copy, 1, VFS_SEEK_SET) == 1);
    CHECK(CALL6(PWRITE64, fd, "X", 1, 2, 0, 0) == 1);
    CHECK(CALL6(PREAD64, copy, data, sizeof(data), 2, 0, 0) == sizeof(data));
    CHECK(data[0] == 'X' && data[1] == 'd');
    CHECK(CALL3(LSEEK, fd, 0, VFS_SEEK_CUR) == 1);
    CHECK(CALL3(READ, fd, data, sizeof(data)) == sizeof(data));
    CHECK(data[0] == 'b' && data[1] == 'X');
    CHECK(CALL3(LSEEK, copy, 0, VFS_SEEK_CUR) == 3);
    CHECK(CALL1(VFS_CLOSE, copy) == 0 && CALL1(VFS_CLOSE, fd) == 0);
    return 0;
}

static int test_file_transfer_offsets_and_eof(void)
{
    const char expected[] = "0cdefg";
    char data[sizeof(expected)] = {0};
    int64_t in_offset = 3;
    int64_t out_offset = 2;
    long source;
    long dest;

    source = CALL2(MEMFD_CREATE, "transfer-source", 0);
    dest = CALL2(MEMFD_CREATE, "transfer-dest", 0);
    CHECK(source >= 0 && dest >= 0);
    CHECK(CALL3(WRITE, source, "abcdefg", 7) == 7);
    CHECK(CALL3(WRITE, dest, "000000", 6) == 6);
    CHECK(CALL3(LSEEK, source, 2, VFS_SEEK_SET) == 2);
    CHECK(CALL3(LSEEK, dest, 1, VFS_SEEK_SET) == 1);
    CHECK(CALL6(COPY_FILE_RANGE, source, &in_offset, dest, &out_offset, 32, 0) == 4);
    CHECK(in_offset == 7 && out_offset == 6);
    CHECK(CALL6(COPY_FILE_RANGE, source, &in_offset, dest, &out_offset, 32, 0) == 0);
    CHECK(in_offset == 7 && out_offset == 6);
    CHECK(CALL3(LSEEK, source, 0, VFS_SEEK_CUR) == 2);
    CHECK(CALL3(LSEEK, dest, 0, VFS_SEEK_CUR) == 1);
    CHECK(CALL6(SENDFILE, dest, source, 0, 2, 0, 0) == 2);
    CHECK(CALL3(LSEEK, source, 0, VFS_SEEK_CUR) == 4);
    CHECK(CALL3(LSEEK, dest, 0, VFS_SEEK_CUR) == 3);
    CHECK(CALL6(PREAD64, dest, data, sizeof(data), 0, 0, 0) == sizeof(expected) - 1);
    CHECK(string_equal(data, expected));
    CHECK(CALL1(VFS_CLOSE, source) == 0 && CALL1(VFS_CLOSE, dest) == 0);
    return 0;
}

static int test_event_descriptor(void)
{
    uint64_t value;
    long fd;
    int nonblocking = 1;

    fd = CALL2(EVENTFD2, 5, 0);
    CHECK(fd >= 0);
    CHECK(CALL3(IOCTL, fd, FIONBIO, &nonblocking) == 0);
    CHECK(CALL3(FCNTL, fd, 3, 0) == (VFS_O_RDWR | VFS_O_NONBLOCK));
    CHECK(CALL3(READ, fd, &value, sizeof(value)) == sizeof(value) && value == 5);
    CHECK(CALL3(READ, fd, &value, sizeof(value)) == -11);
    value = 7;
    CHECK(CALL3(WRITE, fd, &value, sizeof(value)) == sizeof(value));
    value = 0;
    CHECK(CALL3(READ, fd, &value, sizeof(value)) == sizeof(value) && value == 7);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    return 0;
}

static int test_eventfd_semaphore_backpressure(void)
{
    enum { SEMAPHORE = 1, POLLOUT = 4 };
    struct poll_fd ready;
    uint64_t value;
    long fd;
    long duplicate;

    fd = CALL2(EVENTFD2, 0, VFS_O_NONBLOCK | SEMAPHORE);
    CHECK(fd >= 0);
    duplicate = CALL1(DUP, fd);
    CHECK(duplicate >= 0 && duplicate != fd);
    ready.fd = (int)duplicate;
    ready.events = POLLIN | POLLOUT;
    CHECK(CALL3(POLL, &ready, 1, 0) == 1 && ready.returned == POLLOUT);
    value = UINT64_MAX;
    CHECK(CALL3(WRITE, fd, &value, sizeof(value)) == -22);
    value = UINT64_MAX - 1;
    CHECK(CALL3(WRITE, fd, &value, sizeof(value)) == sizeof(value));
    CHECK(CALL3(POLL, &ready, 1, 0) == 1 && ready.returned == POLLIN);
    value = 1;
    CHECK(CALL3(WRITE, fd, &value, sizeof(value)) == -11);
    value = 0;
    CHECK(CALL3(READ, duplicate, &value, sizeof(value)) == sizeof(value) && value == 1);
    CHECK(CALL3(POLL, &ready, 1, 0) == 1 && ready.returned == (POLLIN | POLLOUT));
    CHECK(CALL3(WRITE, fd, &value, sizeof(value)) == sizeof(value));
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL3(WRITE, duplicate, &value, sizeof(value)) == -11);
    CHECK(CALL1(VFS_CLOSE, duplicate) == 0);
    return 0;
}

static int test_select_pipe_readiness_across_words(void)
{
    enum { HIGH_FD = 70, WORD_BITS = 64 };
    const unsigned long high_bit = 1UL << (HIGH_FD % WORD_BITS);
    struct {
        long seconds;
        long microseconds;
    } timeout = {0, 0};
    unsigned long reads[2] = {0, high_bit};
    unsigned long writes[2] = {0, 0};
    int pipefd[2];
    char byte;

    CHECK(CALL1(PIPE, pipefd) == 0);
    CHECK(pipefd[1] >= 0 && pipefd[1] < WORD_BITS);
    CHECK(CALL2(DUP2, pipefd[0], HIGH_FD) == HIGH_FD);
    CHECK(CALL1(VFS_CLOSE, pipefd[0]) == 0);
    writes[0] = 1UL << pipefd[1];
    CHECK(CALL6(SELECT, HIGH_FD + 1, reads, writes, 0, &timeout, 0) == 1);
    CHECK(reads[0] == 0 && reads[1] == 0 && writes[0] == (1UL << pipefd[1]) && writes[1] == 0);

    CHECK(CALL3(WRITE, pipefd[1], "s", 1) == 1);
    reads[1] = high_bit;
    CHECK(CALL6(SELECT, HIGH_FD + 1, reads, writes, 0, &timeout, 0) == 2);
    CHECK(reads[0] == 0 && reads[1] == high_bit && writes[0] == (1UL << pipefd[1]));
    CHECK(CALL3(READ, HIGH_FD, &byte, 1) == 1 && byte == 's');

    CHECK(CALL1(VFS_CLOSE, pipefd[1]) == 0);
    CHECK(CALL6(SELECT, HIGH_FD + 1, reads, 0, 0, &timeout, 0) == 1);
    CHECK(reads[0] == 0 && reads[1] == high_bit);
    CHECK(CALL3(READ, HIGH_FD, &byte, 1) == 0);
    CHECK(CALL1(VFS_CLOSE, HIGH_FD) == 0);
    CHECK(CALL6(SELECT, HIGH_FD + 1, reads, 0, 0, &timeout, 0) == -9);
    return 0;
}

static int test_pselect_restores_signal_mask(void)
{
    enum { SIG_BLOCK = 0, SIG_SETMASK = 2 };
    struct {
        long seconds;
        long nanoseconds;
    } timeout = {0, 0};
    uint64_t blocked = 1ULL << (10 - 1);
    uint64_t temporary = 1ULL << (12 - 1);
    uint64_t original;
    uint64_t after;
    struct {
        const uint64_t *mask;
        size_t size;
    } request = {&temporary, sizeof(temporary)};
    long result;

    CHECK(CALL6(RT_SIGPROCMASK, SIG_BLOCK, &blocked, &original, sizeof(blocked), 0, 0) == 0);
    result = CALL6(PSELECT6, 0, 0, 0, 0, &timeout, &request);
    CHECK(CALL6(RT_SIGPROCMASK, SIG_SETMASK, &original, &after, sizeof(original), 0, 0) == 0);
    CHECK(result == 0 && after == (original | blocked));
    return 0;
}

static int test_regex_capture_and_pathname_pattern(void)
{
    enum { REG_EXTENDED = 1, REG_NOMATCH = 1, FNM_PATHNAME = 1 };
    struct {
        size_t groups;
        uintptr_t handle;
        uintptr_t reserved[4];
        size_t groups_copy;
        char tail;
    } regex = {0};
    struct {
        long start;
        long end;
    } matches[3];

    CHECK(CALL3(REGCOMP, &regex, "^([a-z]+)-([0-9]+)$", REG_EXTENDED) == 0);
    CHECK(regex.groups == 2 && regex.handle != 0);
    CHECK(CALL6(REGEXEC, &regex, "leb-42", 3, matches, 0, 0) == 0);
    CHECK(matches[0].start == 0 && matches[0].end == 6);
    CHECK(matches[1].start == 0 && matches[1].end == 3);
    CHECK(matches[2].start == 4 && matches[2].end == 6);
    CHECK(CALL6(REGEXEC, &regex, "leb-x", 3, matches, 0, 0) == REG_NOMATCH);
    CHECK(CALL1(REGFREE, &regex) == 0 && regex.handle == 0);
    CHECK(CALL3(FNMATCH, "dir/*.txt", "dir/file.txt", FNM_PATHNAME) == 0);
    CHECK(CALL3(FNMATCH, "dir/*.txt", "dir/sub/file.txt", FNM_PATHNAME) == 1);
    return 0;
}

static int test_pthread_mutex_lifetime(void)
{
    int first;
    int second;

    CHECK(CALL0(PTHREAD_SELF) == CALL0(GETPID));
    CHECK(CALL2(PTHREAD_MUTEX_INIT, &first, 0) == 0);
    CHECK(CALL2(PTHREAD_MUTEX_INIT, &second, 0) == 0 && first != second);
    CHECK(CALL1(PTHREAD_MUTEX_LOCK, &first) == 0);
    CHECK(CALL1(PTHREAD_MUTEX_TRYLOCK, &first) == 0);
    CHECK(CALL1(PTHREAD_MUTEX_DESTROY, &second) == 0);
    CHECK(CALL1(PTHREAD_MUTEX_DESTROY, &first) == -16);
    CHECK(CALL1(PTHREAD_MUTEX_UNLOCK, &first) == 0);
    CHECK(CALL1(PTHREAD_MUTEX_DESTROY, &first) == -16);
    CHECK(CALL1(PTHREAD_MUTEX_UNLOCK, &first) == 0);
    CHECK(CALL1(PTHREAD_MUTEX_UNLOCK, &first) == -1);
    CHECK(CALL1(PTHREAD_MUTEX_DESTROY, &first) == 0);
    CHECK(CALL1(PTHREAD_MUTEX_TRYLOCK, &first) == -22);
    return 0;
}

static int test_console_and_framebuffer_queries(void)
{
    uint32_t basic[8];
    uint32_t detailed[4];
    uint32_t caps[16];
    long console;

    console = CALL0(CONSOLE_GETCUR);
    CHECK(console >= 0);
    CHECK(CALL1(CONSOLE_SWITCH, -1) == -22);
    CHECK(CALL0(CONSOLE_GETCUR) == console);
    CHECK(CALL2(FB_GET_CAPS, caps, 15) == -22);
    CHECK(CALL2(FB_GET_CAPS, caps, 16) == 0);
    CHECK(CALL1(FB_GETINFO, basic) == 0);
    CHECK(CALL1(FB_GET_DETAILED_INFO, detailed) == 0);
    CHECK(basic[0] == detailed[0] && detailed[0] == caps[0]);
    CHECK(basic[1] == detailed[1] && detailed[1] == caps[1]);
    CHECK(basic[2] == detailed[2] && detailed[2] == caps[2]);
    CHECK(basic[7] == caps[4] && basic[4] == caps[5]);
    CHECK(caps[6] > 0 && caps[7] > 0 && detailed[3] == caps[13]);
    return 0;
}

struct guest_timespec {
    long seconds;
    long nanoseconds;
};

struct guest_iovec {
    void *base;
    size_t length;
};

struct guest_statx_time {
    int64_t seconds;
    uint32_t nanoseconds;
    uint32_t reserved;
};

struct guest_statx {
    uint32_t mask;
    uint32_t block_size;
    uint64_t attributes;
    uint32_t links;
    uint32_t uid;
    uint32_t gid;
    uint16_t mode;
    uint16_t reserved;
    uint64_t inode;
    uint64_t size;
    uint64_t blocks;
    uint64_t attributes_mask;
    struct guest_statx_time access;
    struct guest_statx_time birth;
    struct guest_statx_time change;
    struct guest_statx_time modification;
    uint64_t remaining[16];
};

_Static_assert(sizeof(struct guest_statx) == 256, "statx ABI size");

static int test_uname_identity(void)
{
    struct {
        char sysname[65], hostname[65], release[65], version[65], machine[65];
        char guard[65];
    } name = { .guard = "uname buffer guard" };

    CHECK(CALL1(UNAME, &name) == 0);
    CHECK(string_equal(name.guard, "uname buffer guard"));
    CHECK(string_equal(name.sysname, "Lebirun") && string_equal(name.machine, "x86_64"));
    CHECK(name.hostname[0] && name.release[0] && name.version[0]);
    return 0;
}

static int test_clock_resolution_and_elapsed_deadline(void)
{
    enum { ABSOLUTE = 1 };
    struct guest_timespec resolution;
    struct guest_timespec now;

    CHECK(CALL2(CLOCK_GETRES, TIMEKEEPING_CLOCK_MONOTONIC, &resolution) == 0);
    CHECK(resolution.seconds == 0 && resolution.nanoseconds > 0 && resolution.nanoseconds < 1000000000L);
    CHECK(CALL2(CLOCK_GETRES, -1, &resolution) == -22);
    CHECK(CALL2(CLOCK_GETTIME, TIMEKEEPING_CLOCK_MONOTONIC, &now) == 0);
    CHECK(CALL6(CLOCK_NANOSLEEP, TIMEKEEPING_CLOCK_MONOTONIC, ABSOLUTE, &now, 0, 0, 0) == 0);
    return 0;
}

static int test_environment_overwrite_and_unset(void)
{
    const char name[] = "LEBIRUN_GUEST_TEST_ENV";
    char value[8];

    CHECK(CALL3(SETENV, name, "first", 1) == 0);
    CHECK(CALL3(SETENV, name, "second", 0) == 0);
    CHECK(CALL3(GETENV, name, 0, 0) == sizeof("first"));
    CHECK(CALL3(GETENV, name, value, 2) == -34);
    CHECK(CALL3(GETENV, name, value, sizeof(value)) == 5 && string_equal(value, "first"));
    CHECK(CALL3(SETENV, name, "second", 1) == 0);
    CHECK(CALL3(GETENV, name, value, sizeof(value)) == 6 && string_equal(value, "second"));
    CHECK(CALL1(UNSETENV, name) == 0);
    CHECK(CALL3(GETENV, name, value, sizeof(value)) == -2);
    return 0;
}

static int test_proc_statfs_matches_descriptor(void)
{
    struct {
        uint64_t type, block_size, blocks, free_blocks, available_blocks;
        uint64_t files, free_files, fsid, max_name, fragment_size, flags, spare[4];
    } by_path, by_fd;
    long fd;

    fd = CALL3(VFS_OPEN, "/proc", VFS_O_RDONLY | VFS_O_DIRECTORY, 0);
    CHECK(fd >= 0);
    CHECK(CALL3(STATFS, "/proc", sizeof(by_path), &by_path) == 0);
    CHECK(CALL3(FSTATFS, fd, sizeof(by_fd), &by_fd) == 0);
    CHECK(by_path.type == 0x9fa0 && by_path.type == by_fd.type);
    CHECK(by_path.block_size == PAGE_BYTES && by_path.block_size == by_fd.block_size);
    CHECK(by_path.blocks > 0 && by_path.blocks == by_fd.blocks);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    return 0;
}

static int test_statx_reports_link_count_and_size(void)
{
    const char source[] = "/tmp/statx-source";
    const char alias[] = "/tmp/statx-alias";
    struct guest_statx a;
    struct guest_statx b;
    long fd;

    fd = CALL3(VFS_OPEN, source, VFS_O_CREAT | VFS_O_EXCL | VFS_O_WRONLY, 0600);
    CHECK(fd >= 0);
    CHECK(CALL3(WRITE, fd, "stat", 4) == 4 && CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL2(LINK, source, alias) == 0);
    CHECK(CALL6(STATX, -100, source, 0, 0x7ff, &a, 0) == 0);
    CHECK(CALL6(STATX, -100, alias, 0, 0x7ff, &b, 0) == 0);
    CHECK((a.mask & 0x304) == 0x304 && a.inode == b.inode && a.inode != 0);
    CHECK(a.links == 2 && b.links == 2 && a.size == 4 && b.size == 4);
    CHECK(CALL1(VFS_UNLINK, source) == 0);
    CHECK(CALL6(STATX, -100, alias, 0, 0x7ff, &b, 0) == 0 && b.links == 1);
    CHECK(CALL1(VFS_UNLINK, alias) == 0);
    return 0;
}

static int test_utimensat_preserves_omitted_timestamp(void)
{
    const char path[] = "/tmp/test-timestamps";
    const struct guest_timespec times[2] = {{12345, 0}, {23456, 0}};
    const struct guest_timespec update[2] = {{0, 1073741822L}, {34567, 0}};
    struct guest_statx info;
    long fd;

    fd = CALL3(VFS_OPEN, path, VFS_O_CREAT | VFS_O_EXCL | VFS_O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(CALL6(UTIMENSAT, -100, path, times, 0, 0, 0) == 0);
    CHECK(CALL6(UTIMENSAT, fd, "", update, 0x1000, 0, 0) == 0);
    CHECK(CALL6(STATX, -100, path, 0, 0x7ff, &info, 0) == 0);
    CHECK(info.access.seconds == 12345 && info.modification.seconds == 34567);
    CHECK(CALL1(VFS_CLOSE, fd) == 0 && CALL1(VFS_UNLINK, path) == 0);
    return 0;
}

static int test_empty_path_descriptor_metadata(void)
{
    const char path[] = "/tmp/test-fd-metadata";
    struct guest_statx info;
    uint64_t raw_stat[18];
    long fd;

    fd = CALL3(VFS_OPEN, path, VFS_O_CREAT | VFS_O_EXCL | VFS_O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(CALL1(VFS_UNLINK, path) == 0);
    CHECK(CALL6(FCHOWNAT, fd, "", 1000, 1001, 0x1000, 0) == 0);
    CHECK(CALL6(FSTATAT, fd, "", raw_stat, 0x1000, 0, 0) == 0);
    CHECK(CALL6(STATX, fd, 0, 0x1000, 0x7ff, &info, 0) == 0);
    CHECK(info.uid == 1000 && info.gid == 1001 && info.links == 0);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    return 0;
}

static int test_descriptor_limit_and_aliased_prlimit(void)
{
    enum { NOFILE = 7, DUPFD = 0, TARGET = 8 };
    uint64_t original[2];
    uint64_t limit[2];
    uint64_t observed[2];
    int ends[2];

    CHECK(CALL1(PIPE, ends) == 0 && ends[1] < TARGET);
    CHECK(CALL2(DUP2, ends[0], TARGET) == TARGET);
    CHECK(CALL6(PRLIMIT64, 0, NOFILE, 0, original, 0, 0) == 0);
    limit[0] = TARGET;
    limit[1] = original[1];
    CHECK(CALL6(PRLIMIT64, 0, NOFILE, limit, limit, 0, 0) == 0);
    CHECK(limit[0] == original[0] && limit[1] == original[1]);
    CHECK(CALL6(PRLIMIT64, 0, NOFILE, 0, observed, 0, 0) == 0);
    CHECK(observed[0] == TARGET && observed[1] == original[1]);
    CHECK(CALL2(DUP2, ends[1], TARGET) == -9);
    CHECK(CALL3(FCNTL, ends[0], DUPFD, TARGET) == -22);
    CHECK(CALL6(PRLIMIT64, 0, NOFILE, original, 0, 0, 0) == 0);
    CHECK(CALL1(VFS_CLOSE, TARGET) == 0);
    CHECK(CALL1(VFS_CLOSE, ends[0]) == 0 && CALL1(VFS_CLOSE, ends[1]) == 0);
    return 0;
}

static int test_wait_options_and_waitid_usage(void)
{
    enum { P_PID = 1, WEXITED = 4, WNOWAIT = 0x01000000 };
    uint32_t info[32];
    uint64_t usage[18];
    long child;
    int status;

    child = CALL0(FORK);
    if (child == 0) {
        CALL1(EXIT, 23);
        __builtin_trap();
    }
    CHECK(child > 1);
    CHECK(CALL3(WAITPID, child, &status, 4) == -22);
    usage[17] = UINT64_MAX;
    CHECK(CALL6(WAITID, P_PID, child, info, WEXITED | WNOWAIT, usage, 0) == 0);
    CHECK(info[4] == (uint32_t)child && info[6] == 23 && usage[17] != UINT64_MAX);
    CHECK(CALL3(WAITPID, child, &status, 0) == child && status == (23 << 8));
    return 0;
}

static int test_hostname_updates(void)
{
    char original[65];
    char observed[65];
    char *boundary;
    long address;
    size_t length;

    CHECK(CALL2(GETHOSTNAME, original, sizeof(original)) == 0);
    for (length = 0; original[length]; length++) {}
    address = CALL6(MMAP2, 0, 2 * PAGE_BYTES, PROT_RW,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(address > 0);
    boundary = (char *)(uintptr_t)address + PAGE_BYTES;
    boundary[-1] = '!';
    CHECK(CALL3(MPROTECT, boundary, PAGE_BYTES, 0) == 0);
    CHECK(CALL2(SETHOSTNAME, boundary - 1, 2) == -14);
    CHECK(CALL2(GETHOSTNAME, observed, sizeof(observed)) == 0);
    CHECK(string_equal(observed, original));
    CHECK(CALL2(SETHOSTNAME, "", 0) == 0);
    CHECK(CALL2(GETHOSTNAME, observed, sizeof(observed)) == 0 && !*observed);
    CHECK(CALL2(SETHOSTNAME, original, length) == 0);
    CHECK(CALL2(MUNMAP, address, 2 * PAGE_BYTES) == 0);
    return 0;
}

static int test_nanosleep_leaves_remainder_on_success(void)
{
    const struct guest_timespec request = {0, 1000000};
    struct guest_timespec remaining = {42, 43};

    CHECK(CALL2(NANOSLEEP, &request, &remaining) == 0);
    CHECK(remaining.seconds == 42 && remaining.nanoseconds == 43);
    return 0;
}

static int test_pipe_vectored_io(void)
{
    char input_a[] = "ab";
    char input_b[] = "cde";
    char first[3];
    char last[4] = {0, 0, 0, '!'};
    struct guest_iovec input[3] = {{input_a, 2}, {0, 0}, {input_b, 3}};
    struct guest_iovec output[2] = {{first, sizeof(first)}, {last, sizeof(last)}};
    int pipefd[2];

    CHECK(CALL1(PIPE, pipefd) == 0);
    CHECK(CALL3(WRITEV, pipefd[1], input, 3) == 5);
    CHECK(CALL1(VFS_CLOSE, pipefd[1]) == 0);
    CHECK(CALL3(READV, pipefd[0], output, 2) == 5);
    CHECK(first[0] == 'a' && first[1] == 'b' && first[2] == 'c');
    CHECK(last[0] == 'd' && last[1] == 'e' && last[2] == 0 && last[3] == '!');
    CHECK(CALL3(READV, pipefd[0], output, 2) == 0);
    CHECK(CALL1(VFS_CLOSE, pipefd[0]) == 0);
    return 0;
}

static int test_inotify_remove_queues_ignored(void)
{
    struct { int32_t watch; uint32_t mask, cookie, length; } event;
    long fd;
    long watch;
    long target;

    fd = CALL1(INOTIFY_INIT1, VFS_O_NONBLOCK);
    CHECK(fd >= 0);
    watch = CALL3(INOTIFY_ADD_WATCH, fd, "/tmp", 0x100);
    CHECK(watch >= 0);
    CHECK(CALL2(INOTIFY_RM_WATCH, fd, watch) == 0);
    CHECK(CALL3(READ, fd, &event, sizeof(event)) == sizeof(event));
    CHECK(event.watch == watch && event.mask == 0x8000 && event.length == 0);
    target = CALL3(VFS_OPEN, "/tmp/notify-removed", VFS_O_CREAT | VFS_O_EXCL | VFS_O_WRONLY, 0600);
    CHECK(target >= 0 && CALL1(VFS_CLOSE, target) == 0);
    CHECK(CALL3(READ, fd, &event, sizeof(event)) == -11);
    CHECK(CALL1(VFS_UNLINK, "/tmp/notify-removed") == 0 && CALL1(VFS_CLOSE, fd) == 0);
    return 0;
}

static int test_kernel_log_snapshot(void)
{
    enum { READ_ALL = 3, SIZE_BUFFER = 10 };
    char buffer[33];
    long size;
    long received;

    buffer[sizeof(buffer) - 1] = '!';
    size = CALL1(SYSLOG, SIZE_BUFFER);
    CHECK(size > 0);
    received = CALL3(SYSLOG, READ_ALL, buffer, sizeof(buffer) - 1);
    CHECK(received > 0 && received < (long)sizeof(buffer));
    CHECK(buffer[sizeof(buffer) - 1] == '!');
    CHECK(CALL1(SYSLOG, SIZE_BUFFER) > 0);
    return 0;
}

static int test_sata_controller_has_ports(void)
{
    CHECK(CALL0(SATA_INFO) >= 2);
    return 0;
}

static int test_sysfs_cpu_online_list(void)
{
    char mask[32];
    long fd;
    long count;
    long i;

    fd = CALL3(VFS_OPEN, "/sys/devices/system/cpu/online", VFS_O_RDONLY, 0);
    CHECK(fd >= 0);
    count = CALL3(READ, fd, mask, sizeof(mask));
    CHECK(count >= 2 && count <= (long)sizeof(mask) && mask[count - 1] == '\n');
    CHECK(mask[0] == '0');
    for (i = 1; i < count - 1; i++)
        CHECK((mask[i] >= '0' && mask[i] <= '9') || mask[i] == '-' || mask[i] == ',');
    CHECK(CALL3(READ, fd, mask, 1) == 0 && CALL1(VFS_CLOSE, fd) == 0);
    return 0;
}

static int test_default_network_interface_info(void)
{
    struct __attribute__((packed)) {
        char name[16];
        uint8_t mac[6], pad[2];
        uint64_t address, mask, gateway, dns, mtu;
        uint8_t link, configured, reserved[2], ipv6[16], prefix;
    } iface = {0};

    CHECK(CALL1(NET_GETINFO, &iface) == 0);
    CHECK(iface.name[0] && iface.name[15] == '\0' && iface.mtu > 0);
    CHECK(iface.link <= 1 && iface.configured <= 1 && iface.prefix <= 128);
    return 0;
}

static int test_socket_integer_options(void)
{
    enum { SOCKET_OPTIONS = 1, REUSE_ADDRESS = 2, SOCKET_TYPE = 3 };
    uint32_t length;
    int value;
    long fd;

    fd = CALL3(SOCKET, AF_INET, SOCK_DGRAM, 0);
    CHECK(fd >= 0);
    length = sizeof(value);
    CHECK(CALL6(GETSOCKOPT, fd, SOCKET_OPTIONS, SOCKET_TYPE, &value, &length, 0) == 0);
    CHECK(length == sizeof(value) && value == SOCK_DGRAM);
    value = 1;
    CHECK(CALL6(SETSOCKOPT, fd, SOCKET_OPTIONS, REUSE_ADDRESS, &value, sizeof(value), 0) == 0);
    value = 0;
    CHECK(CALL6(GETSOCKOPT, fd, SOCKET_OPTIONS, REUSE_ADDRESS, &value, &length, 0) == 0);
    CHECK(length == sizeof(value) && value == 1);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    return 0;
}

static int test_saved_user_and_group_ids(void)
{
    uint32_t real = UINT32_MAX;
    uint32_t effective = UINT32_MAX;
    uint32_t saved = UINT32_MAX;

    CHECK(CALL3(GETRESUID, &real, &effective, &saved) == 0);
    CHECK(real == CALL0(GETUID) && effective == CALL0(GETEUID) && saved == effective);
    saved = UINT32_MAX;
    CHECK(CALL3(GETRESGID, &real, &effective, &saved) == 0);
    CHECK(real == CALL0(GETGID) && effective == CALL0(GETEGID) && saved == effective);
    return 0;
}

static int test_timerfd_disarm_and_query(void)
{
    const struct guest_timespec armed[2] = {{0, 0}, {60, 0}};
    const struct guest_timespec disarm[2] = {{0, 0}, {0, 0}};
    struct guest_timespec previous[2];
    struct guest_timespec current[2];
    uint64_t expirations;
    long fd;

    fd = CALL2(TIMERFD_CREATE, TIMEKEEPING_CLOCK_MONOTONIC, VFS_O_NONBLOCK);
    CHECK(fd >= 0);
    CHECK(CALL3(TIMERFD_SETTIME, fd, 0, armed) == 0);
    CHECK(CALL2(TIMERFD_GETTIME, fd, current) == 0);
    CHECK(current[1].seconds > 0 && current[1].seconds <= 60);
    CHECK(CALL6(TIMERFD_SETTIME, fd, 0, disarm, previous, 0, 0) == 0);
    CHECK(previous[1].seconds > 0 && previous[1].seconds <= 60);
    CHECK(CALL2(TIMERFD_GETTIME, fd, current) == 0);
    CHECK(current[1].seconds == 0 && current[1].nanoseconds == 0);
    CHECK(CALL3(READ, fd, &expirations, sizeof(expirations)) == -11);
    CHECK(CALL1(VFS_CLOSE, fd) == 0);
    return 0;
}

static int test_fuse_device_open_and_close(void)
{
    struct {
        uint64_t device, inode, links;
        uint32_t mode, uid, gid, padding;
        uint64_t rdev;
        int64_t size, block_size, blocks;
        struct guest_timespec access, modification, change;
        int64_t reserved[3];
    } info;
    long first;
    long second;

    first = CALL3(VFS_OPEN, "/dev/fuse", VFS_O_RDWR, 0);
    CHECK(first >= 0);
    second = CALL3(VFS_OPEN, "/dev/fuse", VFS_O_RDWR | VFS_O_CLOEXEC, 0);
    CHECK(second >= 0 && second != first);
    CHECK(CALL1(VFS_CLOSE, first) == 0);
    CHECK(CALL2(FSTAT, first, &info) == -9);
    CHECK(CALL2(FSTAT, second, &info) == 0);
    CHECK((info.mode & 0170000) == 0020000);
    CHECK(CALL1(VFS_CLOSE, second) == 0);
    return 0;
}

static int test_pidfd_readiness_after_child_exit(void)
{
    struct poll_fd watched;
    int gate[2];
    int status;
    long child;
    long pidfd;
    char byte;

    CHECK(CALL1(PIPE, gate) == 0);
    child = CALL0(FORK);
    if (child == 0) {
        CALL1(VFS_CLOSE, gate[1]);
        CALL1(EXIT, CALL3(READ, gate[0], &byte, 1) == 1 && byte == 'x' ? 23 : 1);
        __builtin_trap();
    }
    CHECK(child > 1);
    CHECK(CALL1(VFS_CLOSE, gate[0]) == 0);
    pidfd = CALL2(PIDFD_OPEN, child, 0);
    CHECK(pidfd >= 0);
    watched = (struct poll_fd){(int)pidfd, POLLIN, 0};
    CHECK(CALL3(POLL, &watched, 1, 0) == 0);
    CHECK(CALL3(WRITE, gate[1], "x", 1) == 1 && CALL1(VFS_CLOSE, gate[1]) == 0);
    CHECK(CALL3(POLL, &watched, 1, 2000) == 1 && (watched.returned & POLLIN));
    CHECK(wait_for_child(child, &status) == child && status == (23 << 8));
    CHECK(CALL3(POLL, &watched, 1, 0) == 1 && (watched.returned & POLLIN));
    CHECK(CALL1(VFS_CLOSE, pidfd) == 0);
    return 0;
}

static int test_rename_exchange_preserves_open_inodes(void)
{
    enum { EXCHANGE = 2 };
    const char first[] = "/tmp/exchange-first";
    const char second[] = "/tmp/exchange-second";
    long a;
    long b;
    long lookup;
    char byte;

    a = CALL3(VFS_OPEN, first, VFS_O_CREAT | VFS_O_EXCL | VFS_O_RDWR, 0600);
    b = CALL3(VFS_OPEN, second, VFS_O_CREAT | VFS_O_EXCL | VFS_O_RDWR, 0600);
    CHECK(a >= 0 && b >= 0);
    CHECK(CALL3(WRITE, a, "a", 1) == 1 && CALL3(WRITE, b, "b", 1) == 1);
    CHECK(CALL6(RENAMEAT2, -100, first, -100, second, EXCHANGE, 0) == 0);
    lookup = CALL3(VFS_OPEN, first, VFS_O_RDONLY, 0);
    CHECK(lookup >= 0 && CALL3(READ, lookup, &byte, 1) == 1 && byte == 'b');
    CHECK(CALL1(VFS_CLOSE, lookup) == 0);
    lookup = CALL3(VFS_OPEN, second, VFS_O_RDONLY, 0);
    CHECK(lookup >= 0 && CALL3(READ, lookup, &byte, 1) == 1 && byte == 'a');
    CHECK(CALL1(VFS_CLOSE, lookup) == 0);
    CHECK(CALL6(PREAD64, a, &byte, 1, 0, 0, 0) == 1 && byte == 'a');
    CHECK(CALL6(PREAD64, b, &byte, 1, 0, 0, 0) == 1 && byte == 'b');
    CHECK(CALL1(VFS_CLOSE, a) == 0 && CALL1(VFS_CLOSE, b) == 0);
    CHECK(CALL1(VFS_UNLINK, first) == 0 && CALL1(VFS_UNLINK, second) == 0);
    return 0;
}

static int test_unlinked_file_survives_inherited_mapping(void)
{
    const char path[] = "/tmp/unlinked-mapping";
    volatile char *mapping;
    long addr;
    long fd;
    long child;
    int status;

    fd = CALL3(VFS_OPEN, path, VFS_O_CREAT | VFS_O_EXCL | VFS_O_RDWR, 0600);
    CHECK(fd >= 0 && CALL2(FTRUNCATE, fd, 2 * PAGE_BYTES) == 0);
    CHECK(CALL6(PWRITE64, fd, "m", 1, PAGE_BYTES, 0, 0) == 1);
    addr = CALL6(MMAP2, 0, 2 * PAGE_BYTES, PROT_RW, MAP_SHARED, fd, 0);
    CHECK(addr > 0);
    mapping = (volatile char *)addr;
    CHECK(CALL1(VFS_UNLINK, path) == 0 && CALL1(VFS_CLOSE, fd) == 0);
    CHECK(CALL3(VFS_OPEN, path, VFS_O_RDONLY, 0) == -2);
    child = CALL0(FORK);
    if (child == 0) {
        if (mapping[PAGE_BYTES] != 'm') CALL1(EXIT, 1);
        mapping[PAGE_BYTES] = 'n';
        CALL1(EXIT, 0);
        __builtin_trap();
    }
    CHECK(child > 1 && wait_for_child(child, &status) == child && status == 0);
    CHECK(mapping[PAGE_BYTES] == 'n');
    CHECK(CALL2(MUNMAP, mapping, 2 * PAGE_BYTES) == 0);
    return 0;
}

static int test_seccomp_filter_inherited_by_grandchild(void)
{
    enum { SET_MODE_FILTER = 1, LOAD_WORD = 0x20, JUMP_EQUAL = 0x15, RETURN = 6 };
    const struct {
        uint16_t code;
        uint8_t on_true;
        uint8_t on_false;
        uint32_t value;
    } filters[] = {
        {LOAD_WORD, 0, 0, 0},
        {JUMP_EQUAL, 0, 1, SYSCALL_GETUID | LEBIRUN_SYSCALL_FLAG},
        {RETURN, 0, 0, 0x00050000u | 13},
        {RETURN, 0, 0, 0x7fff0000u}
    };
    const struct { uint16_t count; const void *instructions; } program = {
        sizeof(filters) / sizeof(*filters), filters
    };
    long child;
    long grandchild;
    int status;

    child = CALL0(FORK);
    if (child == 0) {
        if (CALL3(SECCOMP, SET_MODE_FILTER, 0, &program) != 0 || CALL0(GETUID) != -13)
            CALL1(EXIT, 1);
        grandchild = CALL0(FORK);
        if (grandchild == 0) CALL1(EXIT, CALL0(GETUID) == -13 && CALL0(GETPID) > 1 ? 0 : 2);
        CALL1(EXIT, grandchild > 1 && wait_for_child(grandchild, &status) == grandchild &&
              status == 0 ? 0 : 3);
        __builtin_trap();
    }
    CHECK(child > 1 && wait_for_child(child, &status) == child && status == 0);
    CHECK(CALL0(GETUID) == 0);
    return 0;
}

static int test_close_range_preserves_adjacent_descriptors(void)
{
    enum { FIRST = 72, LAST = 74, SURVIVOR = 75, CLOEXEC = 4, GET_FD_FLAGS = 1 };
    int pipefd[2];
    int fd;
    char byte;

    CHECK(CALL1(PIPE, pipefd) == 0);
    for (fd = FIRST; fd <= SURVIVOR; fd++)
        CHECK(CALL2(DUP2, pipefd[0], fd) == fd);
    CHECK(CALL1(VFS_CLOSE, pipefd[0]) == 0);
    CHECK(CALL3(CLOSE_RANGE, FIRST, LAST, CLOEXEC) == 0);
    for (fd = FIRST; fd <= LAST; fd++)
        CHECK(CALL2(FCNTL, fd, GET_FD_FLAGS) == 1);
    CHECK(CALL2(FCNTL, SURVIVOR, GET_FD_FLAGS) == 0);
    CHECK(CALL3(CLOSE_RANGE, FIRST, LAST, 0) == 0);
    for (fd = FIRST; fd <= LAST; fd++)
        CHECK(CALL2(FCNTL, fd, GET_FD_FLAGS) == -9);
    CHECK(CALL3(WRITE, pipefd[1], "r", 1) == 1);
    CHECK(CALL3(READ, SURVIVOR, &byte, 1) == 1 && byte == 'r');
    CHECK(CALL1(VFS_CLOSE, SURVIVOR) == 0 && CALL1(VFS_CLOSE, pipefd[1]) == 0);
    return 0;
}

static int test_kernel_copyout_preserves_parent_cow_pages(void)
{
    volatile char *mapping;
    long address;
    long child;
    int pipefd[2];
    int status;

    address = CALL6(MMAP2, 0, 2 * PAGE_BYTES, PROT_RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(address > 0);
    mapping = (volatile char *)address;
    mapping[PAGE_BYTES - 1] = 'a';
    mapping[PAGE_BYTES] = 'b';
    CHECK(CALL1(PIPE, pipefd) == 0);
    CHECK(CALL3(WRITE, pipefd[1], "xy", 2) == 2 && CALL1(VFS_CLOSE, pipefd[1]) == 0);
    child = CALL0(FORK);
    if (child == 0) {
        if (CALL3(READ, pipefd[0], mapping + PAGE_BYTES - 1, 2) != 2)
            CALL1(EXIT, 1);
        CALL1(EXIT, mapping[PAGE_BYTES - 1] == 'x' && mapping[PAGE_BYTES] == 'y' ? 0 : 2);
        __builtin_trap();
    }
    CHECK(child > 1 && wait_for_child(child, &status) == child && status == 0);
    CHECK(mapping[PAGE_BYTES - 1] == 'a' && mapping[PAGE_BYTES] == 'b');
    CHECK(CALL1(VFS_CLOSE, pipefd[0]) == 0);
    CHECK(CALL2(MUNMAP, mapping, 2 * PAGE_BYTES) == 0);
    return 0;
}

static int test_inherited_eventfd_wakes_epoll(void)
{
    struct __attribute__((packed)) { uint32_t events; uint64_t data; } event = {POLLIN, 123};
    uint64_t value = 5;
    int gate[2];
    int status;
    char start;
    long fd;
    long observer;
    long child;

    fd = CALL2(EVENTFD2, 0, VFS_O_NONBLOCK);
    observer = CALL1(EPOLL_CREATE1, 0);
    CHECK(fd >= 0 && observer >= 0 && CALL1(PIPE, gate) == 0);
    CHECK(CALL6(EPOLL_CTL, observer, 1, fd, &event, 0, 0) == 0);
    child = CALL0(FORK);
    if (child == 0) {
        CALL1(VFS_CLOSE, gate[1]);
        if (CALL3(READ, gate[0], &start, 1) != 1) CALL1(EXIT, 1);
        CALL1(EXIT, CALL3(WRITE, fd, &value, sizeof(value)) == sizeof(value) ? 0 : 2);
        __builtin_trap();
    }
    CHECK(child > 1 && CALL1(VFS_CLOSE, gate[0]) == 0);
    CHECK(CALL6(EPOLL_WAIT, observer, &event, 1, 0, 0, 0) == 0);
    CHECK(CALL3(WRITE, gate[1], "s", 1) == 1 && CALL1(VFS_CLOSE, gate[1]) == 0);
    CHECK(CALL6(EPOLL_WAIT, observer, &event, 1, 2000, 0, 0) == 1);
    CHECK(event.events == POLLIN && event.data == 123);
    value = 0;
    CHECK(CALL3(READ, fd, &value, sizeof(value)) == sizeof(value) && value == 5);
    CHECK(CALL6(EPOLL_WAIT, observer, &event, 1, 0, 0, 0) == 0);
    CHECK(wait_for_child(child, &status) == child && status == 0);
    CHECK(CALL1(VFS_CLOSE, observer) == 0 && CALL1(VFS_CLOSE, fd) == 0);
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
    RUN(test_smaps_rollup);
    RUN_LIVE(test_squashfs);
    RUN_LIVE(test_overlay_copy_up_and_whiteout);
    RUN_INSTALLED(test_installed_ext4_root);
    RUN(test_atapi_iso9660_mount);
    RUN_LIVE(test_sata_partition_ext4_persistence);
    RUN(test_nvme_raw_io);
    RUN(test_usb_fat_io);
    RUN(test_mount_namespace_isolation);
    RUN(test_tmpfs_file_lifetime);
    RUN(test_sparse_file_truncate);
    RUN(test_tmpfs_sparse_seek);
    RUN_INSTALLED(test_ext4_sparse_seek);
    RUN(test_punch_hole_updates_shared_mapping);
    RUN(test_directory_iteration_and_links);
    RUN(test_directory_relative_paths);
    RUN(test_file_permissions_after_setuid);
    RUN(test_inotify_create_and_delete);
    RUN(test_devfs);
    RUN(test_pty_terminal_io);
    RUN(test_flock_survives_duplicate_close);
    RUN(test_random_device_and_syscall);
    RUN(test_pipe_readiness_and_dup);
    RUN(test_poll_pipe_hangup_and_invalid_fd);
    RUN(test_named_pipe_open_and_hangup);
    RUN(test_descriptor_limit_and_aliased_prlimit);
    RUN(test_concurrent_pipe_writers);
    RUN(test_concurrent_file_append);
    RUN(test_clock_and_sleep);
    RUN(test_scheduler_cpu_affinity);
    RUN(test_scheduler_wakeups_across_cpus);
    RUN(test_fpu_state_across_context_switches);
    RUN(test_timerfd_epoll_readiness);
    RUN(test_signalfd_epoll_oneshot);
    RUN(test_mmu_and_fork);
    RUN(test_anonymous_page_discard);
    RUN(test_resident_pages_reclaimed_after_unmap);
    RUN(test_page_residency_across_vma_split);
    RUN(test_map_failure_at_address_space_limit);
    RUN(test_parallel_memory_pressure_and_reclaim);
    RUN(test_mapping_resize_and_protection);
    RUN(test_memfd_seals_and_mapping_lifetime);
    RUN(test_positioned_io_and_shared_offset);
    RUN(test_file_transfer_offsets_and_eof);
    RUN(test_exec_and_wait);
    RUN(test_signal_and_reaping);
    RUN(test_wait_options_and_waitid_usage);
    RUN(test_nanosleep_leaves_remainder_on_success);
    RUN(test_file_mapping_writeback);
    RUN(test_concurrent_shared_mapping);
    RUN(test_shared_futex_wakeup);
    RUN(test_sysv_shm_removed_lifetime);
    RUN(test_copy_on_write_reclaim_race);
    RUN(test_file_refault_during_truncate);
    RUN(test_address_reuse_in_forked_processes);
    RUN(test_shared_vm_remap_visibility);
    RUN(test_socket_transport);
    RUN(test_socket_passes_unlinked_file);
    RUN(test_ipv4_udp_loopback);
    RUN(test_ipv4_tcp_request_reply);
    RUN(test_event_descriptor);
    RUN(test_eventfd_semaphore_backpressure);
    RUN(test_select_pipe_readiness_across_words);
    RUN(test_pselect_restores_signal_mask);
    RUN(test_regex_capture_and_pathname_pattern);
    RUN(test_pthread_mutex_lifetime);
    RUN(test_console_and_framebuffer_queries);
    RUN(test_uname_identity);
    RUN(test_hostname_updates);
    RUN(test_clock_resolution_and_elapsed_deadline);
    RUN(test_environment_overwrite_and_unset);
    RUN(test_proc_statfs_matches_descriptor);
    RUN(test_statx_reports_link_count_and_size);
    RUN(test_utimensat_preserves_omitted_timestamp);
    RUN(test_empty_path_descriptor_metadata);
    RUN(test_pipe_vectored_io);
    RUN(test_inotify_remove_queues_ignored);
    RUN(test_kernel_log_snapshot);
    RUN(test_sata_controller_has_ports);
    RUN(test_sysfs_cpu_online_list);
    RUN(test_default_network_interface_info);
    RUN(test_socket_integer_options);
    RUN(test_saved_user_and_group_ids);
    RUN(test_timerfd_disarm_and_query);
    RUN(test_fuse_device_open_and_close);
    RUN(test_pidfd_readiness_after_child_exit);
    RUN(test_rename_exchange_preserves_open_inodes);
    RUN(test_unlinked_file_survives_inherited_mapping);
    RUN(test_seccomp_filter_inherited_by_grandchild);
    RUN(test_close_range_preserves_adjacent_descriptors);
    RUN(test_kernel_copyout_preserves_parent_cow_pages);
    RUN(test_inherited_eventfd_wakes_epoll);
    if (failed) SAY("LEBIRUN-TEST COMPLETE FAIL\n");
    else SAY("LEBIRUN-TEST COMPLETE PASS\n");
    CALL1(REBOOT, POWER_CMD_SHUTDOWN);
    SAY("LEBIRUN-TEST FAIL shutdown returned\n");
    __builtin_trap();
}
