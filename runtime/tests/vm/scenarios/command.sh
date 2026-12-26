# outside: the command `ayana` and what programs see of each other while it works.
. /tmp/w/env.sh
check() { [ "$2" = "$3" ] && echo "ok $1" || echo "FAIL $1: got '$2', want '$3'"; }
like() { echo "$2" | grep -qE -- "$3" && echo "ok $1" || { echo "FAIL $1: no '$3' in"; echo "$2"; }; }
start_keeper
mkdir -p $R/etc/ayana; echo 9.8.7 > $R/etc/ayana/version
cat > $R/root/all.sh <<'X'
exec 2>&1
sleep 300 &
S=$!
sleep 1
tr '\0' ' ' < /proc/$S/cmdline; sed -n 's/^State:/ is/p' /proc/$S/status
kill $S
for c in "" "help snapshot" "help version" "version" "status" "status --raw" "snapshot" "snapshot check" \
         "snapshot off" "snapshot on" "snapshot save" "snapshot" "snapshot check" "snapshot delete" "snapshot" \
         "cache" "cache clear" "cache" "nonsense" "help nonsense" "debug stop 99999" "android info"; do
  echo "@ $c"; ./ayana $c; echo "= $?"
done
X
inside /bin/bash -u all.sh > $W/all
part() { awk -v n="$2" -v want="@ $1" '/^@ /{on = ($0 == want) && ++k == n; next} /^= /{if (on) print; on = 0} on' $W/all; }
like "another program is seen" "$(cat $W/all)" '^sleep 300  is.*S \(sleeping\)$'
like "help" "$(part "" 1)" "ayana version"
like "help on a word" "$(part "help snapshot" 1)" "= 0"
like "version" "$(part version 1)" "^Ayana 9.8.7$"
like "status: room" "$(part status 1)" "^Free room +[0-9.]+ [KMGT]B$"
like "status: processes" "$(part status 1)" "^Processes +[0-9]+ of at most 16384$"
like "status for scripts" "$(part "status --raw" 1)" "^vfds=[0-9]+/4096$"
like "no snapshot yet" "$(part snapshot 1)" "^There is no snapshot yet.$"
like "nothing to check" "$(part "snapshot check" 1)" "^= 1$"
like "saved" "$(part "snapshot save" 1)" "^Saved: [0-9]+ programs, [0-9.]+ [KM]B$"
like "who took it" "$(part snapshot 2)" "^Taken less than a minute ago \([0-9-]+ [0-9:]+\) by ayana snapshot save, [0-9.]+ [KM]B$"
like "programs in it" "$(part snapshot 2)" "^ +[0-9]+ +bash +is not resumed: "
like "whole" "$(part "snapshot check" 2)" "^The snapshot is whole.$"
like "deleted" "$(part snapshot 3)" "^There is no snapshot yet.$"
like "cache" "$(part cache 1)" "^[0-9]+ programs noted, [0-9.]+ [KM]?B$"
like "cache cleared" "$(part "cache clear" 1)" "^Deleted [0-9]+, "
like "unknown word" "$(part nonsense 1)" "^= 2$"
like "no such process" "$(part "debug stop 99999" 1)" "there is no such process"
like "Android away" "$(part "android info" 1)" "^= 126$"
grep -n "unbound variable\|line [0-9]*:" $W/all && echo "FAIL the command broke"
kill $KEEPER 2>/dev/null
echo "@@end"
