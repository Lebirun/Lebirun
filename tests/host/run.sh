#!/bin/sh
set -eu

mode=$1
test_dir=$2
if [ "$#" -eq 2 ]; then exec 3>/dev/null; fi

jobs=${HOST_JOBS:-4}
case "$jobs" in
    *[!0-9]*) jobs=0 ;;
esac
if ! [ "$jobs" -gt 0 ] 2>/dev/null; then
    printf 'HOST_JOBS must be a positive integer.\n' >&3
    exit 2
fi

pending=
running=0
passed=0
failed=0

compiler=${HOSTCC:-cc}
if [ "$mode" = coverage ]; then
    compiler=${HOSTCC:-gcc}
fi

run_group() {
    name=$1
    shift
    printf 'Running %s\n' "$name"
    if [ "$mode" = coverage ]; then
        set -- --coverage "$@"
    fi
    child=
    trap 'if [ -n "$child" ]; then kill -TERM "$child" 2>/dev/null || :; wait "$child" || :; fi; exit 1' HUP INT TERM
    "$compiler" -std=gnu11 -Wall -Wextra \
        -ffunction-sections -fdata-sections -Wl,--gc-sections \
        -Ikernel/include -Itests/host/support "$@" -o "$test_dir/$name" &
    child=$!
    wait "$child"
    exec "$test_dir/$name"
}

report_group() {
    cat "$2"
    if [ "$3" -eq 0 ]; then
        checks=$(awk '/^  PASS / { count++ } END { print count + 0 }' "$2")
        printf '  PASS %-20s %d checks\n' "$1" "$checks" >&3
        passed=$((passed + checks))
    else
        printf '  FAIL %s\n' "$1" >&3
        tail -n 12 "$2" >&3
        failed=1
    fi
}

collect_test() {
    set -- $pending
    job=$1
    shift
    group=${job#*:}
    status=0
    wait "${job%%:*}" || status=$?
    pending=$*
    running=$((running - 1))
    report_group "$group" "$test_dir/$group.log" "$status"
}

stop() {
    for job in $pending; do kill -TERM "${job%%:*}" 2>/dev/null || :; done
    wait || :
    exit 1
}

trap stop HUP INT TERM

run_test() {
    run_group "$@" >"$test_dir/$1.log" 2>&1 &
    pending="$pending $!:$1"
    running=$((running + 1))
    if [ "$running" -ge "$jobs" ]; then collect_test; fi
}

run_test fsname tests/host/fs/test_fsname.c kernel/lib/fsname.c
run_test crypto tests/host/core/test_crypto.c kernel/crypto/sha256.c kernel/crypto/sha512.c kernel/crypto/hmac.c
run_test cmdline tests/host/core/test_cmdline.c tests/host/support/host_alloc.c kernel/arch/x86_64/cmdline.c
run_test partition tests/host/storage/test_partition.c tests/host/support/host_alloc.c kernel/arch/x86_64/fs/partition.c
run_test blkdev tests/host/storage/test_blkdev.c tests/host/support/host_alloc.c kernel/arch/x86_64/blkdev.c
run_test xz -Ikernel/arch/x86_64/xz tests/host/core/test_xz.c tests/host/support/host_alloc.c kernel/arch/x86_64/xz/xz.c
run_test elf tests/host/core/test_elf.c kernel/arch/x86_64/elf.c
run_test vma tests/host/memory/test_vma.c tests/host/support/host_alloc.c kernel/arch/x86_64/task/vma.c
run_test pmm -mno-red-zone -include tests/host/support/host_phys_map.h \
    tests/host/memory/test_pmm.c tests/host/support/host_alloc.c \
    kernel/arch/x86_64/mem/pmm.c kernel/arch/x86_64/mem/globals.c
run_test page_tables -mno-red-zone -Wno-format -include tests/host/support/host_page_slots.h \
    -Wl,--wrap=pt_direct_ptr -Wl,--wrap=pt_ensure_phys_mapped \
    -Wl,--wrap=vmm_map_page_pae -Wl,--wrap=vmm_unmap_page_pae \
    tests/host/memory/test_page_tables.c tests/host/support/host_alloc.c \
    kernel/arch/x86_64/mem/globals.c kernel/arch/x86_64/mem/pt.c kernel/arch/x86_64/mem/vmm.c \
    kernel/arch/x86_64/mem/vmm_map.c kernel/arch/x86_64/mem/vmm_pd.c \
    kernel/arch/x86_64/mem/demand.c kernel/arch/x86_64/mem/kstack.c
run_test fd -pthread -Ikernel/arch/x86_64/task tests/host/core/test_fd.c tests/host/support/host_alloc.c kernel/arch/x86_64/task/fd.c
run_test task_state -Ikernel/arch/x86_64/task -Wl,--wrap=task_ptr_valid \
    tests/host/core/test_task_state.c tests/host/support/host_alloc.c \
    kernel/arch/x86_64/task/task.c kernel/arch/x86_64/task/wait.c kernel/arch/x86_64/task/fpu.c \
    kernel/arch/x86_64/task/futex.c kernel/arch/x86_64/task/ksm.c kernel/arch/x86_64/task/reclaim.c
run_test syscall_state -Wno-format -mno-red-zone -include tests/host/support/host_irq.h -Ikernel/arch/x86_64 \
    tests/host/core/test_syscall_state.c tests/host/support/host_alloc.c \
    kernel/arch/x86_64/syscalls/syscall_main.c kernel/arch/x86_64/syscalls/syscall_ids.c \
    kernel/arch/x86_64/syscalls/syscall_signal.c
run_test seccomp tests/host/core/test_seccomp.c tests/host/support/host_alloc.c kernel/arch/x86_64/seccomp.c
run_test uaccess tests/host/core/test_uaccess.c tests/host/support/host_alloc.c kernel/arch/x86_64/uaccess.c
run_test timekeeping tests/host/core/test_timekeeping.c kernel/arch/x86_64/timekeeping.c
run_test rtc -include tests/host/support/rtc_io.h tests/host/core/test_rtc.c kernel/arch/x86_64/rtc.c
run_test psf -Wno-format tests/host/core/test_psf.c tests/host/support/host_alloc.c kernel/arch/x86_64/psf.c
run_test hid -mno-red-zone -include tests/host/support/host_irq.h \
    tests/host/core/test_hid.c tests/host/support/host_alloc.c \
    kernel/arch/x86_64/drivers/usb/hid-kbd.c kernel/arch/x86_64/drivers/usb/hid-mouse.c \
    kernel/arch/x86_64/mouse.c kernel/arch/x86_64/evdev.c
run_test ext4 tests/host/fs/test_ext4.c kernel/arch/x86_64/fs/ext4/ext4_csum.c \
    kernel/arch/x86_64/fs/ext4/ext4_super.c
run_test ext4_extent tests/host/fs/test_ext4_extent.c \
    kernel/arch/x86_64/fs/ext4/ext4_extent.c kernel/arch/x86_64/fs/ext4/ext4_inode.c \
    kernel/arch/x86_64/fs/ext4/ext4_csum.c
run_test ext4_io -Wno-format tests/host/fs/test_ext4_io.c tests/host/support/host_alloc.c \
    kernel/arch/x86_64/fs/ext4/ext4.c kernel/arch/x86_64/fs/ext4/ext4_block.c \
    kernel/arch/x86_64/fs/ext4/ext4_super.c kernel/arch/x86_64/fs/ext4/ext4_inode.c \
    kernel/arch/x86_64/fs/ext4/ext4_dir.c kernel/arch/x86_64/fs/ext4/ext4_file.c \
    kernel/arch/x86_64/fs/ext4/ext4_extent.c kernel/arch/x86_64/fs/ext4/ext4_csum.c \
    kernel/arch/x86_64/fs/ext4/ext4_journal.c
run_test vfs_sysfs -Wno-format -Wl,--wrap=vfs_register_fs \
    tests/host/fs/test_sysfs.c tests/host/support/host_alloc.c \
    kernel/arch/x86_64/fs/misc/sysfs.c kernel/arch/x86_64/vfs.c
run_test fat -Uunix -Wno-format -Ikernel/arch/x86_64/fs/fat \
    -Wl,--wrap=vfs_register_fs -Wl,--wrap=vfs_namei -Wl,--wrap=vfs_release -Wl,--wrap=vfs_close \
    tests/host/fs/test_fat.c tests/host/support/host_alloc.c kernel/arch/x86_64/vfs.c \
    kernel/arch/x86_64/fs/fat/fat.c kernel/arch/x86_64/fs/fat/fat_vfs.c kernel/lib/fsname.c
run_test initrd_ramfs -Wno-format -Wl,--wrap=vfs_register_fs -Ikernel/arch/x86_64/syscalls \
    tests/host/fs/test_initrd_ramfs.c tests/host/support/host_alloc.c kernel/arch/x86_64/vfs.c \
    kernel/arch/x86_64/initrd.c kernel/arch/x86_64/ramfs.c kernel/arch/x86_64/mutex.c \
    kernel/arch/x86_64/syscalls/syscall_vfs.c kernel/arch/x86_64/syscalls/syscall_initrd.c \
    kernel/arch/x86_64/syscalls/syscall_time.c
run_test exfat tests/host/fs/test_exfat.c tests/host/support/host_alloc.c \
    kernel/arch/x86_64/fs/exfat.c kernel/lib/fsname.c
run_test iso9660 tests/host/fs/test_iso9660.c tests/host/support/host_alloc.c kernel/arch/x86_64/fs/iso9660.c
run_test ipv4 tests/host/net/test_ipv4.c kernel/arch/x86_64/drivers/net/ipv4.c
run_test ipv6 tests/host/net/test_ipv6.c kernel/arch/x86_64/drivers/net/ipv6.c
run_test udp -include tests/host/support/host_irq.h -Wl,--wrap=ipv4_send_frame -Wl,--wrap=ipv6_send \
    tests/host/net/test_udp.c tests/host/support/host_alloc.c \
    kernel/arch/x86_64/drivers/net/udp.c kernel/arch/x86_64/drivers/net/ipv4.c \
    kernel/arch/x86_64/drivers/net/ipv6.c
run_test network_link tests/host/net/test_link.c tests/host/support/host_alloc.c \
    kernel/arch/x86_64/drivers/net/netif.c kernel/arch/x86_64/drivers/net/ethernet.c \
    kernel/arch/x86_64/drivers/net/arp.c kernel/arch/x86_64/drivers/net/net.c
run_test icmp -include tests/host/support/host_irq.h -Wl,--wrap=ipv4_send -Wl,--wrap=ipv6_send \
    tests/host/net/test_icmp.c tests/host/support/host_alloc.c \
    kernel/arch/x86_64/drivers/net/icmp.c kernel/arch/x86_64/drivers/net/icmpv6.c \
    kernel/arch/x86_64/drivers/net/ipv4.c kernel/arch/x86_64/drivers/net/ipv6.c \
    kernel/arch/x86_64/drivers/net/net.c
run_test dhcp tests/host/net/test_dhcp.c kernel/arch/x86_64/drivers/net/dhcp.c \
    kernel/arch/x86_64/drivers/net/netif.c kernel/arch/x86_64/drivers/net/net.c
run_test stream_config -mno-red-zone -Wno-format -include tests/host/support/host_irq.h -Ikernel/arch/x86_64 \
    tests/host/net/test_stream_config.c tests/host/support/host_alloc.c \
    kernel/arch/x86_64/drivers/net/dns.c kernel/arch/x86_64/drivers/net/tcp.c
run_test vfl -mno-red-zone -Ikernel/arch/x86_64/vfl \
    tests/host/core/test_vfl_decode.c kernel/arch/x86_64/vfl/vfl_decode.c
run_test vfl_execution -mno-red-zone -Ikernel/arch/x86_64/vfl \
    -Wl,--wrap=vfl_pages_alloc -Wl,--wrap=vfl_pages_free \
    tests/host/core/test_vfl_execution.c tests/host/support/host_alloc.c \
    kernel/arch/x86_64/vfl/vfl_step.c kernel/arch/x86_64/vfl/vfl_decode.c \
    kernel/arch/x86_64/vfl/vfl_mmu.c kernel/arch/x86_64/vfl/vfl_emu.c \
    kernel/arch/x86_64/vfl/vfl_hot.c kernel/arch/x86_64/vfl/vfl_apic.c \
    kernel/arch/x86_64/vfl/vfl_run.c kernel/arch/x86_64/vfl/vfl_core.c \
    kernel/arch/x86_64/vfl/vfl_simd.c kernel/arch/x86_64/vfl/vfl_simd_sse.c \
    kernel/arch/x86_64/vfl/vfl_simd_arith.c kernel/arch/x86_64/vfl/vfl_simd_int.c \
    kernel/arch/x86_64/vfl/vfl_simd_38_3a.c kernel/arch/x86_64/vfl/vfl_simd_avx.c \
    kernel/arch/x86_64/vfl/vfl_simd_avx2.c kernel/arch/x86_64/vfl/vfl_simd_x87.c
run_test string -ffreestanding \
    -Dmemset=kernel_memset -Dmemcpy=kernel_memcpy -Dmemmove=kernel_memmove -Dmemcmp=kernel_memcmp \
    -Dstrlen=kernel_strlen -Dstrcmp=kernel_strcmp -Dstrncmp=kernel_strncmp \
    -Dstrcpy=kernel_strcpy -Dstrncpy=kernel_strncpy -Dstrchr=kernel_strchr -Dstrrchr=kernel_strrchr \
    -Dprintf=kernel_printf -Dsprintf=kernel_sprintf -Dsnprintf=kernel_snprintf -Dvsnprintf=kernel_vsnprintf \
    tests/host/core/test_string.c kernel/lib/string.c
while [ "$running" -gt 0 ]; do collect_test; done
printf 'Running guest runner checks\n'
runner_status=0
sh tests/qemu/checks/test_runner.sh "$test_dir" >"$test_dir/runner.log" 2>&1 || runner_status=$?
report_group 'guest runner checks' "$test_dir/runner.log" "$runner_status"
if [ "$failed" -ne 0 ]; then exit 1; fi
printf 'Host tests passed.\n'
if [ "$mode" = coverage ]; then
    printf 'Collecting kernel coverage\n' >&3
    "${GCOV:-gcov}" --stdout "$test_dir"/*.gcno > "$test_dir/coverage.gcov"
    find kernel -type f -name '*.c' > "$test_dir/kernel-files"
    LC_ALL=C sort -o "$test_dir/kernel-files" "$test_dir/kernel-files"
    awk -v hits="$test_dir/host-file-hits" -f tests/host/coverage.awk \
        "$test_dir/kernel-files" "$test_dir/coverage.gcov" > "$test_dir/coverage-summary"
    cat "$test_dir/coverage-summary"
    awk '/^[0-9]+\/[0-9]+ (kernel C files|lines) exercised/' "$test_dir/coverage-summary" >&3
fi
printf 'Host tests passed (%d checks)\n' "$passed" >&3
