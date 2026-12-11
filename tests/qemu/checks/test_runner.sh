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
