#!/bin/bash

STATUS_TTY=0
if [ -t 2 ] && [ -n "${TERM:-}" ] && [ "$TERM" != dumb ]; then
  STATUS_TTY=1
fi

build_clock() {
  local stamp=${EPOCHREALTIME:-$SECONDS.000000}
  stamp=${stamp/,/.}
  build_ms=$((10#${stamp%.*} * 1000 + 10#${stamp#*.} / 1000))
  build_tick=$((build_ms / 100))
}

build_load_timings() {
  local i duration weight=0
  local -a timings prefix=(0)

  [[ -n $build_timing_file && -r $build_timing_file ]] || return 0
  mapfile -t timings < "$build_timing_file" || return 0
  (( ${#timings[@]} == build_total )) || return 0
  for ((i = 0; i < build_total; i++)); do
    duration=${timings[i]}
    [[ $duration =~ ^[1-9][0-9]*$ ]] || return 0
    (( duration > 0 && duration <= 9223372036854775 - weight )) || return 0
    weight=$((weight + duration))
    prefix+=("$weight")
  done
  build_weights=("${prefix[@]}")
}

build_save_timings() {
  local temp

  [[ -n $build_timing_file ]] || return 0
  (( build_completed == build_total && ${#build_durations[@]} == build_total )) || return 0
  mkdir -p -- "${build_timing_file%/*}" 2>/dev/null || return 0
  temp=$(mktemp "${build_timing_file}.XXXXXX" 2>/dev/null) || return 0
  if ! printf '%s\n' "${build_durations[@]}" > "$temp" ||
      ! mv -f -- "$temp" "$build_timing_file" 2>/dev/null; then
    rm -f -- "$temp"
  fi
}

build_draw() {
  local rows cols cursor_row cursor_col reply tenths percent elapsed detail width fill bar
  local weight stage_elapsed
  if [[ $build_resized == 1 ]]; then
    read -r rows cols < <(stty size <&"$build_tty") || true
    rows=${rows:-0}
    cols=${cols:-0}
    if (( rows < 1 )); then rows=24; fi
    if (( cols < 1 )); then cols=80; fi
    if (( rows != build_rows )); then
      printf '\e[6n' >&2
      cursor_row= cursor_col=
      if IFS= read -r -t 0.15 -d R -u "$build_tty" reply &&
          [[ $reply =~ $'\e'\[([0-9]+)\;([0-9]+)$ ]]; then
        cursor_row=${BASH_REMATCH[1]}
        cursor_col=${BASH_REMATCH[2]}
        if (( cursor_row == rows && rows > 1 )); then
          if (( build_rows == 0 )); then printf '\r\n' >&2; fi
          cursor_row=$((rows - 1))
          cursor_col=1
        fi
      fi
      printf '\e7' >&2
      if (( build_rows > 1 && build_rows <= rows )); then
        printf '\e[%d;1H\r\e[2K' "$build_rows" >&2
      fi
      printf '\e[r' >&2
      if (( rows > 1 )); then printf '\e[1;%dr' "$((rows - 1))" >&2; fi
      if [[ -n $cursor_row ]]; then
        printf '\e[%d;%dH' "$cursor_row" "$cursor_col" >&2
      else
        printf '\e8' >&2
      fi
    fi
    build_rows=$rows
    build_cols=$cols
    build_resized=0
    build_last_bar=
    build_bar_percent=-1 build_bar_width=0 build_bar_fill=0
  fi
  if (( build_rows <= 1 )); then return; fi

  if (( ${#build_weights[@]} )); then
    weight=0
    if (( build_completed < build_total )); then
      weight=$((build_weights[build_completed + 1] - build_weights[build_completed]))
      if (( build_stage_active && !build_stage_measured )); then
        stage_elapsed=$((build_ms - build_stage_started))
        if (( stage_elapsed < weight )); then
          build_advance_stage "$((900 * stage_elapsed / weight))"
        else
          build_advance_stage "$((1000 - 100 * weight / stage_elapsed))"
        fi
      fi
    fi
    tenths=$(((build_weights[build_completed] * 1000 + weight * build_stage) /
              build_weights[build_total]))
  else
    tenths=$(((build_completed * 1000 + build_stage) / build_total))
  fi
  if (( tenths >= 1000 )); then tenths=999; fi
  printf -v percent '%2d.%d%%' "$((tenths / 10))" "$((tenths % 10))"
  elapsed=$((build_tick - build_started))
  printf -v detail ' %d.%ds' "$((elapsed / 10))" "$((elapsed % 10))"
  if (( tenths != build_bar_percent )); then
    width=$((build_cols - ${#percent} - ${#detail} - 4))
    if (( tenths > 0 && width * tenths / 1000 < build_bar_fill )); then
      width=$(((1000 * build_bar_fill + tenths - 1) / tenths))
    fi
    build_bar_percent=$tenths
    build_bar_width=$width
    build_bar_fill=$((width > 0 ? tenths * width / 1000 : 0))
  fi
  width=$build_bar_width
  bar=$percent
  if (( width > 0 )); then
    fill=$build_bar_fill
    printf -v bar '%*s' "$width" ''
    bar=${bar// /-}
    printf -v reply '%*s' "$fill" ''
    bar="$percent [${reply// /#}${bar:fill}]"
  fi
  bar+=$detail
  bar=${bar:0:build_cols-1}
  if [[ $bar != "$build_last_bar" ]]; then
    build_last_bar=$bar
    printf '\e7\e[%d;1H\r\e[2K%s\e8' "$build_rows" "$bar" >&2
  fi
}

build_advance_stage() {
  local progress=$1
  if (( progress >= 1000 )); then progress=999; fi
  if (( progress > build_stage )); then build_stage=$progress; fi
}

build_line() {
  local line=$1 event count total stamp title whole fraction duration
  [[ -n $line ]] || return 0
  if [[ $line == $'\036'* ]]; then
    IFS=$'\t' read -r event count total stamp title <<< "${line:1}"
    case $event in
      start)
        build_completed=$count build_total=$total
        if (( count == 0 )); then build_load_timings; fi
        build_stage=0 build_stage_started=$stamp build_stage_active=1
        build_stage_measured=0 build_tool=
        if [[ -z ${NO_COLOR:-} ]]; then
          printf '\e[1;36m%s...\e[0m\n' "$title" >&2
        else
          printf '%s...\n' "$title" >&2
        fi
        ;;
      tool) build_tool=$count build_tool_total=0 build_tool_done=0 ;;
      progress)
        build_stage_measured=1
        build_advance_stage "$((count * 1000 / total))"
        ;;
      done)
        duration=$((total - build_stage_started))
        build_durations[count - 1]=$((duration > 0 ? duration : 1))
        build_completed=$count build_stage=0 build_stage_active=0
        build_tool=
        ;;
    esac
    build_force_draw=1
  elif [[ $build_tool == mkinitrd.sh && $line =~ ^Creating\ initrd\ with\ ([0-9]+)\ entries ]]; then
    build_tool_total=${BASH_REMATCH[1]}
    build_stage_measured=1
    printf '%s\n' "$line" >&2
  elif [[ $build_tool == mkinitrd.sh && $build_tool_total -gt 0 &&
          $line =~ ^[[:space:]]*Added\ (DIR|FILE): ]]; then
    build_tool_done=$((build_tool_done + 1))
    build_advance_stage "$((1000 * build_tool_done / build_tool_total))"
    if (( build_verbose )); then printf '%s\n' "$line" >&2; fi
  elif [[ $build_tool == mksquashfs && $line =~ ^[[:space:]]*([0-9]{1,3})%?[[:space:]]*$ ]]; then
    whole=$((10#${BASH_REMATCH[1]}))
    build_stage_measured=1
    build_advance_stage "$((whole * 10))"
  elif [[ $build_tool == grub-mkrescue && $line =~ UPDATE[[:space:]]*:[[:space:]]*([0-9]+)(\.([0-9]+))?%[[:space:]]done ]]; then
    whole=${BASH_REMATCH[1]}
    fraction=${BASH_REMATCH[3]}
    fraction=${fraction:0:1}
    build_stage_measured=1
    build_advance_stage "$((10#$whole * 10 + 10#${fraction:-0}))"
  else
    printf '%s\n' "$line" >&2
  fi
}

build_restore() {
  if [[ -n ${build_pid:-} ]]; then
    kill -TERM -- "-$build_pid" 2>/dev/null || kill -TERM "$build_pid" 2>/dev/null || true
    wait "$build_pid" 2>/dev/null || true
  fi
  if (( build_rows > 1 )); then
    printf '\e7\e[r\e[%d;1H\r\e[2K\e8' "$build_rows" >&2
  fi
  while IFS= read -r -n 1 -t 0.01 -u "$build_tty"; do :; done
  stty "$build_saved_tty" <&"$build_tty" || true
  rm -rf -- "$build_output_dir"
}

build_output_init() {
  local status flags pending= chunk line eof=0 last_tick=-1
  local cache_key cache_dir layout=cold
  if [[ ${BUILD_STATUS_ACTIVE:-0} == 1 || $STATUS_TTY != 1 || ! -t 0 || ! -t 1 ]]; then
    return 0
  fi
  if ! exec {build_tty}<>/dev/tty; then return 0; fi
  if ! build_saved_tty=$(stty -g <&"$build_tty"); then return 0; fi
  build_output_dir=$(mktemp -d)
  if ! mkfifo "$build_output_dir/output"; then
    rm -rf -- "$build_output_dir"
    return 1
  fi
  build_rows=0 build_cols=80 build_resized=1 build_force_draw=1 build_pid=
  build_completed=0 build_total=1 build_stage=0 build_stage_active=0
  build_tool= build_last_bar= build_verbose=${VERBOSE:-0}
  build_bar_percent=-1 build_bar_width=0 build_bar_fill=0
  build_weights=() build_durations=() build_timing_file=
  cache_dir=${XDG_CACHE_HOME:-${HOME:+$HOME/.cache}}
  if [[ -n $cache_dir ]] && cache_key=$(printf '%s' "$PWD" | cksum 2>/dev/null); then
    if [[ -f sysroot/boot/lebirun.kernel ]]; then layout=incremental; fi
    build_timing_file="$cache_dir/lebirun/${cache_key%% *}/${1##*/}-$layout.progress"
  fi
  build_clock
  build_started=$build_tick

  trap build_restore EXIT
  trap 'exit 129' HUP
  trap 'exit 130' INT
  trap 'exit 143' TERM
  trap 'build_resized=1' WINCH
  stty -echo -echonl -icanon min 1 time 0 <&"$build_tty"

  flags=$-
  set -m
  BUILD_STATUS_ACTIVE=1 "$@" < /dev/null > "$build_output_dir/output" 2>&1 &
  build_pid=$!
  if [[ $flags != *m* ]]; then set +m; fi
  exec {build_pipe}<"$build_output_dir/output"

  while (( !eof )); do
    if IFS= read -r -t 0.1 -u "$build_pipe" chunk; then
      pending+="$chunk"$'\n'
    else
      status=$?
      pending+=$chunk
      if (( status <= 128 )); then eof=1; fi
    fi
    build_clock
    while [[ $pending == *[$'\r\n']* ]]; do
      line=${pending%%[$'\r\n']*}
      pending=${pending#*[$'\r\n']}
      build_line "$line"
    done
    if (( build_force_draw || build_resized || build_tick != last_tick )); then
      build_draw
      last_tick=$build_tick build_force_draw=0
    fi
  done
  if [[ -n $pending ]]; then build_line "$pending"; fi
  exec {build_pipe}<&-
  status=0
  wait "$build_pid" || status=$?
  build_pid=
  if (( status == 0 )); then build_save_timings; fi
  exit "$status"
}

build_step_count() {
  local project count=4
  for project in $PROJECTS; do
    count=$((count + 1))
  done
  if [ -d initrd ]; then count=$((count + 1)); fi
  if [ -d root ]; then count=$((count + 1)); fi
  if [ -d modules ]; then count=$((count + 1)); fi
  printf '%d\n' "$count"
}

stage_start() {
  if [ "${BUILD_STATUS_ACTIVE:-0}" -eq 1 ]; then
    build_clock
    printf '\036start\t%d\t%d\t%d\t%s\n' "$CURRENT_STEP" "$TOTAL_STEPS" "$build_ms" "$1" >&2
  elif [ "$STATUS_TTY" -eq 1 ] && [ -z "${NO_COLOR:-}" ]; then
    printf '\033[1;36m%s...\033[0m\n' "$1" >&2
  else
    printf '%s...\n' "$1" >&2
  fi
}

stage_progress() {
  if [ "${BUILD_STATUS_ACTIVE:-0}" -eq 1 ]; then
    printf '\036progress\t%d\t%d\n' "$1" "$2" >&2
  fi
}

stage_done() {
  CURRENT_STEP=$((CURRENT_STEP + 1))
  if [ "$#" -gt 0 ]; then
    printf '  %s\n' "$1" >&2
  fi
  if [ "${BUILD_STATUS_ACTIVE:-0}" -eq 1 ]; then
    build_clock
    printf '\036done\t%d\t%d\n' "$CURRENT_STEP" "$build_ms" >&2
  fi
}

stage_compact() (
  _stage_dir=$(mktemp -d) || exit 1
  trap 'rm -rf -- "$_stage_dir"' EXIT
  trap 'exit 129' HUP
  trap 'exit 130' INT
  trap 'exit 143' TERM
  mkfifo "$_stage_dir/stdout" || exit 1
  while IFS= read -r _stage_line || [ -n "$_stage_line" ]; do
    _stage_label=${_stage_line#"${_stage_line%%[![:space:]]*}"}
    case "$_stage_label" in
      CC[[:space:]]*|CXX[[:space:]]*|LD[[:space:]]*|AR[[:space:]]*|AS[[:space:]]*|\
      STRIP[[:space:]]*|CCLD[[:space:]]*|HOSTCC[[:space:]]*|OBJCOPY[[:space:]]*|\
      GEN[[:space:]]*|INSTALL[[:space:]]*)
        _stage_action=${_stage_label%%[[:space:]]*}
        _stage_target=${_stage_label#"$_stage_action"}
        _stage_target=${_stage_target#"${_stage_target%%[![:space:]]*}"}
        printf '  %-8s%s\n' "$_stage_action" "$_stage_target"
        ;;
      'Installing headers for '*|'Creating initrd with '*)
        printf '%s\n' "$_stage_line"
        ;;
      'Added DIR: '*|'Added FILE: '*)
        if [[ ${BUILD_STATUS_ACTIVE:-0} == 1 && ${1##*/} == mkinitrd.sh ]]; then
          printf '%s\n' "$_stage_line"
        fi
        ;;
    esac
  done < "$_stage_dir/stdout" &
  _stage_reader=$!
  _stage_status=0
  "$@" > "$_stage_dir/stdout" || _stage_status=$?
  wait "$_stage_reader"
  exit "$_stage_status"
)

stage_command() {
  if [ "${BUILD_STATUS_ACTIVE:-0}" -eq 1 ]; then
    printf '\036tool\t%s\n' "${1##*/}" >&2
  fi
  if [ "${VERBOSE:-0}" -eq 1 ]; then
    printf '  -> %s\n' "$*" >&2
    "$@"
  elif [ "$1" = grub-mkrescue ] ||
      { [ "$1" = mksquashfs ] && [ "${BUILD_STATUS_ACTIVE:-0}" -eq 1 ]; }; then
    "$@"
  else
    stage_compact "$@"
  fi
}

stage_run() {
  stage_start "$1"
  shift
  stage_command "$@" || return "$?"
  stage_done
}

if [[ ${BASH_SOURCE[0]} != "$0" ]]; then return; fi

set -e

if [ ! -r ./VERSION ]; then
  printf 'Error: VERSION is missing\n' >&2
  exit 1
fi

OS_VERSION=$(sed -n '1{s/[[:space:]]//g;p;}' ./VERSION)
case "$OS_VERSION" in
  ""|*[!0-9A-Za-z._+-]*)
    printf 'Error: invalid VERSION value: %s\n' "$OS_VERSION" >&2
    exit 1
    ;;
esac

VERBOSE="${VERBOSE:-0}"
for arg in "$@"; do
  case "$arg" in
    -v|--verbose) VERBOSE=1 ;;
  esac
done

. ./config.sh
build_output_init "$0" "$@"

BUILD_START=$(date +%s)
TOTAL_STEPS=${BUILD_STATUS_STEPS:-$(build_step_count)}
CURRENT_STEP=0

stage_run "Installing system headers" ./headers.sh

if [[ -z ${MAKEFLAGS:-} ]]; then
  MAKEFLAGS="-j$(nproc 2>/dev/null || echo 4)"
  if [[ ${BUILD_STATUS_ACTIVE:-0} != 1 ]]; then
    MAKEFLAGS+=" --output-sync=line"
  fi
fi
export MAKEFLAGS V="$VERBOSE"

for PROJECT in $PROJECTS; do
  if [ "$PROJECT" = "libc/leblibc" ]; then
    stage_run "Building $PROJECT" sh -c 'cd "$1" && exec $MAKE DESTDIR="$SYSROOT" ARCH=x86_64 CROSS_COMPILE=x86_64-elf- CC=x86_64-elf-gcc CPPFLAGS="-isystem $SYSROOT$INCLUDEDIR" prefix="$PREFIX" includedir="$INCLUDEDIR" libdir="$LIBDIR" install-libs install-headers' sh "$PROJECT"
  else
    stage_run "Building $PROJECT" sh -c 'cd "$1" && exec $MAKE DESTDIR="$SYSROOT" install' sh "$PROJECT"
  fi
done

stage_run "Building user programs" sh -c 'cd userprog && exec $MAKE all'

if [ -d "modules" ]; then
  stage_run "Building modules" sh -c 'cd modules && exec $MAKE stage'
fi

for _required in root/init; do
  if [ ! -f "$_required" ]; then
    printf "\033[1;31mError: required rootfs file missing: %s\033[0m\n" "$_required"
    exit 1
  fi
done
chmod +x mkinitrd.sh

stage_start "Compiling terminfo"
if [ -f terminfo/linux.ti ] && command -v tic >/dev/null 2>&1; then
  mkdir -p root/usr/share/terminfo
  if stage_command env TERMINFO=root/usr/share/terminfo tic -o root/usr/share/terminfo terminfo/linux.ti; then
    stage_done
  else
    status=$?
    if [ "$status" -ge 128 ]; then exit "$status"; fi
    stage_done "Failed (continuing)"
  fi
else
  stage_done "Skipped (source or tic unavailable)"
fi

if [ -d "initrd" ]; then
  if [ ! -f "initrd.img" ] || [ -n "$(find initrd -newer initrd.img 2>/dev/null | head -1)" ]; then
    stage_run "Building initrd image" ./mkinitrd.sh initrd initrd.img
  else
    stage_start "Building initrd image"
    stage_done "Skipped (up to date)"
  fi
fi

stage_start "Staging system files"
if command -v grub-mkimage >/dev/null 2>&1; then
  mkdir -p root/boot/grub/i386-pc
  GRUB_EARLY_CFG=$(mktemp)
  GRUB_CORE_TMP=root/boot/grub/i386-pc/core.img.tmp
  cat > "$GRUB_EARLY_CFG" <<'GRUBEOF'
set root=(hd0,msdos1)
set prefix=(hd0,msdos1)/boot/grub
insmod normal
normal
GRUBEOF
  if grub-mkimage -O i386-pc -o "$GRUB_CORE_TMP" \
    -c "$GRUB_EARLY_CFG" \
    -p '(hd0,msdos1)/boot/grub' biosdisk part_msdos ext2 multiboot2 normal configfile; then
    mv "$GRUB_CORE_TMP" root/boot/grub/i386-pc/core.img
  else
    rm -f "$GRUB_CORE_TMP"
    printf "\033[0;33mWarning: skipping installed-system GRUB core image; install grub-pc-bin if needed.\033[0m\n"
  fi
  rm -f "$GRUB_EARLY_CFG"
  if [ -f /usr/lib/grub/i386-pc/boot.img ]; then
    cp /usr/lib/grub/i386-pc/boot.img root/boot/grub/i386-pc/boot.img
  fi
fi
stage_progress 1 4

KERNEL_BIN="sysroot/boot/lebirun.kernel"
if [ -f "$KERNEL_BIN" ]; then
  mkdir -p root/boot
  cp "$KERNEL_BIN" root/boot/lebirun.kernel
fi

TOOLCHAIN_HOST="${TOOLCHAIN_HOST:-$(./default-host.sh)}"
TOOLCHAIN_CC="${TOOLCHAIN_CC:-$TOOLCHAIN_HOST-gcc}"
TOOLCHAIN_STRIP="${TOOLCHAIN_STRIP:-$TOOLCHAIN_HOST-strip}"

if [ -d "sysroot/usr/lib" ]; then
  mkdir -p root/usr/lib
  for f in crt1.o crti.o crtn.o libc.a libm.a libpthread.a libdl.a librt.a libcrypt.a libresolv.a libutil.a libxnet.a; do
    [ -f "sysroot/usr/lib/$f" ] && cp "sysroot/usr/lib/$f" "root/usr/lib/$f"
  done

  for f in libgcc.a crtbegin.o crtend.o; do
    _src=$("$TOOLCHAIN_CC" -print-file-name="$f")
    if [ "$_src" != "$f" ] && [ -f "$_src" ]; then
      rm -f "root/usr/lib/$f"
      cp "$_src" "root/usr/lib/$f"
    fi
  done
  for f in root/usr/lib/*.a; do
    [ -f "$f" ] && "$TOOLCHAIN_STRIP" --strip-debug "$f" 2>/dev/null || true
  done
  for f in root/usr/lib/*.o; do
    [ -f "$f" ] && "$TOOLCHAIN_STRIP" --strip-debug "$f" 2>/dev/null || true
  done
fi
if [ -d "sysroot/usr/include" ]; then
  mkdir -p root/usr/include
  cp -R --preserve=timestamps sysroot/usr/include/. root/usr/include/.
fi
if [ -f "libc/user.ld" ]; then
  mkdir -p root/usr/lib
  cp libc/user.ld root/usr/lib/user.ld
fi
for f in root/bin/* root/sbin/*; do
  [ -f "$f" ] && "$TOOLCHAIN_STRIP" --strip-debug "$f" 2>/dev/null || true
done
stage_progress 2 4

if [ -d "root" ]; then
  get_define_version() {
    _file="$1"
    _macro="$2"
    _fallback="$3"
    _ver=$(grep "define $_macro" "$_file" 2>/dev/null | sed 's/.*"\(.*\)".*/\1/')
    if [ -z "$_ver" ]; then _ver="$_fallback"; fi
    printf '%s\n' "$_ver"
  }
  _lebutils_ver=$(get_define_version userprog/lebutils/src/about.h LEBUTILS_VERSION "$OS_VERSION")
  _lebinit_ver=$(get_define_version userprog/LebInit/src/about.h LEBINIT_VERSION "$OS_VERSION")
  mkdir -p root/etc/lebpkg/installed
  write_pkg_db() {
    _pkg="$1"
    _ver="$2"
    _desc="$3"
    _depends="$4"
    _out="root/etc/lebpkg/installed/$_pkg"
    shift 4
    {
      printf 'Package: %s\n' "$_pkg"
      printf 'Status: install ok installed\n'
      printf 'Version: %s\n' "$_ver"
      if [ -n "$_depends" ]; then printf 'Depends: %s\n' "$_depends"; fi
      printf 'Description: %s\n' "$_desc"
      printf 'Files:\n'
      for _f in "$@"; do
        [ -n "$_f" ] && printf '%s\n' "$_f"
      done
    } > "$_out"
  }
  _base_files=$(
    {
      find root/boot -type f 2>/dev/null
      find root/usr/include -type f 2>/dev/null
      [ -f root/etc/lke.autostart ] && printf '%s\n' root/etc/lke.autostart
      [ -f root/etc/lsh/lshrc ] && printf '%s\n' root/etc/lsh/lshrc
      [ -f root/etc/motd ] && printf '%s\n' root/etc/motd
      [ -f root/etc/other/license.txt ] && printf '%s\n' root/etc/other/license.txt
      [ -f root/etc/ssl/certs/ca-certificates.crt ] && printf '%s\n' root/etc/ssl/certs/ca-certificates.crt
    } | sed 's#^root##' | sort
  )
  _lebutils_files=$(
    {
      [ -f root/bin/lebu ] && printf '%s\n' root/bin/lebu
      [ -f root/bin/sudo ] && printf '%s\n' root/bin/sudo
      [ -f root/bin/su ] && printf '%s\n' root/bin/su
      find root/bin root/sbin -maxdepth 1 -type l 2>/dev/null
    } | sed 's#^root##' | grep -v '^/bin/sh$' | sort
  )
  _lebinit_files=$(
    {
      [ -f root/init ] && printf '%s\n' root/init
      [ -f root/sbin/lebinit ] && printf '%s\n' root/sbin/lebinit
      find root/etc/lebinit/services -type f 2>/dev/null
    } | sed 's#^root##' | sort
  )
  write_pkg_db lebirun-base "$OS_VERSION" "Lebirun base system, bootloader, kernel and headers" "" $_base_files
  write_pkg_db lebutils "$_lebutils_ver" "Lebirun core command utilities" "lebirun-base" $_lebutils_files
  write_pkg_db lebinit "$_lebinit_ver" "Lebirun init system" "lebirun-base" $_lebinit_files
fi
stage_progress 3 4

if [ -d "root" ]; then
  mkdir -p root/var/log
  mkdir -p root/dev root/proc root/sys root/tmp root/mnt root/home root/root root/run root/opt root/srv root/media root/var/tmp
  find root -type d -exec chmod 0755 {} +
  find root -type f ! -perm -111 -exec chmod 0644 {} +
  find root -type f -perm -111 -exec chmod 0755 {} +
  [ ! -d root/root ] || chmod 0700 root/root
  [ ! -d root/tmp ] || chmod 1777 root/tmp
  [ ! -d root/var/tmp ] || chmod 1777 root/var/tmp
  [ ! -f root/etc/shadow ] || chmod 0600 root/etc/shadow
  [ ! -f root/bin/sudo ] || chmod 4755 root/bin/sudo
  [ ! -f root/bin/su ] || chmod 4755 root/bin/su
fi
stage_done

if [ -d "root" ]; then
  stage_start "Building SquashFS rootfs"
  if [ ! -f "rootfs.squashfs" ] || [ build.sh -nt rootfs.squashfs ] || [ -n "$(find root -newer rootfs.squashfs 2>/dev/null | head -1)" ]; then
    if ! command -v mksquashfs >/dev/null 2>&1; then
      printf 'Error: mksquashfs not found; install squashfs-tools.\n' >&2
      exit 1
    fi
    rm -f rootfs.squashfs
    SQUASHFS_PROGRESS=-no-progress
    if [ "${BUILD_STATUS_ACTIVE:-0}" -eq 1 ] && mksquashfs -help 2>&1 | grep -q -- '-percentage'; then
      SQUASHFS_PROGRESS=-percentage
    fi
    stage_command mksquashfs root rootfs.squashfs -all-root -comp xz -b 131072 -Xbcj x86 -always-use-fragments -no-xattrs -no-exports -noappend -quiet "$SQUASHFS_PROGRESS" \
      -e usr/include/c++ usr/lib/libstdc++.a usr/lib/libsupc++.a usr/lib/libgcc.a
    stage_done
  else
    stage_done "Skipped (up to date)"
  fi
fi

case "$0" in
  *build.sh)
    BUILD_END=$(date +%s)
    BUILD_DUR=$((BUILD_END - BUILD_START))
    BUILD_MIN=$((BUILD_DUR / 60))
    BUILD_SEC=$((BUILD_DUR % 60))
    if [ "$BUILD_MIN" -gt 0 ]; then
      printf "\033[1;32mBuild complete in %dm%ds!\033[0m\n" "$BUILD_MIN" "$BUILD_SEC"
    else
      printf "\033[1;32mBuild complete in %ds!\033[0m\n" "$BUILD_SEC"
    fi
    ;;
esac
