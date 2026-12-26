# Whole programs: identities and signals from python, signals against blocking calls, strace.
echo "== files"; python3 files.py
echo "== identity"; python3 identity.py
echo "== signals"; timeout 60 ./signal_race; echo "rc=$?"
echo "== threads that create threads"; timeout 60 ./thread_born; echo "rc=$?"
T=$(mktemp -d)
echo "== strace"
timeout 20 strace -o $T/1 /bin/true; echo "rc=$?"
sed 's/(.*//' $T/1 | grep -vE '^(rseq|mmap|munmap|brk|mprotect)'
echo "== strace -f"
timeout 20 strace -f -e trace=execve,write,exit_group,wait4 -o $T/2 sh -c '/bin/true; echo hi'; echo "rc=$?"
# A call that another process cuts in two is one line again.
awk '{ p = $1 } / <unfinished \.\.\.>$/ { sub(/ <unfinished \.\.\.>$/, ""); part[p] = $0; next }
     / <\.\.\. [a-z0-9_]+ resumed>/ { sub(/^.* resumed>/, ""); $0 = part[p] $0 } { print }' $T/2 |
sed 's/^[0-9]*/PID/;s/0x[0-9a-f]*/ADDR/g;s/si_pid=[0-9]*/si_pid=N/;s/, si_utime=.*}/}/;s/ = [0-9]\{2,\}$/ = N/;s/ \/\* .* \*\///' | sed 's/) *= /) = /' | sort
echo "== strace -p"
sleep 30 & P=$!; sleep 0.5; (sleep 3; kill $P) &
timeout 15 strace -q -p $P -o $T/3; echo "rc=$?"
tail -1 $T/3
echo "== detach"
sleep 4 & P=$!; sleep 0.5; timeout -s INT 1.5 strace -q -o $T/4 -p $P; wait $P; echo "sleep=$?"
