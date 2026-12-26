#!/bin/bash
# Milestone 1 host build, freestanding invariant checks, and unit test runner.
set -euo pipefail
cd "$(dirname "$0")/../.."

CC="${CC:-gcc}"
NM="${NM:-nm}"
PYTHON="${PYTHON:-python3}"

mkdir -p build/gen build/obj build/bin

echo "=== 1. Generate syscall table and BPF filter ==="
"$PYTHON" tools/gen-syscalls.py --arch aarch64 --out-dir build/gen

echo "=== 2. Compile freestanding core objects + invariant checks ==="
CFLAGS_FS="-std=c11 -O2 -ffreestanding -fno-builtin -fno-stack-protector -mgeneral-regs-only -Wall -Wextra -Werror -Wframe-larger-than=512 -Icore/include -Ibuild/gen"
CORE_MODS=$(tr '\n' ' ' < core/modules.list)
CORE_OBJS=""
for mod in $CORE_MODS; do
  "$CC" $CFLAGS_FS -c "core/runtime/${mod}.c" -o "build/obj/${mod}.o"
  CORE_OBJS="$CORE_OBJS build/obj/${mod}.o"
done

for obj in $CORE_OBJS; do
  undef=$("$NM" -u "$obj" | awk '$2 !~ /^ayana_/')
  if [ -n "$undef" ]; then
    echo "ERROR: unexpected external symbols in $obj:"
    echo "$undef"
    exit 1
  fi
done
echo "  invariants OK: 0 external symbols across all $(echo $CORE_MODS | wc -w) core objects, stack frames <= 512 B"

UACCESS_ARCH_OBJ=""
if [ "$(uname -m)" = "x86_64" ]; then
  "$CC" -c core/runtime/uaccess_x86_64.S -o build/obj/uaccess_x86_64.o
  UACCESS_ARCH_OBJ="build/obj/uaccess_x86_64.o"
fi

# Every ayana_* reference in the core objects must be defined by a core object
# (or the uaccess arch object). Only the generated table symbol, which the test
# binaries provide, is allowed to stay unresolved, as in step 1.
RESOLVED_DEFS=$(for obj in $CORE_OBJS $UACCESS_ARCH_OBJ; do "$NM" --defined-only "$obj" | awk '{print $3}'; done | sort -u)
UNRESOLVED=$(for obj in $CORE_OBJS $UACCESS_ARCH_OBJ; do "$NM" -u "$obj" | awk '$2 ~ /^ayana_/ {print $2}'; done | sort -u | awk '$0 != "ayana_syscalls_aarch64"' | comm -23 - <(echo "$RESOLVED_DEFS"))
if [ -n "$UNRESOLVED" ]; then
  echo "ERROR: ayana_* symbols referenced but not defined in core objects:"
  echo "$UNRESOLVED"
  exit 1
fi
echo "  ayana_* references resolve inside core objects (except ayana_syscalls_aarch64)"

echo "=== 3. Build and run host tests ==="
CFLAGS_HOST="-std=c11 -O2 -Wall -Wextra -Werror -Icore/include -Ibuild/gen"
"$CC" $CFLAGS_HOST -Ikeeper tests/host/test_mounts.c keeper/mounts.c keeper/cgroup.c keeper/hold.c -o build/bin/test_mounts
"$CC" $CFLAGS_HOST tests/host/test_bpf_sim.c build/obj/filter.o build/obj/dispatch.o -o build/bin/test_bpf_sim
"$CC" $CFLAGS_HOST tests/host/test_dispatch.c build/obj/dispatch.o -o build/bin/test_dispatch
"$CC" $CFLAGS_HOST tests/host/test_conformance.c build/obj/filter.o build/obj/dispatch.o -o build/bin/test_conformance
"$CC" $CFLAGS_HOST tests/host/test_step2a_host.c $CORE_OBJS $UACCESS_ARCH_OBJ -o build/bin/test_step2a_host
"$CC" $CFLAGS_HOST tests/host/test_step2b_host.c $CORE_OBJS $UACCESS_ARCH_OBJ -o build/bin/test_step2b_host
"$CC" $CFLAGS_HOST tests/host/test_step2c_host.c $CORE_OBJS $UACCESS_ARCH_OBJ -lpthread -o build/bin/test_step2c_host
"$CC" $CFLAGS_HOST tests/host/test_step3a_host.c $CORE_OBJS $UACCESS_ARCH_OBJ -o build/bin/test_step3a_host
"$CC" $CFLAGS_HOST tests/host/test_step3b_host.c $CORE_OBJS $UACCESS_ARCH_OBJ -o build/bin/test_step3b_host
"$CC" $CFLAGS_HOST -pthread -Ikeeper keeper/keeper.c keeper/mounts.c keeper/userns.c keeper/net.c keeper/cold_save.c keeper/keeper_main.c keeper/cgroup.c keeper/cgroup_srv.c keeper/hold.c keeper/proc_text.c build/obj/shared_state.o build/obj/snapshot.o build/obj/cold.o build/obj/patch.o build/obj/util.o -o build/bin/ayana-keeper
"$CC" $CFLAGS_HOST tests/host/test_step4_host.c $CORE_OBJS $UACCESS_ARCH_OBJ -o build/bin/test_step4_host
"$CC" $CFLAGS_HOST tests/host/test_step5_conformance.c $CORE_OBJS $UACCESS_ARCH_OBJ -o build/bin/test_step5_conformance
"$CC" $CFLAGS_HOST tests/host/test_step8a_host.c $CORE_OBJS $UACCESS_ARCH_OBJ -lpthread -o build/bin/test_step8a_host
"$CC" $CFLAGS_HOST census/ayana_census.c -o build/bin/ayana-census

TO=""
command -v timeout >/dev/null 2>&1 && TO="timeout 60"
$TO ./build/bin/test_mounts
$TO ./build/bin/test_bpf_sim
$TO ./build/bin/test_dispatch
$TO ./build/bin/test_conformance
$TO ./build/bin/test_step2a_host
$TO ./build/bin/test_step2b_host
$TO ./build/bin/test_step2c_host
$TO ./build/bin/test_step3a_host
$TO ./build/bin/test_step3b_host
$TO ./build/bin/test_step4_host
$TO ./build/bin/test_step5_conformance
$TO ./build/bin/test_step8a_host

"$CC" $CFLAGS_HOST tests/host/test_round_a_host.c $CORE_OBJS $UACCESS_ARCH_OBJ -lpthread -o build/bin/test_round_a_host
$TO ./build/bin/test_round_a_host

"$CC" $CFLAGS_HOST tests/host/test_round_b_host.c $CORE_OBJS $UACCESS_ARCH_OBJ -lpthread -o build/bin/test_round_b_host
$TO ./build/bin/test_round_b_host

"$CC" $CFLAGS_HOST tests/host/test_round_d_host.c $CORE_OBJS $UACCESS_ARCH_OBJ -lpthread -o build/bin/test_round_d_host
$TO ./build/bin/test_round_d_host

"$CC" $CFLAGS_HOST tests/host/test_round_f_host.c $CORE_OBJS $UACCESS_ARCH_OBJ -lpthread -o build/bin/test_round_f_host
$TO ./build/bin/test_round_f_host

"$CC" $CFLAGS_HOST tests/host/test_step10a_host.c $CORE_OBJS $UACCESS_ARCH_OBJ -lpthread -o build/bin/test_step10a_host
$TO ./build/bin/test_step10a_host

"$CC" $CFLAGS_HOST tests/host/test_step10b_host.c $CORE_OBJS $UACCESS_ARCH_OBJ -lpthread -o build/bin/test_step10b_host
$TO ./build/bin/test_step10b_host

"$CC" $CFLAGS_HOST -static -Ikeeper tests/host/test_step10c_host.c keeper/cold_save.c keeper/hold.c $CORE_OBJS $UACCESS_ARCH_OBJ -o build/bin/test_step10c_host
$TO ./build/bin/test_step10c_host

"$CC" $CFLAGS_HOST tests/host/test_step11a_host.c $CORE_OBJS $UACCESS_ARCH_OBJ -lpthread -o build/bin/test_step11a_host
$TO ./build/bin/test_step11a_host

"$CC" $CFLAGS_HOST tests/host/test_step11b_host.c $CORE_OBJS $UACCESS_ARCH_OBJ -lpthread -o build/bin/test_step11b_host
$TO ./build/bin/test_step11b_host

"$CC" $CFLAGS_HOST -Ikeeper tests/host/test_cgroup_logic.c keeper/cgroup.c keeper/hold.c -o build/bin/test_cgroup_logic
$TO ./build/bin/test_cgroup_logic

"$CC" $CFLAGS_HOST tests/host/test_step12a_host.c $CORE_OBJS $UACCESS_ARCH_OBJ -lpthread -o build/bin/test_step12a_host
$TO ./build/bin/test_step12a_host
"$CC" $CFLAGS_HOST tests/host/test_identity_host.c $CORE_OBJS $UACCESS_ARCH_OBJ -lpthread -o build/bin/test_identity_host
$TO ./build/bin/test_identity_host
$TO ./build/bin/ayana-census >/dev/null && echo "  ayana_census: OK"
