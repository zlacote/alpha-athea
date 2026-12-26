# outside: the first process of the container, seen from another terminal: alive, started again, gone.
. /tmp/w/env.sh
start_keeper
one() { (cd $R/root && exec /ov/files/asapp /ov/rt --root $R --census "$(cat $W/census)" --pid1 --hostname box --state $W/state --keeper @ak "$@"); }
cat > $R/tmp/look.sh <<'X'
echo "comm $(cat /proc/1/comm) $(cat /proc/1/task/1/comm)"
echo "stat $(cut -d' ' -f1,2 /proc/1/stat)"
echo "threads $(ls /proc/1/task)"
echo "kill $(kill -0 1 2>&1)"
echo "own $(readlink /proc/self | grep -c '^[0-9]*$') $([ -d /proc/$$ ] && echo there)"
echo "listed $(ls /proc | grep -cx 1) strangers $(for p in $(ls /proc | grep '^[0-9]*$'); do kill -0 $p 2>/dev/null || [ ! -d /proc/$p ] || echo $p; done | wc -l)"
python3 -S -c 'import os; print("descriptor", os.pidfd_open(1) > 2)'
X
one -- /bin/sleep 300 & sleep 2; inside /bin/bash /tmp/look.sh > $W/a 2>&1
kill_all_of() { for d in /proc/[0-9]*; do tr '\0' ' ' < $d/cmdline 2>/dev/null | grep -q "^/ov/rt.*-- $1" && kill -9 ${d#/proc/}; done; sleep 0.5; }
kill_all_of /bin/sleep; one -- /bin/tail -f /dev/null & sleep 2; inside /bin/bash /tmp/look.sh > $W/b 2>&1
for f in a:sleep b:tail; do
  has "its name (${f#*:})" $W/${f%:*} "^comm ${f#*:} ${f#*:}$"
  has "its state" $W/${f%:*} "^stat 1 (${f#*:})"
  has "its threads" $W/${f%:*} "^threads 1$"
  has "it can be told" $W/${f%:*} "^kill $"
  has "an own number" $W/${f%:*} "^own 1 there"
  has "the list" $W/${f%:*} "^listed 1 strangers 0"
  has "a descriptor of it" $W/${f%:*} "^descriptor True"
done
kill_all_of /bin/tail; inside /bin/cat /proc/1/comm > $W/c 2>&1
has "there is always one" $W/c "^cat"
kill_all
cat $W/k.log
echo "@@end"
