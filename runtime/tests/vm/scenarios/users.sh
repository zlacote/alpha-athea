# User namespaces, and whose files are whose: the same as on Linux.
PATH=/usr/sbin:/usr/bin
mkdir -p /tmp/u /tmp/m; chmod 777 /tmp/u; cd /tmp/u; echo root > of-root; echo seven > of-7; echo mine > mine; chmod 600 of-root of-7
chown 7:7 of-7; chown 1000:1000 mine
by() { python3 -S -c 'import os, sys
u = int(sys.argv[1]); os.setgroups([]); os.setresgid(u, u, u); os.setresuid(u, u, u); os.execvp(sys.argv[2], sys.argv[2:])' "$@"; }
as() { by 1000 "$@"; }
sleep 1000 & R=$!
echo "== whose file"
as python3 -S /root/usercalls.py files
as env LD_SHOW_AUXV=1 /usr/bin/true | grep ID:
cp /usr/bin/id suid; chown 7:7 suid; chmod 6755 suid; stat -c '%a %u' suid; as ./suid -u; chown 8 suid; stat -c '%a %u' suid
as sh -c 'echo $$ > pid2; exec sleep 100' & sleep 1; P=$(cat pid2); stat -c %u:%g /proc/$P /proc/$P/status; { kill $P; wait $!; } 2>/dev/null
echo "== a directory of another"
mkdir -p /tmp/u/d /tmp/u/st /tmp/u/hid/in; echo x > /tmp/u/d/f; echo h > /tmp/u/hid/in/f; echo r > /tmp/u/st/r; chmod 755 /tmp/u/d; chmod 1777 /tmp/u/st; chmod 700 /tmp/u/hid
as sh -c 'cd /tmp/u; touch d/new; rm -f d/f; mkdir d/dir; mv d/f d/g; ln -s x d/l; ln d/f mylink; echo y >> d/f; cat d/f; rm -f st/r; mv st/r st/q; touch st/own; rm st/own; echo $?; cat hid/in/f; ls hid; cd hid; stat -c %n hid/in/f; echo > hid/in/f; test -e hid/in/f; echo $?; touch -d @5 d/f; mknod d/p p; chmod 777 d; ls -l d | wc -l'
as python3 -S -c 'import os
for f in (lambda: os.truncate("/tmp/u/d/f", 0), lambda: os.open("/tmp/u/d/f", os.O_TRUNC), lambda: os.setxattr("/tmp/u/d/f", "user.a", b"b"), lambda: os.chroot("/tmp"), lambda: os.rename("/tmp/u/mine", "/tmp/u/d/mine"), lambda: os.rmdir("/tmp/u/hid/in")):
    try: f(); print("done")
    except OSError as e: print(e.strerror)'
as sh -c 'cd /tmp/u/st; mkdir a; echo 1 > a/x; ln -s a la; cat la/x /tmp/u/st/la/x; mv a/x a/y; ln a/y a/z; rm -r a la; echo $?; ls; cd /; ls tmp/u/d; cd /root 2>&1; ls /root/.x 2>&1; cat < /proc/self/fd/0 | wc -c; echo a > /dev/null; exec 5> /tmp/u/st/w; rm /tmp/u/st/w; echo more > /proc/self/fd/5; echo $?' < /etc/passwd
printf '#!/bin/sh\necho ran\n' > /tmp/u/run; chmod 644 /tmp/u/run; /tmp/u/run; as /tmp/u/run; chmod 755 /tmp/u/run; as /tmp/u/run; chmod 711 /usr/bin/id; as id -u; chmod 755 /usr/bin/id; cp /tmp/u/run /tmp/u/hid/run; as /tmp/u/hid/run; /tmp/u/hid/run
echo "== a namespace of one without rights"
as python3 -S /root/usercalls.py own $R 2>&1 | sed "s/$R/PID/g"
echo "== many numbers"
python3 -S /root/usercalls.py wide
echo "== the other side of a socket"
chmod 777 /tmp/u; umask 0; for u in 0 1000; do by $u python3 -S /root/usercalls.py sockets $u; done; umask 022
echo "== unshare"
unshare -r id -u; as unshare -r sh -c 'id -u; id -g; cat /proc/self/setgroups; stat -c %u:%g /tmp/u/mine /tmp/u/of-root'; as unshare -U id -u; as unshare -c id -u
as unshare -m true; as unshare -rm sh -c 'mount -t tmpfs none /tmp/m && echo in > /tmp/m/f; cat /tmp/m/f; stat -c %u:%g /tmp/m; mount --bind /tmp/u /tmp/m; ls /tmp/m | grep -c mine'; ls -A /tmp/m
as unshare -r mount -t tmpfs none /tmp/m; for w in -r -ru; do as unshare $w python3 -S -c 'import _socket, os
try: _socket.sethostname("other"); print(os.uname().nodename)
except OSError as e: print(e.strerror)'; done
echo "== joined"
as unshare -r sh -c 'echo $$ > /tmp/u/pid; exec sleep 100' & S=$!
for i in $(seq 100); do [ -s pid ] && break; sleep 0.1; done; P=$(cat pid); sleep 0.5
nsenter -U -t $P --preserve-credentials id -u; nsenter -U -t $P id -u; as nsenter -U -t $P --preserve-credentials id -u; by 9 nsenter -U -t $P true 2>&1 | sed "s/$P/PID/"
[ "$(readlink /proc/$P/ns/user)" = "$(readlink /proc/self/ns/user)" ] && echo same || echo different; cat /proc/$P/uid_map
{ kill $P $R; wait; } 2>/dev/null
echo "== bwrap of a user"
as bwrap --unshare-user --ro-bind / / --dev /dev --proc /proc id -u
as bwrap --unshare-user --uid 0 --gid 0 --ro-bind / / --tmpfs /tmp sh -c 'id -u; id -g; ls -A /tmp; touch /tmp/x && stat -c %u /tmp/x; touch /etc/x'
