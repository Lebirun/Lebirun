#!/bin/sh
set -eu

usage() {
    printf '%s\n' 'Usage: ./test.sh [command]' \
        '  host                   Run the host kernel tests.' \
        '  coverage               Run the host tests and report GCC coverage.' \
        '  guest-coverage kernel  Trace kernel function entries in QEMU using an unstripped kernel (TCG).' \
        '  qemu [path-to-kernel]   Run integration tests in QEMU using an existing Multiboot2 kernel.' \
        '  bench [path-to-kernel]  Benchmark kernel operations in QEMU and save a TSV report.' \
        '  all [path-to-kernel]    Run host coverage and all four QEMU integration profiles.' \
        '                         Default kernel is sysroot/boot/lebirun.kernel.' \
        '                         Full logs are saved in the directory printed at startup.' \
        '                         HOST_JOBS controls parallel host tests (default 4).' \
        '                         QEMU_SEED and QEMU_STRESS_ROUNDS control guest stress.' \
        '  help                   Show this help.'
}

case "${1-help}" in
    help|-h|--help) mode=help ;;
    host) mode=host ;;
    coverage|--coverage) mode=coverage ;;
    guest-coverage) mode=guest-coverage ;;
    qemu|--qemu) mode=qemu ;;
    bench|benchmark) mode=bench ;;
    all) mode=all ;;
    *) usage >&2; exit 2 ;;
esac
if [ "$#" -gt 2 ] || { [ "$#" -eq 2 ] && [ "$mode" != qemu ] &&
    [ "$mode" != all ] && [ "$mode" != guest-coverage ] && [ "$mode" != bench ]; } ||
    { [ "$mode" = guest-coverage ] && [ -z "${2:-}" ]; }; then
    usage >&2
    exit 2
fi
if [ "$mode" = help ]; then
    usage
    exit 0
fi

if [ "$mode" = qemu ] || [ "$mode" = all ] || [ "$mode" = guest-coverage ] || [ "$mode" = bench ]; then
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
TEST_LOG_DIR=$(mktemp -d -- "${TMPDIR:-/tmp}/lebirun-test-logs.XXXXXX")
TEST_LOG_DIR=$(cd -- "$TEST_LOG_DIR" && pwd -P)
export TEST_LOG_DIR
printf 'Test logs saved in %s\n' "$TEST_LOG_DIR"
qemu_runner=
host_runner=

run_host() {
    host_log=$TEST_LOG_DIR/host.log
    printf 'Running host tests (%s)\n' "$1"
    host_status=0
    sh tests/host/run.sh "$1" "$test_dir" progress 3>&1 >"$host_log" 2>&1 &
    host_runner=$!
    wait "$host_runner" || host_status=$?
    host_runner=
    if [ "$host_status" -ne 0 ]; then
        printf 'Host tests failed. Full output in %s\n' "$host_log" >&2
    fi
    return "$host_status"
}

stop() {
    if [ -n "$host_runner" ]; then
        kill -TERM "$host_runner" 2>/dev/null || :
        wait "$host_runner" || :
    fi
    if [ -n "$qemu_runner" ]; then
        kill -TERM "$qemu_runner" 2>/dev/null || :
        wait "$qemu_runner" || :
    fi
    exit "$1"
}

trap 'stop 129' HUP
trap 'stop 130' INT
trap 'stop 143' TERM

failed=0
case "$mode" in
    all)
        if ! run_host coverage; then
            failed=1
        fi
        ;;
    host|coverage) run_host "$mode" ;;
esac
if [ "$mode" = qemu ] || [ "$mode" = all ] || [ "$mode" = guest-coverage ] || [ "$mode" = bench ]; then
    sh tests/qemu/run.sh "${kernel:-$PWD/sysroot/boot/lebirun.kernel}" "$test_dir" "$mode" &
    qemu_runner=$!
    wait "$qemu_runner" || failed=1
    qemu_runner=
fi
exit "$failed"
