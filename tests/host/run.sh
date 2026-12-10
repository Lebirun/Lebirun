#!/bin/sh
set -eu

mode=$1
test_dir=$2

compiler=${HOSTCC:-cc}
if [ "$mode" = coverage ]; then
    compiler=${HOSTCC:-gcc}
fi

run_test() {
    name=$1
    shift
    printf 'Running %s\n' "$name"
    if [ "$mode" = coverage ]; then
        set -- --coverage "$@"
    fi
    "$compiler" -std=gnu11 -Wall -Wextra \
        -ffunction-sections -fdata-sections -Wl,--gc-sections \
        -Ikernel/include "$@" -o "$test_dir/$name"
    "$test_dir/$name"
}

run_test fsname tests/host/test_fsname.c kernel/lib/fsname.c
run_test crypto tests/host/test_crypto.c kernel/crypto/sha256.c kernel/crypto/sha512.c kernel/crypto/hmac.c
run_test cmdline tests/host/test_cmdline.c tests/host/host_alloc.c kernel/arch/x86_64/cmdline.c
run_test partition tests/host/test_partition.c tests/host/host_alloc.c kernel/arch/x86_64/fs/partition.c
run_test blkdev tests/host/test_blkdev.c tests/host/host_alloc.c kernel/arch/x86_64/blkdev.c
run_test xz -Ikernel/arch/x86_64/xz tests/host/test_xz.c tests/host/host_alloc.c kernel/arch/x86_64/xz/xz.c
run_test elf tests/host/test_elf.c kernel/arch/x86_64/elf.c
run_test vma tests/host/test_vma.c tests/host/host_alloc.c kernel/arch/x86_64/task/vma.c
run_test pmm tests/host/test_pmm.c kernel/arch/x86_64/mem/pmm.c kernel/arch/x86_64/mem/globals.c
run_test fd -pthread -Ikernel/arch/x86_64/task tests/host/test_fd.c tests/host/host_alloc.c kernel/arch/x86_64/task/fd.c
run_test seccomp tests/host/test_seccomp.c tests/host/host_alloc.c kernel/arch/x86_64/seccomp.c
run_test timekeeping tests/host/test_timekeeping.c kernel/arch/x86_64/timekeeping.c
run_test psf -Wno-format tests/host/test_psf.c tests/host/host_alloc.c kernel/arch/x86_64/psf.c
run_test ext4 tests/host/test_ext4.c kernel/arch/x86_64/fs/ext4/ext4_csum.c
run_test ext4_extent tests/host/test_ext4_extent.c \
    kernel/arch/x86_64/fs/ext4/ext4_extent.c kernel/arch/x86_64/fs/ext4/ext4_csum.c
run_test fat -Uunix -Ikernel/arch/x86_64/fs/fat tests/host/test_fat.c tests/host/host_alloc.c \
    kernel/arch/x86_64/fs/fat/fat.c kernel/lib/fsname.c
run_test exfat tests/host/test_exfat.c tests/host/host_alloc.c \
    kernel/arch/x86_64/fs/exfat.c kernel/lib/fsname.c
run_test iso9660 tests/host/test_iso9660.c tests/host/host_alloc.c kernel/arch/x86_64/fs/iso9660.c
run_test ipv4 tests/host/test_ipv4.c kernel/arch/x86_64/drivers/net/ipv4.c
run_test ipv6 tests/host/test_ipv6.c kernel/arch/x86_64/drivers/net/ipv6.c
run_test vfl -mno-red-zone -Ikernel/arch/x86_64/vfl \
    tests/host/test_vfl_decode.c kernel/arch/x86_64/vfl/vfl_decode.c
run_test string -ffreestanding \
    -Dmemset=kernel_memset -Dmemcpy=kernel_memcpy -Dmemmove=kernel_memmove -Dmemcmp=kernel_memcmp \
    -Dstrlen=kernel_strlen -Dstrcmp=kernel_strcmp -Dstrncmp=kernel_strncmp \
    -Dstrcpy=kernel_strcpy -Dstrncpy=kernel_strncpy -Dstrchr=kernel_strchr -Dstrrchr=kernel_strrchr \
    -Dprintf=kernel_printf -Dsprintf=kernel_sprintf -Dsnprintf=kernel_snprintf -Dvsnprintf=kernel_vsnprintf \
    tests/host/test_string.c kernel/lib/string.c
printf 'Running guest runner checks\n'
sh tests/host/test_runner.sh "$test_dir"
printf 'Host tests passed.\n'
if [ "$mode" = coverage ]; then
    "${GCOV:-gcov}" --stdout "$test_dir"/*.gcno > "$test_dir/coverage.gcov"
    find kernel -type f -name '*.c' > "$test_dir/kernel-files"
    LC_ALL=C sort -o "$test_dir/kernel-files" "$test_dir/kernel-files"
    awk -f tests/host/coverage.awk "$test_dir/kernel-files" "$test_dir/coverage.gcov"
fi
