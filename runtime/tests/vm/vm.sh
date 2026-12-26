# Runs inside the virtual machine as pid 1's child. One of two things is in /ov/:
#   scenario.sh  is run as a program twice, natively and inside a container, and run.sh compares;
#   outside.sh   drives the machine itself with the functions below and prints ok/FAIL lines.
R=/rootfs; W=/tmp/w
mkdir -p $W; chown 10000:10000 $W; chmod 755 /ov /ov/* $R/root
mkdir -p $R/tmp; chmod 1777 $R/tmp
cp /ov/files/* $R/root/; chmod 755 $R/root/*
/ov/files/asapp /ov/census > $W/census
echo 1 > /proc/sys/debug/exception-trace

cat > $W/env.sh <<'X'
W=/tmp/w; R=/rootfs
start_keeper() { # [keeper options]
  /ov/files/asapp /ov/keeper --lock $W/k.lock --state $W/state --sock @ak --root $R --container-id 7 "$@" < ${KEEPER_IN:-/dev/null} > $W/k.log 2>&1 &
  KEEPER=$!
  n=0; while ! grep -q '@ak' /proc/net/unix && [ $n -lt 100 ]; do n=$((n+1)); usleep 50000; done
}
inside() { (cd $R/root && /ov/files/asapp /ov/rt --root $R --census "$(cat $W/census)" --hostname box --state $W/state --keeper @ak -- "$@"); }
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
  mount --bind /proc $R/proc
  mount --bind /dev $R/dev; mkdir -p $R/dev/pts; mount --bind /dev/pts $R/dev/pts
  echo "@@native"
  cp /ov/scenario.sh $R/root/
  setsid chroot $R /bin/bash -c 'cd /root; . /root/scenario.sh' 2>&1
  umount $R/proc; rm -rf $R/tmp/*
  umount $R/dev/pts $R/dev; rm -rf $R/dev; mkdir $R/dev; chown 10000:10000 $R/dev
  echo "@@ayana"
  setsid /ov/asuser /bin/sh $W/program.sh
fi
