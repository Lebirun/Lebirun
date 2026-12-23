#!/bin/sh
set -eu

repo=$1
qemu=$2
accel=$3
cpu=$4
profile=$5
cpus=$6
memory=$7
seed=$8
rounds=$9
serial_log=$TEST_LOG_DIR/$profile.log
disk_log=$TEST_LOG_DIR/$profile-disks.log

installed=0
disk=scratch.img
iso=../test.iso
if [ "$profile" = installed-root ]; then
    installed=1
    disk=installed.img
    iso=../installed.iso
fi
mkdir "$profile"
if [ "$profile" != bench ]; then
    cp --sparse=always "$disk" "$profile/scratch.img"
    cp --sparse=always nvme.img usb.img "$profile/"
fi
cd -- "$profile"

printf 'Booting %s with %s, %s CPU(s), and %s MiB RAM\n' "$profile" "$accel" "$cpus" "$memory"
vm=
trace_reader=

show_failure_log() {
    if [ "$1" -ne 0 ] && [ -s "$serial_log" ]; then
        if [ "$profile" = bench ]; then
            printf 'Benchmark failed. Serial log in %s\n' "$serial_log" >&2
        else
            printf '%s failed with stress seed %s and %s rounds. Serial log in %s\n' \
                "$profile" "$seed" "$rounds" "$serial_log" >&2
        fi
    fi
}

stop() {
    if [ -n "$vm" ]; then
        kill -TERM "$vm" 2>/dev/null || :
        wait "$vm" || :
    fi
    if [ -n "$trace_reader" ]; then
        kill -TERM "$trace_reader" 2>/dev/null || :
        wait "$trace_reader" || :
    fi
    exit "$1"
}

trap 'stop 129' HUP
trap 'stop 130' INT
trap 'stop 143' TERM
trap 'show_failure_log "$?"' EXIT
set --
trace_output=/dev/null
if [ -s ../symbols ]; then
    mkfifo trace.pipe
    awk -f "$repo/tests/qemu/checks/trace.awk" ../symbols trace.pipe > trace-hits &
    trace_reader=$!
    trace_output=trace.pipe
    set -- -d exec,nochain -dfilter 0xffffffff80000000..0xffffffff8fffffff -D /dev/fd/4
fi

if [ "$profile" != bench ]; then
    nic=virtio-net
    if [ "$profile" = single-cpu ]; then nic=e1000; fi
    set -- "$@" \
        -drive file=scratch.img,if=none,id=disk0,format=raw \
        -device ide-hd,drive=disk0,bus=ahci0.0 \
        -drive file=nvme.img,if=none,id=nvme0,format=raw \
        -device nvme,drive=nvme0,serial=lebirun-test \
        -device qemu-xhci,id=xhci \
        -drive file=usb.img,if=none,id=usb0,format=raw \
        -device usb-storage,drive=usb0,bus=xhci.0 \
        -netdev user,id=net0,restrict=on -device "$nic,netdev=net0"
fi
mkfifo serial.pipe
guest_timeout=${QEMU_TIMEOUT:-180}
timeout -k 5 "$guest_timeout" "$qemu" -accel "$accel" -cpu "$cpu" -m "${memory}M" -smp "$cpus" \
    -display none -monitor none -serial stdio -no-reboot -boot d \
    -device ahci,id=ahci0 \
    -drive "file=$iso,if=none,id=cd0,media=cdrom,readonly=on" \
    -device ide-cd,drive=cd0,bus=ahci0.1 \
    "$@" </dev/null >serial.pipe 2>&1 4>"$trace_output" &
vm=$!
panic=0
repeated_fault=0
previous_fault=
progress=
last_check=
last_step=
cr=$(printf '\r')

clear_progress() {
    if [ -n "$progress" ]; then
        printf '\r\033[K'
        progress=
    fi
}

while IFS= read -r line || [ -n "$line" ]; do
    printf '%s\n' "$line" >&3
    line=${line%"$cr"}
    case "$line" in
        'LEBIRUN-TEST RUN '*)
            last_check=${line#LEBIRUN-TEST RUN }
            last_step=
            if [ -t 1 ]; then
                clear_progress
                printf '  RUN %s' "$last_check"
                progress=1
            fi ;;
        'LEBIRUN-TEST STEP '*) last_step=${line#LEBIRUN-TEST STEP } ;;
        'LEBIRUN-BENCH RUN '*) last_check=${line#LEBIRUN-BENCH RUN } ;;
        *'!!! KERNEL PANIC !!!'*)
            clear_progress
            panic=1
            printf 'Guest kernel panic. Last guest check: %s\n' "${last_check:-none}" >&2
            if [ -n "$last_step" ]; then printf 'Last guest step: %s\n' "$last_step" >&2; fi ;;
        'Reason: '*)
            if [ "$panic" -eq 1 ]; then printf '  %s\n' "$line" >&2; fi ;;
        *'*** SYSTEM HALTED ***'*) if [ "$panic" -eq 1 ]; then kill -TERM "$vm" 2>/dev/null || :; fi ;;
    esac
    case "$line" in
        *'] SEGV addr='*)
            fault=${line#*] }
            if [ "$fault" = "$previous_fault" ]; then
                clear_progress
                repeated_fault=1
                printf 'Repeated kernel fault during %s\n  %s\n' "${last_check:-boot}" "$line" >&2
                if [ -n "$last_step" ]; then printf 'Last guest step: %s\n' "$last_step" >&2; fi
                kill -TERM "$vm" 2>/dev/null || :
                break
            fi
            previous_fault=$fault ;;
        *) previous_fault= ;;
    esac
    case "$line" in
        'LEBIRUN-TEST CHECK '*|'LEBIRUN-TEST FAIL '*)
            clear_progress
            printf '  %s\n' "${line#LEBIRUN-TEST }" >&2 ;;
        'LEBIRUN-TEST START') printf '  Guest tests started\n' ;;
        'LEBIRUN-BENCH START') printf '  Running guest benchmarks\n' ;;
        'LEBIRUN-TEST PASS '*|'LEBIRUN-TEST STEP '*|'LEBIRUN-TEST STRESS '*|'LEBIRUN-TEST CPUS '*)
            clear_progress
            printf '  %s\n' "${line#LEBIRUN-TEST }" ;;
        *'BOOT: '*) printf '  %s\n' "$line" ;;
    esac
done <serial.pipe 3>"$serial_log"
clear_progress
qemu_status=0
wait "$vm" || qemu_status=$?
vm=
if [ -n "$trace_reader" ]; then
    wait "$trace_reader"
    trace_reader=
fi
tr -d '\r' < "$serial_log" > serial.txt

if [ "$repeated_fault" -ne 0 ]; then exit 1; fi
if [ "$qemu_status" -eq 124 ]; then
    printf 'QEMU timed out after %s. Last guest check: %s\n' "$guest_timeout" "${last_check:-none}" >&2
    if [ -n "$last_step" ]; then printf 'Last guest step: %s\n' "$last_step" >&2; fi
    exit 1
fi
if [ "$qemu_status" -ne 0 ]; then
    printf 'QEMU exited with status %s. Last guest check: %s\n' \
        "$qemu_status" "${last_check:-none}" >&2
    exit 1
fi
if [ "$profile" = bench ]; then
    LC_ALL=C awk -v accel="$accel" -v cpus="$cpus" -v memory="$memory" -v report=benchmark.tsv \
        -f "$repo/tests/qemu/checks/bench.awk" "$repo/tests/qemu/bench.c" serial.txt
    mv -- benchmark.tsv "$TEST_LOG_DIR/benchmark.tsv"
    printf 'Benchmark report saved at %s\n' "$TEST_LOG_DIR/benchmark.tsv"
    exit 0
fi

if awk -v cpus="$cpus" -v installed="$installed" -f "$repo/tests/qemu/checks/results.awk" \
        "$repo/tests/qemu/guest.c" serial.txt; then
    if [ -s ../symbols ]; then
        if [ ! -s trace-hits ]; then
            printf 'QEMU produced no matching kernel function entries.\n' >&2
            exit 1
        fi
        printf 'Observed %s distinct kernel text symbol entries\n' "$(wc -l < trace-hits)"
    fi
    printf 'Checking ext4, NVMe and USB persistence\n'
    dd if=scratch.img of=partition.img bs=1M skip=1 count=32 conv=sparse status=none
    if ! e2fsck -fn partition.img >"$disk_log" 2>&1; then
        printf 'Scratch ext4 check failed. Details in %s\n' "$disk_log" >&2
        exit 1
    fi
    if [ "$installed" -eq 1 ]; then
        printf 'installed-persisted\n' > expected
    else
        printf 'lebirun-persisted\n' > expected
    fi
    debugfs -R 'cat /persisted' partition.img > persisted 2>>"$disk_log"
    if ! cmp -s expected persisted; then
        printf 'The guest file did not persist correctly on disk.\n' >&2
        exit 1
    fi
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
else
    exit 1
fi
