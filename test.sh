#!/bin/sh
set -eu

usage() {
    printf '%s\n' 'Usage: ./test.sh [command]' \
        '  host                   Run the host kernel tests.' \
        '  coverage               Run the host tests and report GCC coverage.' \
        '  qemu [path-to-kernel]   Run integration tests in QEMU using an existing Multiboot2 kernel.' \
        '                         Default kernel is sysroot/boot/lebirun.kernel.' \
        '  help                   Show this help.'
}

case "${1-help}" in
    help|-h|--help) mode=help ;;
    host) mode=host ;;
    coverage|--coverage) mode=coverage ;;
    qemu|--qemu) mode=qemu ;;
    *) usage >&2; exit 2 ;;
esac
if [ "$#" -gt 2 ] || { [ "$#" -eq 2 ] && [ "$mode" != qemu ]; }; then
    usage >&2
    exit 2
fi
if [ "$mode" = help ]; then
    usage
    exit 0
fi

if [ "$mode" = qemu ]; then
    kernel=${2:-}
    if [ -n "$kernel" ]; then
        case "$kernel" in
            /*) ;;
            *) kernel=$PWD/$kernel ;;
        esac
    fi
fi
CDPATH= cd -P -- "$(dirname -- "$0")"
test_dir=$(mktemp -d -- "${TMPDIR:-/tmp}/lebirun-tests.XXXXXX")
trap 'rm -rf -- "$test_dir"' EXIT
trap 'exit 1' HUP INT TERM

if [ "$mode" = qemu ]; then
    sh tests/qemu.sh "${kernel:-$PWD/sysroot/boot/lebirun.kernel}" "$test_dir"
    exit 0
fi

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

run_test fsname tests/test_fsname.c kernel/lib/fsname.c
run_test crypto tests/test_crypto.c kernel/crypto/sha256.c kernel/crypto/sha512.c kernel/crypto/hmac.c
run_test cmdline tests/test_cmdline.c tests/host_alloc.c kernel/arch/x86_64/cmdline.c
run_test partition tests/test_partition.c tests/host_alloc.c kernel/arch/x86_64/fs/partition.c
run_test blkdev tests/test_blkdev.c tests/host_alloc.c kernel/arch/x86_64/blkdev.c
run_test xz -Ikernel/arch/x86_64/xz tests/test_xz.c tests/host_alloc.c kernel/arch/x86_64/xz/xz.c
run_test elf tests/test_elf.c kernel/arch/x86_64/elf.c
run_test vma tests/test_vma.c tests/host_alloc.c kernel/arch/x86_64/task/vma.c
run_test fd -pthread -Ikernel/arch/x86_64/task tests/test_fd.c tests/host_alloc.c kernel/arch/x86_64/task/fd.c
run_test seccomp tests/test_seccomp.c tests/host_alloc.c kernel/arch/x86_64/seccomp.c
run_test timekeeping tests/test_timekeeping.c kernel/arch/x86_64/timekeeping.c
run_test psf -Wno-format tests/test_psf.c tests/host_alloc.c kernel/arch/x86_64/psf.c
run_test ext4 tests/test_ext4.c kernel/arch/x86_64/fs/ext4/ext4_csum.c
run_test fat -Uunix -Ikernel/arch/x86_64/fs/fat tests/test_fat.c tests/host_alloc.c \
    kernel/arch/x86_64/fs/fat/fat.c kernel/lib/fsname.c
run_test ipv4 tests/test_ipv4.c kernel/arch/x86_64/drivers/net/ipv4.c
run_test string -ffreestanding \
    -Dmemset=kernel_memset -Dmemcpy=kernel_memcpy -Dmemmove=kernel_memmove -Dmemcmp=kernel_memcmp \
    -Dstrlen=kernel_strlen -Dstrcmp=kernel_strcmp -Dstrncmp=kernel_strncmp \
    -Dstrcpy=kernel_strcpy -Dstrncpy=kernel_strncpy -Dstrchr=kernel_strchr -Dstrrchr=kernel_strrchr \
    -Dprintf=kernel_printf -Dsprintf=kernel_sprintf -Dsnprintf=kernel_snprintf -Dvsnprintf=kernel_vsnprintf \
    tests/test_string.c kernel/lib/string.c
printf 'Host tests passed.\n'
if [ "$mode" = coverage ]; then
    "${GCOV:-gcov}" --json-format --stdout "$test_dir"/*.gcno > "$test_dir/coverage.jsonl"
    python3 tests/coverage.py "$test_dir/coverage.jsonl"
fi
