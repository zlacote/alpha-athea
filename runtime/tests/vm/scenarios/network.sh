n() { python3 -S /root/netcalls.py "$@"; }
N() { unshare -n "$@"; }
echo "== before it is up"
N python3 -S /root/netcalls.py reach
N python3 -S /root/netcalls.py links
echo "== up"
N sh -c 'python3 -S /root/netcalls.py up; for i in reach quiet serve taken abstract links; do echo "-- $i"; python3 -S /root/netcalls.py $i; done 2>&1'
echo "== up and down"
N sh -c 'for i in up down up; do python3 -S /root/netcalls.py $i; done; python3 -S /root/netcalls.py serve; python3 -S /root/netcalls.py down; python3 -S /root/netcalls.py links'
echo "== each for itself"
n held 7070 outside
N sh -c 'python3 -S /root/netcalls.py up; python3 -S /root/netcalls.py ask 7070; python3 -S /root/netcalls.py held 7070 inside; python3 -S /root/netcalls.py ask 7070; echo in > /tmp/in; exec sleep 60' & P=$!
until [ -e /tmp/in ]; do sleep 0.2; done; n ask 7070
nsenter -t $P -n python3 -S /root/netcalls.py ask 7070
N sh -c 'python3 -S /root/netcalls.py up; python3 -S /root/netcalls.py ask 7070'
kill $P $(cat /tmp/held.outside) $(cat /tmp/held.inside); wait; rm /tmp/in /tmp/held.*
echo "== a socket stays where it was made"
python3 -S - <<'X'
import os, socket as s
l = s.socket(); l.bind(('127.0.0.1', 7171)); l.listen()
c = s.socket()
os.unshare(os.CLONE_NEWNET)
print(l.getsockname()); c.connect(('127.0.0.1', 7171)); a, w = l.accept(); print(w == c.getsockname())
try: s.create_connection(('127.0.0.1', 7171))
except OSError as e: print(e.strerror)
X
echo "== ip"
N sh -c 'ip link; ip addr; ip route; ip link set lo up; ip link; ip addr | grep -v valid_lft; ip route get 127.0.0.1 | head -1; ip addr add 127.0.0.1/8 dev lo; ip link add d0 type nosuchthing; ip link show eth0; ip route add default via 10.0.0.1; ip rule | wc -l; ip neigh; ip link set lo down; ip addr' 2>&1 | sed 's/[ ]*$//'
echo "== of a user"
u() { python3 -S -c 'import os, sys
os.setgroups([]); os.setresgid(1000, 1000, 1000); os.setresuid(1000, 1000, 1000); os.execvp(sys.argv[1], sys.argv[1:])' "$@"; }
u unshare -n true 2>&1 | sed 's/.*: //'
N python3 -S -c 'import os, sys
os.setgroups([]); os.setresgid(1000, 1000, 1000); os.setresuid(1000, 1000, 1000); os.execvp(sys.argv[1], sys.argv[1:])' python3 -S /root/netcalls.py nobody
u unshare -rn sh -c 'python3 -S /root/netcalls.py up; python3 -S /root/netcalls.py serve | head -3'
u bwrap --unshare-all --ro-bind / / --proc /proc --dev /dev python3 -S /root/netcalls.py links
