#!/bin/bash
# Run the runtime on a real arm64 Linux kernel in an emulated machine and compare what
# programs see inside a container with what they see natively.
#   run.sh [scenario ...]     scenarios are the files of scenarios/ without .sh
# AYANA_VM_JOBS: machines at a time. AYANA_VM_KEEP=1 keeps the logs of passed scenarios.
set -euo pipefail
cd "$(dirname "$0")/../.."
HERE=tests/vm; B=build/vm
bash $HERE/image.sh $B
AYANA_CROSS_OUT=$PWD/$B/bin bash build_android.sh > $B/build.log 2>&1 || { tail -30 $B/build.log; exit 1; }
mkdir -p $B/files
for f in $HERE/*.c; do
  aarch64-linux-gnu-gcc -std=gnu11 -static -O2 -Wall -Wextra -Werror -o "$B/files/$(basename "$f" .c)" "$f"
done
cp $HERE/scenarios/*.py ../app/src/main/assets/ayana $B/files/

machine() {
  local s=$1 w; w=$(mktemp -d "$B/run.$s.XXXX")
  mkdir -p "$w/ov/files"
  cp $B/files/* "$w/ov/files/"
  cp $HERE/vm.sh "$w/ov/"
  cp $B/bin/libayanart.so "$w/ov/rt"; cp $B/bin/libayanakeeper.so "$w/ov/keeper"; cp $B/bin/libayanacensus.so "$w/ov/census"
  cp $B/files/asuser "$w/ov/"
  if grep -q '^# outside' "$HERE/scenarios/$s.sh"; then cp "$HERE/scenarios/$s.sh" "$w/ov/outside.sh"
  else cp "$HERE/scenarios/$s.sh" "$w/ov/scenario.sh"; fi
  (cd "$w" && find ov | cpio -o -H newc -R 0:0 --quiet | gzip -1) > "$w/ov.gz"
  cat $B/base.cpio.gz "$w/ov.gz" > "$w/initrd"
  timeout ${AYANA_VM_TIMEOUT:-150} qemu-system-aarch64 -M virt -cpu max,pauth-impdef=on -smp 2 -m 2G \
    -accel tcg,thread=multi -nic none -nographic -no-reboot -kernel $B/vmlinuz -initrd "$w/initrd" \
    -append "console=ttyAMA0 quiet panic=-1" < /dev/null > "$B/$s.log" 2>&1 || true
  rm -rf "$w"
  if python3 $HERE/compare.py "$s" "$B/$s.log"; then [ -n "${AYANA_VM_KEEP:-}" ] || rm -f "$B/$s.log"
  else touch "$B/failed.$s"; fi
}
export -f machine; export HERE B

rm -f $B/failed.*
[ $# -gt 0 ] || set -- $(basename -s .sh $HERE/scenarios/*.sh)
JOBS=${AYANA_VM_JOBS:-$(( ($(nproc) * 3 + 3) / 4 ))}
printf '%s\n' "$@" | xargs -P "$JOBS" -I{} bash -c 'set -euo pipefail; machine {}'
if compgen -G "$B/failed.*" > /dev/null; then echo "FAIL: vm: $(cd $B && ls failed.* | tr '\n' ' ')"; exit 1; fi
echo "vm: all $# scenarios ok"
