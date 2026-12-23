#!/bin/sh
set -eu

work=$1
results=tests/qemu/checks/results.awk
cat > "$work/manifest" <<'CASES'
    RUN(test_scheduler_cpu_affinity);
    RUN_LIVE(test_live);
    RUN_INSTALLED(test_disk);
CASES
cat > "$work/live.log" <<'LOG'
LEBIRUN-TEST START
LEBIRUN-TEST RUN test_scheduler_cpu_affinity
LEBIRUN-TEST CPUS 4
LEBIRUN-TEST PASS test_scheduler_cpu_affinity
LEBIRUN-TEST RUN test_live
LEBIRUN-TEST PASS test_live
LEBIRUN-TEST COMPLETE PASS
LOG
sed 's/test_live/test_disk/g' "$work/live.log" > "$work/installed.log"

validate() {
    awk -v "installed=$1" -v "cpus=$2" -f "$results" "$work/manifest" "$3" >/dev/null
}

reject() {
    if validate "$@" 2>"$work/runner-error"; then
        printf 'Guest result parser incorrectly accepted %s\n' "$3" >&2
        exit 1
    fi
}

validate 0 4 "$work/live.log"
validate 1 4 "$work/installed.log"
reject 0 1 "$work/live.log"
reject 1 4 "$work/live.log"
sed '/test_live/d' "$work/live.log" > "$work/skipped.log"
reject 0 4 "$work/skipped.log"
sed '/COMPLETE/d' "$work/live.log" > "$work/incomplete.log"
reject 0 4 "$work/incomplete.log"
cp "$work/live.log" "$work/panic.log"
printf '!!! KERNEL PANIC !!!\n' >> "$work/panic.log"
reject 0 4 "$work/panic.log"
printf '  PASS test_guest_result_validation\n'

printf 'ffffffff80100000 known\nffffffff80100001 cold\n' > "$work/mock-symbols"
cat > "$work/trace" <<'TRACE'
Trace 1: 0x7abcd [00000000/ffffffff80100000/00000000/00000000] known
Trace 2: 0x7abcd [00000000/FFFFFFFF80100000/00000000/00000000] duplicate on another CPU
Trace 3: 0x7abcd [00000000/ffffffff8010000a/00000000/00000000] inside a function
TRACE
test "$(awk -f tests/qemu/checks/trace.awk "$work/mock-symbols" "$work/trace")" = ffffffff80100000
printf '  PASS test_guest_trace_filters_and_deduplicates\n'

printf '%s\n' kernel/arch/x86_64/rtc.c kernel/arch/x86_64/tty.c kernel/kernel/kernel.c > "$work/kernel-files"
cat > "$work/symbol-sources" <<'SOURCES'
0xffffffff80100000
/checkout/kernel/arch/x86_64/rtc.c:10
0xffffffff80100001
arch/x86_64/tty.c:20 (discriminator 1)
0xffffffff80100002
kernel/kernel.c:30
0xffffffff80100003
/checkout/kernel/arch/x86_64/rtc.c:40
0xffffffff80100004
/checkout/kernel/arch/x86_64/start.S:50
SOURCES
printf '%s\n' ffffffff80100000 ffffffff80100004 > "$work/trace-first"
printf '%s\n' ffffffff80100000 ffffffff80100003 ffffffff80100002 > "$work/trace-second"
awk -v report="$work/files.tsv" -f tests/qemu/checks/files.awk "$work/kernel-files" \
    "$work/symbol-sources" "$work/trace-first" "$work/trace-second" > "$work/files-summary"
printf '%b\n' 'Kernel C file\tLinked symbol entries\tObserved symbol entries' \
    'kernel/arch/x86_64/rtc.c\t2\t2' 'kernel/arch/x86_64/tty.c\t1\t0' \
    'kernel/kernel/kernel.c\t1\t1' > "$work/files-expected"
cmp "$work/files-expected" "$work/files.tsv"
IFS= read -r summary < "$work/files-summary"
test "$summary" = '2/3 kernel C files with observed guest symbol entries (3 identifiable in this kernel)'
printf '%s\n' kernel/arch/x86_64/rtc.c kernel/arch/x86_64/tty.c > "$work/host-files"
awk -v report="$work/combined.tsv" -v host_file="$work/host-files" \
    -f tests/qemu/checks/files.awk "$work/kernel-files" "$work/symbol-sources" \
    "$work/host-files" "$work/trace-first" "$work/trace-second" > "$work/combined-summary"
awk '$0 == "3/3 kernel C files exercised by host or guest" { found = 1 } END { exit !found }' \
    "$work/combined-summary"
printf '  PASS test_guest_file_coverage_counts_unique_entries\n'

cat > "$work/bench-manifest" <<'CASES'
    RUN_BENCH(getpid_syscall, 100000, "Get process ID");
    RUN_BENCH(pipe_write_read_1b, 10000, "Pipe write / read (1 B)");
    RUN_BENCH(fork_exit_wait, 2000, "Fork, exit, and wait");
CASES
cat > "$work/bench.log" <<'LOG'
LEBIRUN-BENCH START
LEBIRUN-BENCH RUN getpid_syscall
LEBIRUN-BENCH RESULT getpid_syscall 100000 92629000
LEBIRUN-BENCH RUN pipe_write_read_1b
LEBIRUN-BENCH RESULT pipe_write_read_1b 10000 25535528
LEBIRUN-BENCH RUN fork_exit_wait
LEBIRUN-BENCH RESULT fork_exit_wait 2000 3001000000
LEBIRUN-BENCH COMPLETE
LOG
validate_bench() {
    LC_ALL=C awk -v accel=kvm -v cpus=1 -v memory=512 -v report="$work/bench-report" \
        -f tests/qemu/checks/bench.awk \
        "$work/bench-manifest" "$1"
}

validate_bench "$work/bench.log" > "$work/bench-table"
printf '%b\n' \
    'workload\titerations\telapsed_ns\tns_per_iteration\taccelerator\tvcpus\tmemory_mib' \
    'getpid_syscall\t100000\t92629000\t926.29\tkvm\t1\t512' \
    'pipe_write_read_1b\t10000\t25535528\t2553.55\tkvm\t1\t512' \
    'fork_exit_wait\t2000\t3001000000\t1500500.00\tkvm\t1\t512' > "$work/bench-expected"
cmp "$work/bench-expected" "$work/bench-report"
printf '\n  %-23s  %12s  %12s  %14s\n' \
    'Workload' 'Iterations' 'Total time' 'Per iteration' > "$work/bench-expected"
printf '  %-23s  %12s  %12s  %14s\n' \
    'Get process ID' '100,000' '92.63 ms' '926.29 ns' \
    'Pipe write / read (1 B)' '10,000' '25.54 ms' '2.55 us' \
    'Fork, exit, and wait' '2,000' '3.00 s' '1.50 ms' >> "$work/bench-expected"
printf '\n' >> "$work/bench-expected"
cmp "$work/bench-expected" "$work/bench-table"
rm -- "$work/bench-report"

sed '/fork_exit_wait/d' "$work/bench.log" > "$work/bench-missing.log"
sed 's/100000 92629000/10 92629000/' "$work/bench.log" > "$work/bench-wrong-count.log"
sed 's/100000 92629000/100000 0/' "$work/bench.log" > "$work/bench-zero-time.log"
sed '/COMPLETE/d' "$work/bench.log" > "$work/bench-incomplete.log"
sed '/RESULT getpid_syscall/p' "$work/bench.log" > "$work/bench-duplicate.log"
cp "$work/bench.log" "$work/bench-panic.log"
printf '!!! KERNEL PANIC !!!\n' >> "$work/bench-panic.log"
for scenario in missing wrong-count zero-time incomplete duplicate panic; do
    if validate_bench "$work/bench-$scenario.log" >"$work/bench-table" 2>"$work/runner-error"; then
        printf 'Guest benchmark parser incorrectly accepted %s\n' "$scenario" >&2
        exit 1
    fi
    test ! -s "$work/bench-table"
    test ! -e "$work/bench-report"
done
printf '  PASS test_guest_benchmark_result_validation\n'
