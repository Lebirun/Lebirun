#!/bin/bash
set -e
. ./config.sh
. ./build.sh

VERBOSE=0
for arg in "$@"; do
  case "$arg" in
    -v|--verbose) VERBOSE=1 ;;
  esac
done

build_output_init "$0" "$@"

CLEAN_START=$(date +%s)

TOTAL_STEPS=0
for PROJECT in $SYSTEM_HEADER_PROJECTS userprog; do
  [ -d "$PROJECT" ] && TOTAL_STEPS=$((TOTAL_STEPS + 1))
done
[ -d "userprog/lebutils" ] && TOTAL_STEPS=$((TOTAL_STEPS + 1))
[ -d "userprog/lsh" ] && TOTAL_STEPS=$((TOTAL_STEPS + 1))
[ -d "userprog/LebInit" ] && TOTAL_STEPS=$((TOTAL_STEPS + 1))
[ -d "userprog/login" ] && TOTAL_STEPS=$((TOTAL_STEPS + 1))
[ -d "libc/lib/ncurses-6.6" ] && TOTAL_STEPS=$((TOTAL_STEPS + 1))
[ -d "userprog/lebinstaller" ] && TOTAL_STEPS=$((TOTAL_STEPS + 1))
[ -d "userprog/liblebui" ] && TOTAL_STEPS=$((TOTAL_STEPS + 1))
TOTAL_STEPS=$((TOTAL_STEPS + 3))
CURRENT_STEP=0

run_clean() {
  _desc="$1"
  shift
  if [ "$VERBOSE" -eq 1 ]; then
    printf "  -> %s\n" "$*"
    "$@" 2>/dev/null || true
  else
    "$@" > /dev/null 2>&1 || true
  fi
}

remove_dir_contents() {
  _dir="$1"
  [ -d "$_dir" ] || return 0
  find "$_dir" -mindepth 1 -maxdepth 1 -exec rm -rf {} + 2>/dev/null || true
}

for PROJECT in $SYSTEM_HEADER_PROJECTS userprog; do
  if [ -d "$PROJECT" ]; then
    stage_start "Cleaning $PROJECT"
    run_clean "Cleaning $PROJECT" sh -c "cd \"$PROJECT\" && $MAKE clean"
    stage_done
  fi
done

if [ -d "userprog/lebutils" ]; then
  stage_start "Cleaning coreutils"
  run_clean "Cleaning lebutils" sh -c "cd userprog/lebutils && $MAKE clean"
  stage_done
fi

if [ -d "userprog/lsh" ]; then
  stage_start "Cleaning lsh"
  if [ -f "userprog/lsh/.build/config.mk" ]; then
    run_clean "Cleaning lsh" sh -c "cd userprog/lsh && $MAKE clean"
  fi
  find userprog/lsh -type f -name '*.o' -delete 2>/dev/null || true
  stage_done
fi

if [ -d "userprog/LebInit" ]; then
  stage_start "Cleaning LebInit"
  run_clean "Cleaning LebInit" sh -c "cd userprog/LebInit && $MAKE clean"
  stage_done
fi

if [ -d "userprog/login" ]; then
  stage_start "Cleaning login"
  run_clean "Cleaning login" sh -c "cd userprog/login && $MAKE clean"
  stage_done
fi

if [ -d "libc/lib/ncurses-6.6" ]; then
  stage_start "Cleaning ncurses"
  run_clean "Cleaning ncurses" sh -c "cd libc/lib/ncurses-6.6 && $MAKE clean"
  rm -rf libc/lib/ncurses-6.6/config.cache 2>/dev/null || true
  find libc/lib/ncurses-6.6 -type f -name '*.o' -delete 2>/dev/null || true
  stage_done
fi

if [ -d "userprog/lebinstaller" ]; then
  stage_start "Cleaning lebinstaller"
  run_clean "Cleaning lebinstaller" sh -c "cd userprog/lebinstaller && $MAKE clean"
  rm -rf userprog/lebinstaller/bin
  stage_done
fi

if [ -d "userprog/liblebui" ]; then
  stage_start "Cleaning liblebui"
  run_clean "Cleaning liblebui" sh -c "cd userprog/liblebui && $MAKE clean"
  rm -rf userprog/liblebui/lib userprog/liblebui/build
  stage_done
fi

stage_start "Removing binaries"
remove_dir_contents root/boot
remove_dir_contents root/bin
remove_dir_contents root/sbin
remove_dir_contents root/usr/bin
remove_dir_contents root/usr/sbin
stage_progress 1 4
find root/lib -mindepth 1 -maxdepth 1 ! -name lke -exec rm -rf {} + 2>/dev/null || true
find root/lib/lke -mindepth 1 -maxdepth 1 -exec rm -f {} + 2>/dev/null || true
if [ -d "modules" ]; then
  run_clean "Cleaning modules" sh -c "cd modules && $MAKE clean"
fi
remove_dir_contents root/usr/lib
remove_dir_contents root/usr/include
stage_progress 2 4
rm -rf root/usr/share/terminfo
rm -rf root/etc/lebpkg/index
rm -rf root/etc/lebpkg/installed
rm -rf userprog/lebutils/bin
rm -f userprog/lsh/lsh userprog/lsh/highlight userprog/lsh/lsh.bin
rm -f userprog/lsh/liblsh.gnu.sym userprog/lsh/liblsh.darwin.sym
rm -rf userprog/lsh/.build userprog/lsh/build-cross
rm -rf userprog/bin
stage_progress 3 4
rm -rf sysroot isodir lebirun.iso
rm -f initrd.img rootfs.img rootfs.squashfs
rm -rf include
rm -rf root/init
rm -rf userprog/lebinstaller/bin

stage_done
stage_start "Cleaning object files"
find userprog/lebutils -type f -name '*.o' -delete 2>/dev/null || true
find kernel -type f -name '*.o' -delete 2>/dev/null || true
stage_progress 1 4
find libc -type f -name '*.o' -delete 2>/dev/null || true
find userprog -type f -name '*.o' -delete 2>/dev/null || true
stage_progress 2 4
find kernel -type f -name '*.d' -delete 2>/dev/null || true
find libc -type f -name '*.d' -delete 2>/dev/null || true
stage_progress 3 4
find userprog -type f -name '*.d' -delete 2>/dev/null || true

stage_done
stage_start "Cleaning kernel & libc artifacts"
rm -f kernel/lebirun.kernel
rm -f kernel/arch/x86_64/user_shell.bin
rm -f kernel/arch/x86_64/user_shell_bin.o
rm -f kernel/arch/x86_64/unifont_bin.o
stage_progress 1 2
rm -rf libc/leblibc/build-x86_64
rm -f libc/lib/libc.a
rm -f libc/lib/crt*.o

stage_done
CLEAN_END=$(date +%s)
CLEAN_DUR=$((CLEAN_END - CLEAN_START))
printf 'Clean complete in %ds!\n' "$CLEAN_DUR"
