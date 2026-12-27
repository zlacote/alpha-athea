# outside: what a session has mounted, its names and its namespaces come back with it.
. /tmp/w/env.sh

cat > $R/root/inner.py <<'X'
import os, sys, _socket
os.setresgid(1000, 1000, 1000); os.setresuid(1000, 1000, 1000)
os.unshare(os.CLONE_NEWUSER | os.CLONE_NEWNS | os.CLONE_NEWUTS)
open("/proc/self/setgroups", "w").write("deny")
for n in "uid_map", "gid_map": open("/proc/self/" + n, "w").write("0 1000 1")
_socket.sethostname("inner"); os.system("mount -t tmpfs none /mnt; echo within > /mnt/f")
os.chdir("/mnt"); g = open("g", "w+")
def show(): return os.getuid(), _socket.gethostname(), os.getcwd(), open("/mnt/f").read(), open("/proc/self/uid_map").read().split(), os.path.exists("/run/t/shell")
open("/run/t/inner", "w").write(str(show()))
while not os.path.exists("/run/t/go"): __import__("time").sleep(0.2)
g.write("still"); g.flush()
open("/run/t/again", "w").write(str(show()) + open("g").read() + " " + str(os.system("umount /mnt 2> /dev/null") != 0))
X

cat > $R/root/first.py <<'X'
import os, time
kid = os.fork()
if kid == 0: time.sleep(1000)
def show(): return os.getpid(), os.getppid(), os.path.exists("/proc/1/status"), os.readlink("/proc/self"), os.getpgid(kid) > 0, len([d for d in os.listdir("/proc") if d.isdigit()]), os.waitpid(kid, os.WNOHANG)
def end():
    try: os.kill(1, 9); return "alive"
    except OSError as e: return str(e)
open("/run/t/first", "w").write(str(show()))
while not os.path.exists("/run/t/go"): time.sleep(0.2)
open("/run/t/first2", "w").write(str(show()) + end())
X

cat > $R/root/lone.py <<'X'
import os, socket as s, subprocess, time
subprocess.run(["python3", "-S", "/root/netcalls.py", "up"])
l = s.socket(); l.bind(("127.0.0.1", 80)); l.listen()
n = s.socket(s.AF_UNIX); n.bind("\0lone"); n.listen()
def ask(f, to):
    try: x = s.socket(f); x.settimeout(3); x.connect(to); return x.getpeername()
    except OSError as e: return e.errno
def taken():
    l.settimeout(3)
    try: return l.accept()[0].getsockname()
    except OSError as e: return str(e)
def show(): return l.getsockname(), ask(s.AF_INET, ("127.0.0.1", 80)), taken(), ask(s.AF_INET, ("127.0.0.1", 81)), ask(s.AF_INET, ("8.8.8.8", 80)), ask(s.AF_UNIX, "\0lone"), s.if_nameindex()
open("/run/t/lone", "w").write(str(show()))
while not os.path.exists("/run/t/go"): time.sleep(0.2)
open("/run/t/lone2", "w").write(str(show()))
X
mkdir -p $R/mnt; start_keeper; ctl "snapshot enable" > /dev/null
cat > $W/s1 <<'X'
W 1500
S PS1='> '; mkdir -p /run/t /root/b; mount -t tmpfs none /run/t; chmod 777 /run/t; echo hello > /run/t/shell; mount --bind /etc /root/b; python3 -c 'import socket; socket.sethostname("changed")'; cd /run/t; exec 7<shell; echo linked > /root/l1; ln /root/l1 /root/l2; exec 8</root/l2; echo shared > /dev/shm/s; exec 9</dev/shm/s
S python3 -S /root/inner.py &
S unshare -pf --mount-proc python3 -S /root/first.py &
S unshare -n python3 -S /root/lone.py &
W 1500
S until grep -q . /run/t/inner 2> /dev/null && grep -q . /run/t/first 2> /dev/null && grep -q . /run/t/lone 2> /dev/null; do sleep 0.2; done; cat /run/t/inner; echo; cat /run/t/first; echo; cat /run/t/lone; echo; echo all set
W 60000
X
term $W/s1 $W/o1 -- /bin/bash --norc -i &
for i in $(seq 120); do grep -q '^all set' $W/o1 && break; sleep 0.5; done; sleep 1
has "the inner process" $W/o1 "^(0, 'inner', '/mnt', 'within.n', \['0', '1000', '1'\], True)"
has "a network of its own" $W/o1 "^(('127.0.0.1', 80), ('127.0.0.1', 80), ('127.0.0.1', 80), 111, 101, b'.x00lone', \[(1, 'lo')\])"
has "the first process of a namespace" $W/o1 "^(1, 0, True, '1', False, 2, (0, 0))"
ctl "snapshot save full" > $W/save; ctl "snapshot plan 1" > $W/plan
cat $W/k.log
has "the snapshot can be restored" $W/plan "restorable=yes"; check "everything of it" "$(grep -c verdict=restart $W/plan)" 1
cat $W/plan
kill_all; start_keeper
check "the files wait" "$(cat $R/.ayana/tmpfs/*/shell)" hello

cat > $W/s2 <<'X'
W 5000
S echo "pwd=$PWD host=$(uname -n)"; read -u 7 L; read -u 8 H; read -u 9 M; echo "fd=$L $H $M new=$(cat /run/t/shell)"; [ -e /root/b/passwd ] && echo bound; grep -c ' /run/t tmpfs' /proc/mounts
W 1500
S touch /run/t/go; wait; cat /run/t/again; echo; cat /run/t/first2; echo; cat /run/t/lone2; echo
W 5500
S cd /; exec 7<&-; umount /run/t; ls -A /run/t | wc -l; umount /root/b; ls /root/b | wc -l; echo over
W 1000
S exit
W 1500
X
term $W/s2 $W/o2 --restore latest -- /bin/echo not-restored
has "directory and host name" $W/o2 "^pwd=/run/t host=changed"
has "files of the tmpfs" $W/o2 "^fd=hello linked shared new=hello"
has "the bind mount" $W/o2 "^bound"
has "the namespaces" $W/o2 "^(0, 'inner', '/mnt', 'within.n', \['0', '1000', '1'\], True)still True"
has "the process namespace" $W/o2 "^(1, 0, True, '1', False, 2, (0, 0))alive"
has "the network and who listens there" $W/o2 "^(('127.0.0.1', 80), ('127.0.0.1', 80), ('127.0.0.1', 80), 111, 101, b'.x00lone', \[(1, 'lo')\])"
has "all of it can be undone" $W/o2 "^over"
cat -v $W/o2 | tail -30
ctl "snapshot delete all" > /dev/null; sleep 1; check "nothing is left" "$(ls -A $R/.ayana/tmpfs | wc -l)" 0
cat $W/k.log
echo @@end
