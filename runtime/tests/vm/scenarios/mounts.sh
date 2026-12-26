# Mounts that every process sees, and namespaces of one's own: the same as on Linux.
PATH=/usr/sbin:/usr/bin
mkdir -p /tmp/a/sub /tmp/m /tmp/n /tmp/o; echo in-a > /tmp/a/f; echo in-n > /tmp/n/f; echo x > /tmp/file; cd /tmp
at() { sed -n "s,^[^ ]* \($1\) [^ ]* \(r[ow]\).*,\1 \2,p" /proc/mounts; } # the lines of a place
same() { [ "$1" = "$2" ] && echo same || echo different; }
echo "== one directory in two places"
mount --bind /tmp/a /tmp/m; echo $?; cat /tmp/m/f; echo two > /tmp/m/g; cat /tmp/a/g; at /tmp/m
sh -c 'cat /tmp/m/g; ls /tmp/m'; mountpoint /tmp/m; rmdir /tmp/m; mv /tmp/m /tmp/m2; cd /tmp/m/sub; pwd -P; cd /tmp
umount /tmp/m; echo $?; ls /tmp/m; umount /tmp/m; echo $?; mountpoint /tmp/m
echo "== a file over a file"
mount --bind /tmp/a/f /tmp/file; cat /tmp/file; echo changed > /tmp/file; cat /tmp/a/f; mount --bind /tmp/a /tmp/file; echo $?; umount /tmp/file; cat /tmp/file; echo in-a > /tmp/a/f
echo "== read-only"
mount -o bind,ro /tmp/a /tmp/m; echo $?; at /tmp/m; touch /tmp/m/new; sh -c 'echo x > /tmp/m/f'; rm /tmp/m/f; mkdir /tmp/m/d; touch /tmp/a/new && rm /tmp/a/new
mount -o remount,bind,rw /tmp/m; at /tmp/m; touch /tmp/m/new && rm /tmp/m/new; umount /tmp/m
echo "== a tmpfs"
mount -t tmpfs -o size=1m,mode=750,uid=7,gid=8 none /tmp/m; stat -c '%a %u %g %F' /tmp/m; ls -A /tmp/m; echo t > /tmp/m/t; sh -c 'cat /tmp/m/t'; ls /tmp/m
grep -o ' /tmp/m [^ ]*' /proc/mounts; findmnt -no TARGET,FSTYPE /tmp/m
mount -t tmpfs none /tmp/n; stat -c %a /tmp/n; ls -A /tmp/n; echo n > /tmp/n/n; ls /tmp/m; umount /tmp/n /tmp/m; ls /tmp/m; cat /tmp/n/f
mount -t tmpfs none /tmp/m; ls -A /tmp/m; umount /tmp/m
echo "== one over another"
mount --bind /tmp/a /tmp/m; mount --bind /tmp/n /tmp/m; cat /tmp/m/f; at /tmp/m; umount /tmp/m; cat /tmp/m/f; umount /tmp/m; ls /tmp/m
echo "== with what is mounted below"
mount -t tmpfs none /tmp/a/sub; echo s > /tmp/a/sub/s; mount --bind /tmp/a /tmp/m; ls /tmp/m/sub; umount /tmp/m; mount --rbind /tmp/a /tmp/m; cat /tmp/m/sub/s
umount /tmp/m; echo $?; umount -R /tmp/m; echo $?; at /tmp/m; at /tmp/a/sub; umount /tmp/a/sub; ls /tmp/a/sub
echo "== moved"
mount -t tmpfs none /tmp/m; echo v > /tmp/m/v; mount --make-private /tmp/m; mount --move /tmp/m /tmp/o; echo $?; ls /tmp/m; cat /tmp/o/v; umount /tmp/o; umount -l /tmp/o; echo $?
echo "== proc and dev in another place"
mkdir -p /tmp/r/proc /tmp/r/dev; mount -t proc proc /tmp/r/proc; head -c 5 /tmp/r/proc/self/status; echo; ls /tmp/r/proc | grep -c self; mount --bind /dev /tmp/r/dev; echo x > /tmp/r/dev/null; echo $?; umount /tmp/r/dev /tmp/r/proc; ls /tmp/r/proc /tmp/r/dev
echo "== what cannot be"
mount --bind /tmp/none /tmp/m; mount -t tmpfs none /tmp/none; mount -t bogus none /tmp/m; mount -t tmpfs none /tmp/file; umount /tmp/none; umount /tmp/a
/root/nscalls
echo "== mounts of its own"
unshare -m sh -c 'mount -t tmpfs none /tmp/m && echo own > /tmp/m/own; ls /tmp/m; sh -c "cat /tmp/m/own"; mountpoint /tmp/m'; ls -A /tmp/m; at /tmp/m
mount -t tmpfs none /tmp/n; echo kept > /tmp/n/k; cd /tmp/n; umount /tmp/n; echo $?; cd /tmp; exec 5</tmp/n/k; umount /tmp/n; echo $?; cat <&5; umount -l /tmp/n; echo $?; ls -A /tmp/n; exec 5<&-
mount -t tmpfs none /tmp/n; cd /tmp/n; echo there > t; umount -l /tmp/n; cat t; ls /tmp/n; cd /root
mount -t tmpfs none /tmp/n; echo first > /tmp/n/first; unshare -m sh -c 'cat /tmp/n/first; echo second > /tmp/n/second; umount /tmp/n; cat /tmp/n/f'; ls /tmp/n; umount /tmp/n
echo "== into the namespaces of a process"
unshare -mu sh -c 'mount -t tmpfs none /tmp/m; echo of-p > /tmp/m/p; echo inside > /proc/sys/kernel/hostname; echo $$ > /tmp/pid; exec sleep 100' & S=$!
while [ ! -s /tmp/pid ]; do sleep 0.1; done; P=$(cat /tmp/pid); sleep 0.5
nsenter -t $P -m cat /tmp/m/p; nsenter -t $P -u uname -n; ls -A /tmp/m; [ "$(uname -n)" = inside ] && echo "changed here too"
for k in mnt uts ipc net user cgroup; do echo "$k $(same $(readlink /proc/self/ns/$k) $(readlink /proc/$P/ns/$k)) $(same $(readlink /proc/self/ns/$k) $(readlink /proc/$$/ns/$k))"; done
nsenter -t $P -m -u python3 -S -c 'import os, sys
for k in "mnt", "uts", "ipc": print(k, all(os.readlink(f"/proc/{p}/ns/{k}") == f"{k}:[{os.stat(f"/proc/{p}/ns/{k}").st_ino}]" for p in ("self", sys.argv[1])), os.stat(f"/proc/self/ns/{k}").st_ino == os.stat(f"/proc/{sys.argv[1]}/ns/{k}").st_ino, os.fstat(os.open(f"/proc/self/ns/{k}", 0)).st_ino == os.stat(f"/proc/self/ns/{k}").st_ino)' $P
kill $S $P 2>/dev/null; wait $S 2>/dev/null
echo "== a name of its own"
H=$(uname -n); unshare -u sh -c 'echo own-name > /proc/sys/kernel/hostname; uname -n; cat /proc/sys/kernel/hostname; sh -c "uname -n"'; same "$H" "$(uname -n)"; same "$H" "$(cat /proc/sys/kernel/hostname)"
echo "== a child that shares memory"
/root/vforkns /bin/sh -c 'uname -n; pwd; stat -c %a .; echo v > v; ls'; ls -A /tmp/m
echo "== another root"
mkdir -p /tmp/root/old /tmp/root/usr /tmp/root/proc; echo here > /tmp/root/marker
unshare -m sh -c 'mount --bind /tmp/root /tmp/root; mount --rbind /usr /tmp/root/usr; ln -s usr/bin /tmp/root/bin; ln -s usr/lib /tmp/root/lib; cd /tmp/root; pivot_root . old; echo $?; cd /; ls | grep -vx storage | grep -vx sdcard; cat /old/tmp/a/f; mount -t proc proc /proc; umount -l /old; echo $?; ls /old; cat /marker; sh -c "cd /; pwd; ls /proc | grep -c self; cat /etc/passwd"'
cat /etc/passwd | wc -l; ls /tmp/root
unshare -m sh -c 'mount --bind /tmp/root /tmp/root; cd /tmp/root; pivot_root . /tmp; echo $?; pivot_root /tmp/a /tmp/a/sub; echo $?; chroot /tmp/root pivot_root . old; echo $?'
echo "== a sandbox"
bwrap --bind / / --tmpfs /tmp/m --dev /dev --proc /proc --chdir /tmp/m sh -c 'pwd; ls -A; echo x > y; ls /dev/null /dev/fd; head -c 5 /proc/self/status; echo'; echo $?; ls -A /tmp/m
bwrap --ro-bind /usr /usr --symlink usr/bin /bin --symlink usr/lib /lib --dir /w --chdir /w --unshare-uts --hostname boxed sh -c 'ls /; touch /usr/x; echo w > f; cat f; uname -n; ls /tmp'; echo $?
