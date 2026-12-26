# Links, `..`, mounts and roots in a path: the same file as on Linux, or the same error.
mkdir -p /dev/shm
mkdir -p /tmp/a/b/c /tmp/x; echo in-x > /tmp/x/f; echo in-a > /tmp/a/f; echo in-b > /tmp/a/b/f
ln -s /tmp/a/b/c /tmp/x/l; ln -s ../a /tmp/x/r; ln -s l/../f /tmp/x/via
echo "== up from a link"
cat /tmp/x/l/../f /tmp/x/via /tmp/x/r/f; stat -c '%n %s' /tmp/x/l/../f; ls /tmp/x/l/..
cp /tmp/x/f /tmp/x/l/../g; mkdir /tmp/x/l/../nd; mv /tmp/x/l/../nd /tmp/x/l/../nd2; ls /tmp/a/b /tmp/x
rmdir /tmp/x/l/../nd2; rm /tmp/x/l/../g; ls /tmp/a/b
cd /tmp/x/l; cat ../f ./../f; cd ..; pwd -P; cd /tmp
echo "== what is no directory"
cat /none/../etc/hostname; cat /tmp/x/f/../f; cat /tmp/x/f/; ls -d /tmp/x/l/ /tmp/x/f/; stat -c %F /tmp/x/l /tmp/x/l/
echo n > /tmp/x/new/; mkdir /tmp/x/dir/ && rmdir /tmp/x/dir/; mkdir /tmp/x/l/; rmdir /tmp/x/l/; rm /tmp/x/l/; mkdir /tmp/x/k; rmdir /tmp/x/k/.; rmdir /tmp/x/k/..; mkdir /tmp/x/k/.; rmdir /tmp/x/k
echo "== links that lead nowhere, around, or out"
ln -s /tmp/made /tmp/dang; cat /tmp/dang; readlink /tmp/dang; echo made > /tmp/dang; cat /tmp/made
ln -s /none/x /tmp/dang2; echo x > /tmp/dang2; (set -C; ln -s /tmp/excl /tmp/dang3; echo x > /tmp/dang3); ls /tmp/excl
ln -s /tmp/loop /tmp/loop; cat /tmp/loop; readlink /tmp/loop; ln -s /init /tmp/out; cat /tmp/out; test -e /tmp/out; echo $?
ln -s ../../../../../etc /tmp/up; test -e /tmp/up/passwd; echo $?
echo "== links into mounts"
ln -s /proc/self /tmp/self; grep -c Name: /tmp/self/status; ln -s /proc/self/mounts /tmp/m; stat -c %F /tmp/m; stat -L -c %F /tmp/m; head -c 1 /tmp/m | wc -c
ln -s /proc /tmp/p; stat -L -c %a /tmp/p; test -r /tmp/p; echo $?; ls -d /tmp/p/ /tmp/p/1 /tmp/x/l/../../../../proc/1/stat; cat /tmp/p/none
ln -s /dev /tmp/d; echo hi > /tmp/d/null; ls /tmp/d/zero; ls /tmp/d/none; head -c 3 /tmp/d/../dev/zero | wc -c
ln -s /dev/shm /tmp/shm; echo s > /tmp/shm/one; cat /dev/shm/one; ln -s /tmp/x/f /dev/shm/lnk; cat /dev/shm/lnk; ls /tmp/shm; rm /tmp/shm/one /tmp/shm/lnk
cd /proc/self/../../tmp/x && cat f; cd /tmp; cat /proc/self/cwd/x/f; cat /proc/self/cwd/../tmp/x/l/../f; ls -d /sys/../tmp/x
echo "== another root"
mkdir -p /tmp/jail/etc /tmp/jail/in; echo inner > /tmp/jail/etc/v; ln -s /etc/v /tmp/jail/v; ln -s /in /tmp/jail/etc/in; echo deep > /tmp/jail/in/w
/root/inroot /tmp/jail /v /etc/../../etc/v /etc/../v /etc/in/w /etc/in/../v /tmp/x/f
echo "== long links"
cd /tmp
for n in 1 255 1000 3000 4094 4095 4096 5000; do
  python3 -S -c '
import os, sys
n = int(sys.argv[1]); p = "x/" * (n // 2) + "y" * (n % 2)
try:
    os.symlink(p, "/tmp/long"); print(n, len(os.readlink("/tmp/long")), os.readlink("/tmp/long") == p, os.lstat("/tmp/long").st_size)
    os.unlink("/tmp/long")
except OSError as e: print(n, e.errno)' $n
done
