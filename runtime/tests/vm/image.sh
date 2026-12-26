#!/bin/bash
# Fetch the pinned packages and build the virtual machine's kernel and base image in $1.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$1"; D=$(cd "$1" && pwd)
STAMP=$(cat "$HERE/packages.txt" "$HERE/image.sh" | sha256sum | cut -d' ' -f1)
[ "$(cat "$D/stamp" 2>/dev/null)" = "$STAMP" ] && exit 0
mkdir -p "$D/deb"
fetch() {
  local f="$D/deb/$2"
  echo "$2  $f" | sha256sum -c --status 2>/dev/null && return 0
  curl -fsS --retry 4 --max-time 300 -o "$f" "http://ports.ubuntu.com/ubuntu-ports/$1"
  echo "$2  $f" | sha256sum -c --status || { echo "ERROR: wrong checksum: $1"; return 1; }
}
export -f fetch
export D
grep -v '^#' "$HERE/packages.txt" | awk '{print $2, $3}' | xargs -P 6 -L 1 bash -c 'fetch "$1" "$2"' _
rm -rf "$D/tree" "$D/kernel"
mkdir -p "$D/kernel" "$D/tree"/{proc,dev,sys,tmp,bin,ov} \
         "$D/tree/rootfs"/{etc,proc,root,dev,sys,usr/bin,usr/lib,usr/sbin,tmp,var,home,run}
ln -s usr/bin "$D/tree/rootfs/bin"; ln -s usr/sbin "$D/tree/rootfs/sbin"; ln -s usr/lib "$D/tree/rootfs/lib"
grep -v '^#' "$HERE/packages.txt" | while read -r part path sum; do
  case $part in
    kernel) dpkg-deb --fsys-tarfile "$D/deb/$sum" | tar -x -C "$D/kernel" --wildcards './boot/vmlinuz*' ;;
    init)   dpkg-deb --fsys-tarfile "$D/deb/$sum" | tar -x -C "$D/tree" --wildcards --transform='s,.*/busybox$,bin/busybox,' './*bin/busybox' ;;
    rootfs) dpkg-deb --fsys-tarfile "$D/deb/$sum" | tar -x -C "$D/tree/rootfs" --keep-directory-symlink \
              --exclude='*/sitecustomize.py' --exclude='./sbin/ip' --exclude='./usr/share/doc*' --exclude='./usr/share/man*' --exclude='./usr/share/locale*' --exclude='./usr/share/info*' ;;
  esac
done
chmod -R u-s,g-s "$D/tree/rootfs/usr/bin" # they belong to the app's uid, not to root
ln -sf python3.12 "$D/tree/rootfs/usr/bin/python3"
ln -sf dash "$D/tree/rootfs/usr/bin/sh"
echo root:x:0:0:root:/root:/bin/bash > "$D/tree/rootfs/etc/passwd"
cat > "$D/tree/init" <<'X'
#!/bin/busybox sh
/bin/busybox --install -s /bin
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
mkdir -p /dev/pts; mount -t devpts pts /dev/pts; mount -t tmpfs tmp /tmp; chmod 1777 /tmp
export PATH=/bin
sh /ov/vm.sh
echo "@@done"
poweroff -f
X
chmod 755 "$D/tree/init" "$D/tree/bin/busybox"
ln -s busybox "$D/tree/bin/sh"
# The container's files belong to the app's uid (vm.sh runs the runtime as it).
(cd "$D/tree" && find . -path ./rootfs -prune -o -print | cpio -o -H newc -R 0:0 --quiet
 find rootfs | cpio -o -H newc -R 10000:10000 --quiet) | gzip -1 > "$D/base.cpio.gz"
gzip -t "$D/base.cpio.gz"
mv "$D"/kernel/boot/vmlinuz* "$D/vmlinuz"
chmod 644 "$D/vmlinuz"
rm -rf "$D/tree" "$D/kernel"
echo "$STAMP" > "$D/stamp"
