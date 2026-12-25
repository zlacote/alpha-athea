#!/bin/bash
# Build Ayana's arm64 native runtime executables into app/src/main/jniLibs/arm64-v8a/
# so Android's package installer extracts them to nativeLibraryDir (useLegacyPackaging).
# With AYANA_CROSS_OUT=<dir> the same objects are built with the system's clang and lld for a
# plain arm64 Linux (tests/vm); the keeper is then a static glibc executable.
set -euo pipefail
cd "$(dirname "$0")/.."

PAGE="-Wl,-z,max-page-size=16384"
if [ -n "${AYANA_CROSS_OUT:-}" ]; then
OUT="$AYANA_CROSS_OUT"
CC=clang
NM=$(command -v llvm-nm || ls /usr/bin/llvm-nm-* | sort -V | tail -1)
TGT="--target=aarch64-linux-gnu -fuse-ld=lld -Wno-unused-command-line-argument"
HOSTED="-static"
else
NDK="${NDK_HOME:-}"
[ -z "$NDK" ] && [ -n "${NDK_VERSION:-}" ] && NDK="${ANDROID_HOME:-}/ndk/$NDK_VERSION"
[ -d "$NDK" ] || NDK="${ANDROID_NDK_LATEST_HOME:-}"
[ -d "$NDK" ] || { echo "ERROR: no Android NDK found"; exit 1; }
echo "Using NDK: $NDK"

OUT="app/src/main/jniLibs/arm64-v8a"
CC="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/clang"
NM="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-nm"
TGT="--target=aarch64-linux-android31"
HOSTED="-fPIE -pie"
fi
mkdir -p "$OUT" runtime/build/gen runtime/build/obj-arm64

python3 runtime/tools/gen-syscalls.py --arch aarch64 --out-dir runtime/build/gen

CORE_FS="-std=c11 -O2 -ffreestanding -fno-builtin -fno-stack-protector -mgeneral-regs-only -mno-outline-atomics -mbranch-protection=bti -Wall -Wextra -Werror -Wframe-larger-than=512 -Iruntime/core/include -Iruntime/build/gen"
CORE_MODS="filter dispatch util uaccess alloc stacks fd_policy brk elf_load prog_seccomp signals token shared_state keeper_ipc vfd mount ns_uts_time ns_user ns_pid patch snapshot cold cold_restore engine_min"
CORE_OBJS=""
for mod in $CORE_MODS; do
  "$CC" $TGT $CORE_FS -c "runtime/core/runtime/${mod}.c" -o "runtime/build/obj-arm64/${mod}.o"
  CORE_OBJS="$CORE_OBJS runtime/build/obj-arm64/${mod}.o"
done
"$CC" $TGT $CORE_FS -c runtime/core/runtime/main.c -o runtime/build/obj-arm64/main.o
"$CC" $TGT -c runtime/core/runtime/start_aarch64.S -o runtime/build/obj-arm64/start_aarch64.o

# The linker itself defines __executable_start and _end.
for obj in $CORE_OBJS runtime/build/obj-arm64/main.o; do
  undef=$("$NM" -u "$obj" | awk '$2 !~ /^(ayana_.*|mem(cpy|move|set)|__executable_start|_end)$/')
  if [ -n "$undef" ]; then
    echo "ERROR: external symbols in $obj:"
    echo "$undef"
    exit 1
  fi
done
RESOLVED_DEFS=$(for obj in $CORE_OBJS runtime/build/obj-arm64/main.o runtime/build/obj-arm64/start_aarch64.o; do "$NM" --defined-only "$obj" | awk '{print $3}'; done | sort -u)
UNRESOLVED=$(for obj in $CORE_OBJS runtime/build/obj-arm64/main.o; do "$NM" -u "$obj" | awk '$2 ~ /^ayana_/ {print $2}'; done | sort -u | awk '$0 != "ayana_syscalls_aarch64"' | comm -23 - <(echo "$RESOLVED_DEFS"))
if [ -n "$UNRESOLVED" ]; then
  echo "ERROR: unresolved ayana_* symbols in arm64 core objects:"
  echo "$UNRESOLVED"
  exit 1
fi
echo "arm64 freestanding core invariants OK (0 external symbols, stack frames <= 512 B)"

# 1. Fixed-address freestanding container runtime at 0x7f00000000 (1 GB window).
"$CC" $TGT -static -nostdlib -ffreestanding -fno-pie -fno-stack-protector \
  -mgeneral-regs-only -mno-outline-atomics -mbranch-protection=bti -O2 $PAGE \
  -Wl,--image-base=0x7f00000000 \
  -o "$OUT/libayanart.so" \
  runtime/build/obj-arm64/start_aarch64.o runtime/build/obj-arm64/main.o $CORE_OBJS
undef_rt=$("$NM" -u "$OUT/libayanart.so" || true)
if [ -n "$undef_rt" ]; then
  echo "ERROR: undefined symbols in libayanart.so:"
  echo "$undef_rt"
  exit 1
fi

# 2. Container keeper daemon (shared state, VFD server, ptrace cleanup, pidfd watcher).
"$CC" $TGT -std=c11 -O2 $HOSTED -pthread -Wall -Wextra -Werror $PAGE \
  -Iruntime/core/include -Iruntime/keeper \
  -o "$OUT/libayanakeeper.so" \
  runtime/keeper/keeper.c runtime/keeper/cold_save.c runtime/keeper/keeper_main.c \
  runtime/keeper/cgroup.c runtime/keeper/cgroup_srv.c runtime/keeper/hold.c \
  runtime/build/obj-arm64/shared_state.o runtime/build/obj-arm64/snapshot.o runtime/build/obj-arm64/cold.o \
  runtime/build/obj-arm64/patch.o runtime/build/obj-arm64/util.o

# 3. Per-device platform seccomp census helper.
"$CC" $TGT -std=c11 -O2 $HOSTED -Wall -Wextra -Werror $PAGE \
  -o "$OUT/libayanacensus.so" runtime/census/ayana_census.c

echo "Built arm64 runtime binaries:"
ls -lh "$OUT/libayanart.so" "$OUT/libayanakeeper.so" "$OUT/libayanacensus.so"
