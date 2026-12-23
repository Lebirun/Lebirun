#!/bin/sh
set -eu

kernel=$1
work=$2
mode=${3:-qemu}
seed=${4:-1}
guest_cc=${GUESTCC:-cc}
qemu=${QEMU:-qemu-system-x86_64}

if [ "$mode" = bench ]; then
    printf 'Preparing benchmark guest image\n'
else
    printf 'Preparing guest and disk images\n'
fi
setup_log=$TEST_LOG_DIR/setup.log
exec 3>&1 4>&2
exec >"$setup_log" 2>&1
trap 'result=$?; if [ "$result" -ne 0 ]; then
    printf "Guest setup failed. Full output in %s\n" "$setup_log" >&4
    tail -n 12 "$setup_log" >&4
fi' EXIT

if [ ! -f "$kernel" ]; then
    printf 'QEMU requires an existing Multiboot2 kernel at %s.\n' "$kernel" >&2
    exit 1
fi
set -- "$guest_cc" "$qemu" grub-file grub-mkrescue xorriso mksquashfs timeout
if [ "$mode" != bench ]; then
    set -- "$@" mke2fs sfdisk e2fsck debugfs mformat mcopy
fi
for tool do
    if ! command -v "$tool" >/dev/null 2>&1; then
        printf 'Guest setup requires %s.\n' "$tool" >&2
        exit 1
    fi
done
if ! grub-file --is-x86-multiboot2 "$kernel"; then
    printf 'Expected an uncompressed x86 Multiboot2 kernel at %s.\n' "$kernel" >&2
    exit 1
fi
qemu=$(command -v "$qemu")
case "$qemu" in
    /*) ;;
    */*) qemu=$PWD/$qemu ;;
esac
repo=$PWD

rounds=${QEMU_STRESS_ROUNDS:-12}
if [ "$mode" != bench ] && ! awk -v seed="$seed" -v rounds="$rounds" 'BEGIN {
    exit !(seed ~ /^[1-9][0-9]*$/ && seed <= 4294967295 &&
           rounds ~ /^[1-9][0-9]*$/ && rounds <= 134217727)
}'; then
    printf 'The guest seed must be a nonzero uint32 and QEMU_STRESS_ROUNDS a positive integer below 134217728.\n' >&2
    exit 2
fi

if [ "$mode" = guest-coverage ]; then
    command -v addr2line >/dev/null 2>&1 || {
        printf 'Guest coverage requires addr2line.\n' >&2
        exit 1
    }
    nm --defined-only "$kernel" > "$work/kernel.nm"
    awk '$2 ~ /^[tT]$/ && $1 ~ /^ffffffff8/ && !seen[$1]++ {print $1, $3}' \
        "$work/kernel.nm" > "$work/symbols"
    if [ ! -s "$work/symbols" ]; then
        printf 'Guest coverage requires an unstripped kernel with text symbols.\n' >&2
        exit 1
    fi
    awk '{print "0x" $1}' "$work/symbols" > "$work/addresses"
    addr2line -a -e "$kernel" < "$work/addresses" > "$work/symbol-sources"
    find kernel -type f -name '*.c' | LC_ALL=C sort > "$work/kernel-files"
fi

make_ext4_disk() {
    truncate -s 32M "$work/partition.img"
    mke2fs -q -F -t ext4 -b 4096 -O none,has_journal,filetype,extent,sparse_super,metadata_csum \
        -d "$1" "$work/partition.img"
    truncate -s 33M "$2"
    printf 'label: dos\nunit: sectors\n\nstart=2048, size=65536, type=83\n' |
        sfdisk --quiet --no-reread --no-tell-kernel "$2"
    dd if="$work/partition.img" of="$2" bs=1M seek=1 conv=notrunc,sparse status=none
}

mkdir -p "$work/iso/boot/grub" "$work/root/dev" "$work/root/proc" \
    "$work/root/sys" "$work/root/tmp"
guest_source=guest.c
set --
if [ "$mode" = bench ]; then
    guest_source=bench.c
else
    set -- "-DTEST_SEED=${seed}u" "-DTEST_STRESS_ROUNDS=$rounds"
fi
awk '$1 == "#define" && ($2 ~ /^SYSCALL_[A-Z0-9_]+$/ || $2 == "LEBIRUN_SYSCALL_FLAG") &&
     $3 ~ /^(0x[0-9a-fA-F]+u?|[0-9]+)$/ { print }' \
    kernel/arch/x86_64/syscalls/syscall_defs.h > "$work/syscall-numbers.h"
"$guest_cc" -std=gnu11 -O2 -Wall -Wextra -Werror -Wdeclaration-after-statement \
    "$@" \
    -ffreestanding -fomit-frame-pointer -fno-stack-protector -fno-pic -fno-pie \
    -nostdlib -static -Wl,-no-pie -Wl,-Ttext-segment=0x400000 \
    -Wl,-z,noexecstack -Wl,--build-id=none -I"$work" -Ikernel/include \
    "tests/qemu/$guest_source" -o "$work/root/init"

if [ "$mode" != bench ]; then
    mkdir -p "$work/root/mnt/ext4" "$work/root/mnt/iso" "$work/root/mnt/fat" "$work/disk-root"
    printf 'leb\n' > "$work/root/fixture"
    printf 'original\n' > "$work/root/overlay-fixture"
    printf 'optical\n' > "$work/iso/probe.txt"
    printf 'disk fixture\n' > "$work/disk-root/fixture"
    make_ext4_disk "$work/disk-root" "$work/scratch.img"

    truncate -s 2M "$work/nvme.img"
    printf 'nvme-input\n' | dd of="$work/nvme.img" bs=512 seek=2 conv=notrunc status=none
    truncate -s 1440K "$work/usb.img"
    mformat -i "$work/usb.img" -f 1440 ::
    printf 'usb-input\n' > "$work/usb-input"
    mcopy -i "$work/usb.img" "$work/usb-input" ::INPUT.TXT
fi
chmod 1777 "$work/root/tmp"
mksquashfs "$work/root" "$work/iso/boot/rootfs.squashfs" -all-root -comp xz \
    -b 131072 -no-xattrs -no-exports -noappend -no-progress -quiet

cp -- "$kernel" "$work/iso/boot/lebirun.kernel"
cat > "$work/iso/boot/grub/grub.cfg" <<'GRUB'
set timeout=0
set default=0

menuentry "Lebirun kernel tests" {
    multiboot2 /boot/lebirun.kernel
    module2 /boot/rootfs.squashfs
    boot
}
GRUB
grub-mkrescue -d "${GRUB_DIRECTORY:-/usr/lib/grub/i386-pc}" -o "$work/test.iso" "$work/iso"

if [ "$mode" = all ] || [ "$mode" = guest-coverage ] || [ "$mode" = smp ]; then
    cp -R -- "$work/root" "$work/installed-tree"
    printf 'installed root\n' > "$work/installed-tree/installed-fixture"
    make_ext4_disk "$work/installed-tree" "$work/installed.img"
    rm -- "$work/iso/boot/rootfs.squashfs"
    cat > "$work/iso/boot/grub/grub.cfg" <<'GRUB'
set timeout=0
set default=0

menuentry "Lebirun installed root tests" {
    multiboot2 /boot/lebirun.kernel root=/dev/sda1
    boot
}
GRUB
    grub-mkrescue -d "${GRUB_DIRECTORY:-/usr/lib/grub/i386-pc}" -o "$work/installed.iso" "$work/iso"
fi

trap - EXIT
exec 1>&3 2>&4 3>&- 4>&-

cd -- "$work"
accel=tcg
cpu=max
if [ "$mode" != guest-coverage ] && [ -c /dev/kvm ] && [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    accel=kvm
    cpu=host
fi

failed=0
profile_runner=

stop() {
    if [ -n "$profile_runner" ]; then
        kill -TERM "$profile_runner" 2>/dev/null || :
        wait "$profile_runner" || :
    fi
    exit "$1"
}

trap 'stop 129' HUP
trap 'stop 130' INT
trap 'stop 143' TERM

run_profile() {
    sh "$repo/tests/qemu/profile.sh" "$repo" "$qemu" "$accel" "$cpu" "$@" "$seed" "$rounds" &
    profile_runner=$!
    if wait "$profile_runner"; then
        printf '%s: PASS\n' "$1"
    else
        printf '%s: FAIL\n' "$1" >&2
        failed=1
    fi
    profile_runner=
}

if [ "$mode" = bench ]; then
    run_profile bench 1 512
    exit "$failed"
fi
printf 'Guest stress seed %s, %s copy-on-write rounds\n' "$seed" "$rounds"
if [ "$mode" != smp ]; then
    run_profile standard 4 4096
fi
if [ "$mode" != qemu ]; then
    if [ "$mode" != smp ]; then
        run_profile single-cpu 1 512
    fi
    run_profile low-memory 4 256
    run_profile installed-root 4 512
fi
if [ "$mode" = guest-coverage ] && [ "$failed" -eq 0 ]; then
    report=$TEST_LOG_DIR/guest-coverage.tsv
    awk -v report="$report" '
        FNR == NR { addresses[++total] = $1; names[$1] = $2; next }
        { seen[$1] = 1 }
        END {
            print "Address\tEntered\tKernel text symbol" > report
            for (i = 1; i <= total; i++) {
                address = addresses[i]
                found = (address in seen)
                hit += found
                printf "%s\t%s\t%s\n", address, found ? "yes" : "no", names[address] > report
            }
            printf "%d/%d linked kernel text symbol addresses entered in the four guest profiles\n", hit, total
            printf "Guest coverage report saved at %s\n", report
            if (!hit) exit 1
        }' symbols standard/trace-hits single-cpu/trace-hits low-memory/trace-hits installed-root/trace-hits ||
        failed=1
    set -- standard/trace-hits single-cpu/trace-hits low-memory/trace-hits installed-root/trace-hits
    if [ -f host-file-hits ]; then set -- host-file-hits "$@"; fi
    awk -v report="$TEST_LOG_DIR/guest-coverage-files.tsv" -v host_file=host-file-hits \
        -f "$repo/tests/qemu/checks/files.awk" kernel-files symbol-sources "$@" ||
        failed=1
fi
exit "$failed"
