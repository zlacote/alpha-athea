# Process namespaces: the same as on Linux, but that all but the first process have large numbers.
PATH=/usr/sbin:/usr/bin
mkdir -p /tmp/p /tmp/r; cd /tmp/p
cat > /usr/bin/pss <<'X'
#!/bin/sh
exec python3 -S /root/pidcalls.py ps "$@"
X
chmod 755 /usr/bin/pss
big() { sed -uE 's/\b[0-9]{2,}\b/N/g; s/\b[2-9]\b/N/g'; }
echo "== the first process"
unshare -pf sh -c 'echo $$ $PPID'
unshare -pf python3 -S /root/pidcalls.py init | big
unshare -p sh -c 'sh -c "echo \$\$ \$PPID"; true; sh -c "echo never"' 2>&1 | sed 's/^sh: [0-9]*: //'
echo "== its proc"
unshare -pf --mount-proc sh -c 'echo $$; ls /proc | grep -c "^[0-9]"; ls /proc | grep "^1$"; readlink /proc/self | grep -c .; cat /proc/1/comm; tr "\0" " " < /proc/1/cmdline; echo; pss all; readlink /proc/1/exe; ls -d /proc/1/fd /proc/1/task/1; cat /proc/self/stat | cut -d" " -f 2,4; test -d /proc/$PPID; echo $?'
unshare -pf --mount-proc grep -E '^(Tgid|Pid|PPid|TracerPid|NSpid|NStgid|NSpgid|NSsid):' /proc/1/status
unshare -pf --mount-proc sh -c 'sleep 5 & kill -0 $! && ls /proc/$!/status | grep -c status; grep -c . /proc/$!/task/$!/comm; kill $!; wait $! 2> /dev/null; echo $?'
unshare -pf sh -c 'ls -d /proc/1 /proc/self 2>&1 | wc -l; readlink /proc/self | grep -c .'
echo "== seen from outside"
unshare -pf sh -c 'exec sleep 50' & U=$!
until C=$(pss kids $U); [ -n "$C" ]; do sleep 0.1; done; [ "$C" -gt 1 ] && echo "outside it has another number"
grep -E '^NSpid:' /proc/$C/status | sed "s/$C/PID/"; for f in pid pid_for_children; do [ "$(readlink /proc/$C/ns/$f)" = "$(readlink /proc/self/ns/$f)" ] && echo same || echo other; done
[ "$(readlink /proc/$U/ns/pid)" = "$(readlink /proc/self/ns/pid)" ] && echo same; [ "$(readlink /proc/$U/ns/pid_for_children)" = "$(readlink /proc/$C/ns/pid)" ] && echo same
readlink /proc/$U/ns/pid_for_children | tr -d 0-9
echo "== into it"
nsenter -t $C -p sh -c 'echo $$ | grep -c "^1$"; kill -0 1; echo $?; kill -9 1; echo $?; kill -TERM 1; echo $?'
nsenter -t $C -p python3 -S /root/pidcalls.py joined | big
kill -0 $C && echo "still there"
nsenter -t $C -p sleep 60 & E=$!; until K=$(pss kids $E); [ -n "$K" ]; do sleep 0.1; done; kill -0 $K && echo joined
exec 3>&2 2> /dev/null; kill -9 $C; wait $U; echo $?; wait $E; echo $?; sleep 0.2; kill -0 $K; echo $?; exec 2>&3
echo "== all end with the first"
unshare -pf sh -c 'sleep 40 & setsid sleep 41 & unshare -pf sleep 42 & sleep 0.7; exit 3'; echo $?; sleep 0.7; for i in 40 41 42; do pss args "sleep $i"; done | wc -l
echo "== calls"
python3 -S /root/pidcalls.py outside | big
echo "== traced"
unshare -pf --mount-proc strace -f -o t sh -c 'sleep 0 & wait; echo $$ > /dev/null; true'; echo $?; grep -c 'exited with 0' t; grep -o 'si_pid=[0-9]*' t | sed 's/=.*/=N/' | sort -u
echo "== of a user"
u() { python3 -S -c 'import os, sys
os.setgroups([]); os.setresgid(1000, 1000, 1000); os.setresuid(1000, 1000, 1000); os.execvp(sys.argv[1], sys.argv[1:])' "$@"; }
u unshare -pf true 2>&1 | sed 's/.*: //'; u unshare -rpf --mount-proc sh -c 'echo $$; pss all'
echo "== bwrap"
bwrap --unshare-pid --ro-bind / / --proc /proc sh -c 'ls -d /proc/1; pss all 1'
u bwrap --unshare-all --as-pid-1 --ro-bind / / --proc /proc --dev /dev sh -c 'echo $$; pss all'
echo "== one in the other"
unshare -pf --mount-proc sh -c 'unshare -pf sh -c "echo \$\$; exec sleep 30" & until P=$(pss args "sleep 30"); [ -n "$P" ]; do sleep 0.1; done; grep NSpid /proc/$P/status | wc -w; nsenter -t $P -p --mount=/proc/self/ns/mnt sh -c "kill -0 1; echo \$?"; kill -9 $P; wait'
