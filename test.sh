#!/bin/sh
set -eu

usage() {
    printf '%s\n' 'Usage: ./test.sh [command]' \
        '  host                   Run the host kernel tests.' \
        '  coverage               Run the host tests and report GCC coverage.' \
        '  guest-coverage kernel  Trace kernel function entries in QEMU using an unstripped kernel (TCG).' \
        '  qemu [path-to-kernel]   Run integration tests in QEMU using an existing Multiboot2 kernel.' \
        '  all [path-to-kernel]    Run host coverage and all QEMU boot profiles.' \
        '                         Default kernel is sysroot/boot/lebirun.kernel.' \
        '                         Full logs are saved in the directory printed at startup.' \
        '                         QEMU_SEED and QEMU_STRESS_ROUNDS control guest stress.' \
        '  help                   Show this help.'
}

case "${1-help}" in
    help|-h|--help) mode=help ;;
    host) mode=host ;;
    coverage|--coverage) mode=coverage ;;
    guest-coverage) mode=guest-coverage ;;
    qemu|--qemu) mode=qemu ;;
    all) mode=all ;;
    *) usage >&2; exit 2 ;;
esac
if [ "$#" -gt 2 ] || { [ "$#" -eq 2 ] && [ "$mode" != qemu ] &&
    [ "$mode" != all ] && [ "$mode" != guest-coverage ]; } ||
    { [ "$mode" = guest-coverage ] && [ -z "${2:-}" ]; }; then
    usage >&2
    exit 2
fi
if [ "$mode" = help ]; then
    usage
    exit 0
fi

if [ "$mode" = qemu ] || [ "$mode" = all ] || [ "$mode" = guest-coverage ]; then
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

run_host() {
    host_log=$TEST_LOG_DIR/host.log
    printf 'Running host tests (%s)\n' "$1"
    host_status=0
    sh tests/host/run.sh "$1" "$test_dir" >"$host_log" 2>&1 || host_status=$?
    if [ "$host_status" -eq 0 ]; then
        awk 'function summary() {
                 if (group != "") printf "  PASS %-20s %d checks\n", group, checks
             }
             /^Running / { summary(); group = substr($0, 9); checks = 0 }
             /^  PASS / {passed++; checks++}
             /^Host tests passed\./ { summary(); group = "" }
             /^[0-9]+\/[0-9]+ (kernel C files|lines) exercised/ { print }
             END { summary(); printf "Host tests passed (%d checks)\n", passed }' "$host_log"
    else
        tail -n 12 "$host_log" >&2
        printf 'Host tests failed. Full output in %s\n' "$host_log" >&2
    fi
    return "$host_status"
}

stop() {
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
if [ "$mode" = qemu ] || [ "$mode" = all ] || [ "$mode" = guest-coverage ]; then
    sh tests/qemu/run.sh "${kernel:-$PWD/sysroot/boot/lebirun.kernel}" "$test_dir" "$mode" &
    qemu_runner=$!
    wait "$qemu_runner" || failed=1
    qemu_runner=
fi
exit "$failed"
