# outside: two terminals are saved on the app's order, the app dies, and both go on, each in its place.
. /tmp/w/env.sh
check() { [ "$2" = "$3" ] && echo "ok $1" || echo "FAIL $1: got '$2', want '$3'"; }
has() { grep -q -- "$3" "$2" && echo "ok $1" || { echo "FAIL $1: no '$3' in"; cat -v "$2"; }; }
kill_all() {
  for d in /proc/[0-9]*; do
    case "$(readlink $d/exe 2>/dev/null)" in */ov/rt|*/ov/keeper) kill -9 ${d#/proc/};; esac
  done
  sleep 0.3; rm -f $W/state
}
term() { # <script> <output> <rt options ...> -- <program ...>
  s=$1; o=$2; shift 2
  (cd $R/root && exec /ov/files/ptyrun $s /ov/files/asapp /ov/rt --root $R --census "$(cat $W/census)" --pid1 --hostname box --state $W/state --keeper @ak "$@") > $o 2>&1 8>&-
}
shells() { # real numbers of the first processes of all terminals
  for d in /proc/[0-9]*; do
    [ "$(readlink $d/exe 2>/dev/null)" = /ov/rt ] || continue
    p=$(sed -n 's/^PPid:[[:space:]]*//p' $d/status 2>/dev/null)
    case "$(readlink /proc/$p/exe 2>/dev/null)" in */ptyrun) echo ${d#/proc/};; esac
  done
}
order() { echo "$1" >&8; sleep ${2:-1}; }

mkfifo $W/in; exec 8<>$W/in; KEEPER_IN=$W/in
start_keeper --control
for t in one two; do
  printf "W 1500\nS PS1='> '; V=$t; echo num=\$\$\nW 1500\nS sleep 300 &\nW 60000\n" > $W/s.$t
  term $W/s.$t $W/o.$t -- /bin/bash --norc -i &
  sleep 5
  for p in $(shells); do case " $known " in *" $p "*) ;; *) known="$known $p"; order "tab $p $t";; esac; done
done
sleep 2
A=$(sed -n 's/^num=\([0-9]*\).*/\1/p' $W/o.one); B=$(sed -n 's/^num=\([0-9]*\).*/\1/p' $W/o.two)
check "the first terminal is number one" "$A" 1
order save 3
has "saved" $W/k.log "^saved gen=1 procs=4"
order auto
has "nothing has run since" $W/k.log "^same"
inside /bin/sleep 300 8>&- &
sleep 2; order auto 3
has "saved again after work" $W/k.log "^saved gen=2 procs=5"
check "which terminal is which" "$(tr '\n' ' ' < $R/.ayana/snapshots/current)" "2 one 1 two $B "
check "only the last one is kept" "$(ls $R/.ayana/snapshots | grep -c aysn)" 1

kill_all; start_keeper --control
printf 'W 1500\nS echo num=$$\nW 60000\n' > $W/s.c
term $W/s.c $W/o.c -- /bin/bash --norc -i &
sleep 5
C=$(sed -n 's/^num=\([0-9]*\).*/\1/p' $W/o.c)
[ -n "$C" ] && [ "$C" != 1 ] && [ "$C" != "$B" ]; check "a new terminal takes nobody's place ($C)" $? 0
printf 'W 4000\nS echo "V=$V num=$$"; jobs\nW 1500\n' > $W/s.back
term $W/s.back $W/b.two --restore latest --restore-root $B -- /bin/echo not-restored &
term $W/s.back $W/b.one --restore latest --restore-root 1 -- /bin/echo not-restored
wait $! 2>/dev/null; sleep 1
has "the second terminal is back" $W/b.two "^V=two num=$B"
has "with its job" $W/b.two "Running.*sleep 300"
has "the first terminal is back" $W/b.one "^V=one num=1"
has "with its job too" $W/b.one "Running.*sleep 300"

kill_all; start_keeper --control
rm $R/.ayana/snapshots/snap_*
term $W/s.c $W/f.two --restore latest --restore-root $B -- /bin/bash --norc -i &
term $W/s.c $W/f.one --restore latest --restore-root 1 -- /bin/bash --norc -i &
sleep 6
has "what cannot come back leaves its place to the new shell" $W/f.two "^num=$B"
has "number one too" $W/f.one "^num=1"
kill_all
cat $W/k.log
echo "@@end"
