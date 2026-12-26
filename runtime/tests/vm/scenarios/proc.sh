# What /proc says of programs.
echo "== processes"; (ulimit -Sn 500; ulimit -Hn 700; ulimit -Sc 0; ulimit -Hc 4; python3 -S proc.py 2>&1)
echo "== starts"
printf '#!/bin/sh\necho "$# $0 $1"\n' > /tmp/count
printf '#!/tmp/outer -a\n' > /tmp/nested
printf '#!/bin/sh -e\necho "$@"\n' > /tmp/outer
chmod 755 /tmp/count /tmp/nested /tmp/outer
./start_many 40
echo "== ignored signals over exec"
# Without clone3 glibc ignores its own two signals (32, 33) in what posix_spawn starts.
ignored() { while read -r _ m; do printf '%x\n' $((0x$m & ~0x180000000)); done; }
(trap '' USR1 PIPE SEGV
grep SigIgn /proc/self/status
trap - PIPE
grep SigIgn /proc/self/status; bash -c 'grep SigIgn /proc/self/status; trap "" HUP; (exec grep SigIgn /proc/self/status)'
python3 -c '
import os, signal
for d in ([], [signal.SIGUSR1], [signal.SIGPIPE, signal.SIGXFSZ]):
    os.waitpid(os.posix_spawn("/bin/grep", ["grep", "SigIgn", "/proc/self/status"], os.environ, setsigdef=d), 0)'
trap - USR1 SEGV
grep SigIgn /proc/self/status) | ignored
echo "== a blocked signal is there at once when let in"
python3 -S -c '
import os, signal
got = []
signal.signal(signal.SIGUSR1, lambda *a: got.append(1))
for i in range(3000):
    signal.pthread_sigmask(signal.SIG_BLOCK, [signal.SIGUSR1])
    os.kill(os.getpid(), signal.SIGUSR1)
    before = len(got)
    signal.pthread_sigmask(signal.SIG_UNBLOCK, [signal.SIGUSR1])
    if (before, len(got)) != (i, i + 1): print("late", i, before, len(got)); break
print(len(got))'
