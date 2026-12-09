#!/bin/sh
set -eu

repo=$1
qemu=$2
accel=$3
cpu=$4
profile=$5
cpus=$6
memory=$7

installed=0
disk=scratch.img
iso=../test.iso
if [ "$profile" = installed-root ]; then
    installed=1
    disk=installed.img
    iso=../installed.iso
fi
mkdir "$profile"
cp --sparse=always "$disk" "$profile/scratch.img"
cp --sparse=always nvme.img usb.img "$profile/"
cd -- "$profile"

printf 'Booting %s with %s, %s CPU(s), and %s MiB RAM\n' "$profile" "$accel" "$cpus" "$memory"
vm=

stop() {
    if [ -n "$vm" ]; then
        kill -TERM "$vm" 2>/dev/null || :
        wait "$vm" || :
    fi
    exit "$1"
}

trap 'stop 129' HUP
trap 'stop 130' INT
trap 'stop 143' TERM
mkfifo serial.pipe
timeout -k 5 "${QEMU_TIMEOUT:-180}" "$qemu" -accel "$accel" -cpu "$cpu" -m "${memory}M" -smp "$cpus" \
    -display none -monitor none -serial stdio -no-reboot -boot d \
    -device ahci,id=ahci0 \
    -drive file=scratch.img,if=none,id=disk0,format=raw \
    -device ide-hd,drive=disk0,bus=ahci0.0 \
    -drive "file=$iso,if=none,id=cd0,media=cdrom,readonly=on" \
    -device ide-cd,drive=cd0,bus=ahci0.1 \
    -drive file=nvme.img,if=none,id=nvme0,format=raw \
    -device nvme,drive=nvme0,serial=lebirun-test \
    -device qemu-xhci,id=xhci \
    -drive file=usb.img,if=none,id=usb0,format=raw \
    -device usb-storage,drive=usb0,bus=xhci.0 \
    -netdev user,id=net0,restrict=on -device virtio-net,netdev=net0 \
    </dev/null >serial.pipe 2>&1 &
vm=$!
panic=0
while IFS= read -r line || [ -n "$line" ]; do
    printf '%s\n' "$line" >&3
    case "$line" in *'!!! KERNEL PANIC !!!'*) panic=1 ;; esac
    if [ "$panic" -eq 1 ]; then
        printf '%s\n' "$line" >&2
        case "$line" in *'*** SYSTEM HALTED ***'*) kill -TERM "$vm" 2>/dev/null || : ;; esac
    else
        case "$line" in
            'LEBIRUN-TEST '*|*'BOOT: '*|*'KERNEL: '*) printf '%s\n' "$line" ;;
        esac
    fi
done <serial.pipe 3>serial.log
qemu_status=0
wait "$vm" || qemu_status=$?
vm=
tr -d '\r' < serial.log > serial.txt

if [ "$qemu_status" -eq 0 ] &&
    awk -v cpus="$cpus" -v installed="$installed" -f "$repo/tests/qemu/results.awk" \
        "$repo/tests/qemu/guest.c" serial.txt; then
    printf 'Checking the scratch ext4 filesystem after shutdown\n'
    dd if=scratch.img of=partition.img bs=1M skip=1 count=32 conv=sparse status=none
    e2fsck -fn partition.img
    if [ "$installed" -eq 1 ]; then
        printf 'installed-persisted\n' > expected
    else
        printf 'lebirun-persisted\n' > expected
    fi
    debugfs -R 'cat /persisted' partition.img > persisted
    if ! cmp -s expected persisted; then
        printf 'The guest file did not persist correctly on disk.\n' >&2
        exit 1
    fi
    printf 'Checking NVMe and USB writes after shutdown\n'
    printf 'nvme-output\n' > expected
    dd if=nvme.img of=persisted bs=1 skip=1536 count=12 status=none
    if ! cmp -s expected persisted; then
        printf 'The guest write did not persist correctly on NVMe.\n' >&2
        exit 1
    fi
    printf 'usb-output\n' > expected
    rm -- persisted
    mcopy -i usb.img ::OUTPUT.TXT persisted
    if ! cmp -s expected persisted; then
        printf 'The guest file did not persist correctly on USB.\n' >&2
        exit 1
    fi
    printf 'QEMU kernel tests passed.\n'
else
    printf 'QEMU kernel tests failed (QEMU exit status %s).\n' "$qemu_status" >&2
    if [ "$panic" -eq 1 ]; then
        printf 'Guest log before the panic\n' >&2
        sed '/!!! KERNEL PANIC !!!/,$d' serial.txt | tail -n 60 >&2
    else
        tail -n 120 serial.txt >&2
    fi
    exit 1
fi
