#!/bin/sh
set -eu

usage() {
    printf '%s\n' 'Usage: ./test.sh [command]' \
        '  host                   Run the host kernel tests.' \
        '  coverage               Run the host tests and report GCC coverage.' \
        '  qemu [path-to-kernel]   Run integration tests in QEMU using an existing Multiboot2 kernel.' \
        '  all [path-to-kernel]    Run host coverage and all QEMU boot profiles.' \
        '                         Default kernel is sysroot/boot/lebirun.kernel.' \
        '  help                   Show this help.'
}

case "${1-help}" in
    help|-h|--help) mode=help ;;
    host) mode=host ;;
    coverage|--coverage) mode=coverage ;;
    qemu|--qemu) mode=qemu ;;
    all) mode=all ;;
    *) usage >&2; exit 2 ;;
esac
if [ "$#" -gt 2 ] || { [ "$#" -eq 2 ] && [ "$mode" != qemu ] && [ "$mode" != all ]; }; then
    usage >&2
    exit 2
fi
if [ "$mode" = help ]; then
    usage
    exit 0
fi

if [ "$mode" = qemu ] || [ "$mode" = all ]; then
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
qemu_runner=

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
        if ! sh tests/host/run.sh coverage "$test_dir"; then
            printf 'Host coverage: FAIL\n' >&2
            failed=1
        fi
        ;;
    host|coverage) sh tests/host/run.sh "$mode" "$test_dir" ;;
esac
if [ "$mode" = qemu ] || [ "$mode" = all ]; then
    sh tests/qemu/run.sh "${kernel:-$PWD/sysroot/boot/lebirun.kernel}" "$test_dir" "$mode" &
    qemu_runner=$!
    wait "$qemu_runner" || failed=1
    qemu_runner=
fi
exit "$failed"
