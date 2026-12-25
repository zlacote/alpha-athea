# outside: cgroup v2 as programs in the container see it.
. /tmp/w/env.sh
start_keeper
cat > $R/root/cg.sh <<'X'
C=/sys/fs/cgroup
ok() { echo "ok $1"; }
check() { if [ "$2" = "$3" ]; then echo "ok $1"; else echo "FAIL $1: got '$2', want '$3'"; fi; }
check "own cgroup" "$(cat /proc/self/cgroup)" "0::/"
check "mounted" "$(grep -c '/sys/fs/cgroup cgroup2 ' /proc/mounts)" 1
echo "+pids +cpu +memory" > $C/cgroup.subtree_control
check "controllers" "$(cat $C/cgroup.subtree_control)" "cpu memory pids"
mkdir $C/t; bash -c 'while :; do :; done' & P=$!
echo $P > $C/t/cgroup.procs
check "member" "$(cat /proc/$P/cgroup)" "0::/t"
cpu() { set -- $(sed 's/.*) //' /proc/$P/stat); }
used() { grep usage_usec $C/t/cpu.stat | cut -d' ' -f2; }

echo 1 > $C/t/cgroup.freeze; sleep 1
check "frozen" "$(grep frozen $C/t/cgroup.events)" "frozen 1"
A=$(used); sleep 1; B=$(used)
check "no CPU time while frozen" $((B - A)) 0
check "no visible stop" "$(grep -c 'State:.[tT]' /proc/$P/status)" 0
echo 0 > $C/t/cgroup.freeze; sleep 1; A=$(used); sleep 1; B=$(used)
[ $((B - A)) -gt 300000 ] && ok "runs after the thaw" || echo "FAIL runs after the thaw: $((B - A))"

echo "20000 100000" > $C/t/cpu.max; sleep 1; A=$(used); sleep 3; B=$(used)
Q=$(((B - A) / 30000)); [ $Q -ge 8 ] && [ $Q -le 35 ] && ok "cpu.max" || echo "FAIL cpu.max: $Q percent, want 20"
echo 1 > $C/t/cgroup.kill; wait $P; check "cgroup.kill" $? 137
rmdir $C/t; check "rmdir" "$(ls $C | grep -c '^t$')" 0

mkdir $C/p; echo 4 > $C/p/pids.max
N=$(bash -c 'echo $$ > /sys/fs/cgroup/p/cgroup.procs; for i in 1 2 3 4 5 6; do (sleep 3) & done 2>&1; wait' 2>&1 | grep -c 'esource temporarily unavailable')
[ $N -ge 1 ] && ok "pids.max" || echo "FAIL pids.max: $N refusals"
[ "$(cut -d' ' -f2 $C/p/pids.events)" -ge 1 ] && ok "pids.events" || echo "FAIL pids.events"

mkdir $C/m; echo 48M > $C/m/memory.max
python3 -c '
import os, time
open("/sys/fs/cgroup/m/cgroup.procs", "w").write(str(os.getpid()))
a = []
while True: a.append(bytearray(b"x" * (4 << 20))); time.sleep(0.02)'; check "memory.max" $? 137
check "oom_kill" "$(grep '^oom_kill ' $C/m/memory.events)" "oom_kill 1"

# A thread counts as a task, a finished one makes room again.
mkdir $C/h; echo 6 > $C/h/pids.max
check "threads under pids.max" "$(python3 -c '
import os, threading, time
open("/sys/fs/cgroup/h/cgroup.procs", "w").write(str(os.getpid()))
n = 0; e = threading.Event(); ts = []
try:
    for i in range(10):
        t = threading.Thread(target=e.wait); t.start(); ts.append(t); n += 1
except RuntimeError: pass
e.set(); [t.join() for t in ts]
t = threading.Thread(target=lambda: None); t.start(); t.join()
print(n)')" 5

# A debugger sees nothing of a freeze.
mkdir $C/d
bash -c 'echo $$ > /sys/fs/cgroup/d/cgroup.procs; exec strace -f -o /tmp/s sh -c "for i in 1 2 3; do sleep 0.5; done; exit 3"' & S=$!
for i in 1 2 3; do sleep 0.4; echo 1 > $C/d/cgroup.freeze; sleep 0.3; echo 0 > $C/d/cgroup.freeze; done
wait $S; check "strace through freezes" "$? $(grep -c 'SIGSTOP\|stopped by' /tmp/s) $(grep -c 'exited with 0' /tmp/s)" "3 0 3"
X
chmod 755 $R/root/cg.sh
inside /bin/bash /root/cg.sh
cat $W/k.log
echo "@@end"
