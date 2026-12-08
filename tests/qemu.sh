#!/bin/sh
set -eu

kernel=$1
work=$2
guest_cc=${GUESTCC:-cc}
qemu=${QEMU:-qemu-system-x86_64}

if [ ! -f "$kernel" ]; then
    printf 'QEMU tests require an existing Multiboot2 kernel at %s.\n' "$kernel" >&2
    exit 1
fi
for tool in "$guest_cc" "$qemu" grub-file grub-mkrescue xorriso mksquashfs \
    mke2fs sfdisk e2fsck debugfs timeout; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        printf 'QEMU tests require %s.\n' "$tool" >&2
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

mkdir -p "$work/iso/boot/grub" "$work/root/dev" "$work/root/proc" \
    "$work/root/sys" "$work/root/tmp" "$work/root/mnt/ext4" "$work/root/mnt/iso" \
    "$work/disk-root"
awk '$1 == "#define" && ($2 ~ /^SYSCALL_[A-Z0-9_]+$/ || $2 == "LEBIRUN_SYSCALL_FLAG") &&
     $3 ~ /^(0x[0-9a-fA-F]+u?|[0-9]+)$/ { print }' \
    kernel/arch/x86_64/syscalls/syscall_defs.h > "$work/syscall-numbers.h"
"$guest_cc" -std=gnu11 -O2 -Wall -Wextra -Werror -Wdeclaration-after-statement \
    -ffreestanding -fomit-frame-pointer -fno-stack-protector -fno-pic -fno-pie \
    -nostdlib -static -no-pie -Wl,-Ttext-segment=0x400000 \
    -Wl,-z,noexecstack -Wl,--build-id=none -I"$work" -Ikernel/include \
    tests/guest.c -o "$work/root/init"

printf 'leb\n' > "$work/root/fixture"
printf 'original\n' > "$work/root/overlay-fixture"
printf 'optical\n' > "$work/iso/probe.txt"
printf 'disk fixture\n' > "$work/disk-root/fixture"
chmod 1777 "$work/root/tmp"
mksquashfs "$work/root" "$work/iso/boot/rootfs.squashfs" -all-root -comp xz \
    -b 131072 -no-xattrs -no-exports -noappend -no-progress -quiet

truncate -s 32M "$work/partition.img"
mke2fs -q -F -t ext4 -b 4096 -O none,has_journal,filetype,extent,sparse_super,metadata_csum \
    -d "$work/disk-root" "$work/partition.img"
truncate -s 33M "$work/scratch.img"
printf 'label: dos\nunit: sectors\n\nstart=2048, size=65536, type=83\n' |
    sfdisk --quiet --no-reread --no-tell-kernel "$work/scratch.img"
dd if="$work/partition.img" of="$work/scratch.img" bs=1M seek=1 conv=notrunc,sparse status=none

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

cd -- "$work"
accel=tcg
cpu=max
if [ -c /dev/kvm ] && [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    accel=kvm
    cpu=host
fi

printf 'Booting kernel in QEMU with %s\n' "$accel"
{
    qemu_status=0
    timeout -k 5 "${QEMU_TIMEOUT:-180}" "$qemu" -accel "$accel" -cpu "$cpu" -m 4G -smp 4 \
        -display none -monitor none -serial stdio -no-reboot -boot d \
        -device ahci,id=ahci0 \
        -drive file=scratch.img,if=none,id=disk0,format=raw \
        -device ide-hd,drive=disk0,bus=ahci0.0 \
        -drive file=test.iso,if=none,id=cd0,media=cdrom,readonly=on \
        -device ide-cd,drive=cd0,bus=ahci0.1 \
        -netdev user,id=net0,restrict=on -device virtio-net,netdev=net0 \
        </dev/null 2>&1 || qemu_status=$?
    printf '%s\n' "$qemu_status" > qemu.status
} | {
    while IFS= read -r line || [ -n "$line" ]; do
        printf '%s\n' "$line" >&3
        case "$line" in
            'LEBIRUN-TEST '*|*'BOOT: '*|*'KERNEL: '*|*'!!! KERNEL PANIC !!!'*)
                printf '%s\n' "$line"
                ;;
        esac
    done
} 3>serial.log
read -r qemu_status < qemu.status
tr -d '\r' < serial.log > serial.txt

if [ "$qemu_status" -eq 0 ] &&
    awk -f "$repo/tests/guest-results.awk" "$repo/tests/guest.c" serial.txt >/dev/null; then
    printf 'Checking the scratch ext4 filesystem after shutdown\n'
    dd if=scratch.img of=partition.img bs=1M skip=1 count=32 conv=sparse status=none
    e2fsck -fn partition.img
    printf 'lebirun-persisted\n' > expected
    debugfs -R 'cat /persisted' partition.img > persisted
    if ! cmp -s expected persisted; then
        printf 'The guest file did not persist correctly on disk.\n' >&2
        exit 1
    fi
    printf 'QEMU kernel tests passed.\n'
else
    printf 'QEMU kernel tests failed (QEMU exit status %s). Guest log follows.\n' "$qemu_status" >&2
    tail -n 120 serial.txt >&2
    exit 1
fi
