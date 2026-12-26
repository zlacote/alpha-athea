# Runs inside the virtual machine as pid 1's child. One of two things is in /ov/:
#   scenario.sh  is run as a program twice, natively and inside a container, and run.sh compares;
#   outside.sh   drives the machine itself with the functions below and prints ok/FAIL lines.
R=/rootfs; W=/tmp/w
mkdir -p $W; chown 10000:10000 $W; chmod 755 /ov /ov/* $R/root
mkdir -p $R/tmp; chmod 1777 $R/tmp
cp /ov/files/* $R/root/; chmod 755 $R/root/*
/ov/files/asapp /ov/census > $W/census
echo 1 > /proc/sys/debug/exception-trace
ifconfig lo 127.0.0.1 up

cat > $W/env.sh <<'X'
W=/tmp/w; R=/rootfs
start_keeper() { # [keeper options]
  /ov/files/asapp /ov/keeper --lock $W/k.lock --state $W/state --sock @ak --root $R --container-id 7 "$@" < ${KEEPER_IN:-/dev/null} > $W/k.log 2>&1 &
  KEEPER=$!
  n=0; while ! grep -q '@ak' /proc/net/unix && [ $n -lt 100 ]; do n=$((n+1)); usleep 50000; done
}
inside() { (cd $R/root && /ov/files/asapp /ov/rt --root $R --census "$(cat $W/census)" --hostname box --state $W/state --keeper @ak -- "$@"); }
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
  (cd $R/root && exec /ov/files/ptyrun $s /ov/files/asapp /ov/rt --root $R --census "$(cat $W/census)" --pid1 --hostname box --state $W/state --keeper @ak "$@") > $o 2>&1 8>&-
}
# <program>: started by hand in a shell, saved once it says "ready ...", killed with
# everything, and told to go on. What it prints then is in $W/o2.
again() {
  start_keeper
  printf 'W 1500\nS ./%s\nW 60000\n' $1 > $W/s1
  term $W/s1 $W/o1 -- /bin/bash --norc -i &
  for i in $(seq 60); do grep -q '^ready' $W/o1 && break; sleep 0.5; done; sleep 1
  ctl "snapshot save full" > $W/save; ctl "snapshot plan 1" > $W/plan
  has "$1 can be resumed" $W/plan "$1 verdict=resume"
  grep -q '^ready' $W/o1 || cat $W/o1
  cat $W/k.log; kill_all; start_keeper
  printf 'W 4000\nS go\nW 9000\n' > $W/s2
  term $W/s2 $W/o2 --restore latest -- /bin/echo not-restored
}
X
cat > $W/program.sh <<'X'
. /tmp/w/env.sh
start_keeper
inside /bin/bash /root/scenario.sh 2>&1
echo "@@keeper"; cat $W/k.log
X

if [ -f /ov/outside.sh ]; then
  echo "@@outside"
  setsid /ov/asuser /bin/sh /ov/outside.sh 2>&1
else
  echo "@@native"
  cp /ov/scenario.sh $R/root/
  cat > $W/native.sh <<'X'
# A system with $1 as its root, which is a mount as in any other.
mount --bind $1 $1; cd $1
mount --bind /proc proc; mount --bind /dev dev; mkdir -p dev/pts; mount --bind /dev/pts dev/pts
mount --move . /; exec setsid chroot . /bin/bash -c 'cd /root; . /root/scenario.sh' 2>&1
X
  unshare -m sh $W/native.sh $R
  rm -rf $R/tmp/* $R/run/*
  rm -rf $R/dev; mkdir $R/dev; chown 10000:10000 $R/dev
  echo "@@ayana"
  setsid /ov/asuser /bin/sh $W/program.sh
fi
