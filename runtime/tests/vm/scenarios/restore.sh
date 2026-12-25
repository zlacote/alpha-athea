# outside: a shell with jobs is saved, everything is killed, and it goes on where it was.
. /tmp/w/env.sh
check() { [ "$2" = "$3" ] && echo "ok $1" || echo "FAIL $1: got '$2', want '$3'"; }
has() { grep -q -- "$3" "$2" && echo "ok $1" || { echo "FAIL $1: no '$3' in"; cat -v "$2"; }; }
# Every process of the container dies, the keeper too, as when Android kills the app.
kill_all() {
  for d in /proc/[0-9]*; do
    case "$(readlink $d/exe 2>/dev/null)" in */ov/rt|*/ov/keeper) kill -9 ${d#/proc/};; esac
  done
  sleep 0.3; rm -f $W/state
}
ctl() { inside /bin/bash -c "exec 9<>/proc/ayana/ctl; echo '$1' >&9; cat <&9"; }
term() { # <script> <output> <rt options ...> -- <program ...>
  s=$1; o=$2; shift 2
  (cd $R/root && exec /ov/files/ptyrun $s /ov/files/asapp /ov/rt --root $R --census "$(cat $W/census)" --pid1 --hostname box --state $W/state --keeper @ak "$@") > $o 2>&1
}

start_keeper
ctl "snapshot enable" > $W/e; [ ! -e $R/.ayana/snapshots/off ]; check "snapshots are on" $? 0

cat > $W/s1 <<'X'
W 1500
S PS1='> '; V=kept; T=trapped; trap 'echo usr1-$T' USR1; f() { echo fn-$1; }; printf 'one\ntwo\n' > /root/two; exec 7</root/two; read -u 7 L; cd /etc; sleep 300 &
S python3 -S
W 2500
S import signal,os; x=[i*1.5 for i in range(300000)]; r,w=os.pipe(); os.write(w,b'unread'); s=signal.signal(signal.SIGUSR2,lambda a,b:print('got','usr2')); print('all','set')
W 60000
X
term $W/s1 $W/o1 -- /bin/bash --norc -i &
for i in $(seq 60); do grep -q '^all set' $W/o1 && break; sleep 0.5; done; sleep 1
ctl "snapshot save full" > $W/save; ctl "snapshot plan 1" > $W/plan
has "the snapshot can be restored" $W/plan "restorable=yes"
ctl "snapshot verify 1" > $W/ver; check "verified" "$(grep -c 'FAIL\|corrupt' $W/ver)" 0
kill_all; start_keeper

cat > $W/s2 <<'X'
W 5000
S print('py', sum(x), os.read(r,99), os.getppid()); os.kill(os.getpid(),signal.SIGUSR2)
W 700
C d
W 1000
S echo "V=$V pwd=$PWD pid=$$"; jobs; f again; kill -USR1 $$
W 1000
S read -u 7 M; echo "next=$M"; /bin/echo "child-$?"
W 1000
S kill %1; wait; echo "wait-over"
W 700
S exit
W 1500
X
term $W/s2 $W/o2 --restore latest -- /bin/echo not-restored
has "memory and pipe data" $W/o2 "py 67499775000.0 b'unread' 1"
has "signal handler of a program" $W/o2 "^got usr2"
has "shell variables and directory" $W/o2 "^V=kept pwd=/etc pid=1"
has "job" $W/o2 "Running.*sleep 300"
has "function" $W/o2 "^fn-again"
has "trap" $W/o2 "^usr1-trapped"
has "file position" $W/o2 "^next=two"
has "new child" $W/o2 "^child-0"
has "the job can be ended" $W/o2 "^wait-over"

# A session that has ended is not resumed, the program is started instead.
echo "W 1500" > $W/s3
term $W/s3 $W/o3 --restore latest -- /bin/echo started-anew
has "nothing left to resume" $W/o3 "started-anew"

# What was written to disk after the snapshot must not meet the older memory.
cat > $W/s4 <<'X'
W 1500
S sleep 5; echo later > /root/later; sleep 60
W 60000
X
term $W/s4 $W/o4 -- /bin/bash --norc -i &
sleep 3
ctl "snapshot save full" > $W/save; sleep 6
check "written after the snapshot" "$(cat $R/root/later)" later
kill_all; start_keeper
term $W/s3 $W/o5 --restore latest -- /bin/echo started-anew
has "refused after a change on disk" $W/o5 "started-anew"
kill_all
cat $W/k.log
echo "@@end"
