# Job control: a process can be named as soon as fork returns, however late it runs.
count() { # <times> <script>: how often it hangs
  local hung=0 i
  for i in $(seq $1); do
    timeout -s KILL 5 bash -c "$2" >/dev/null 2>&1; [ $? = 137 ] && hung=$((hung + 1))
  done
  echo "hung $hung"
}
echo "== pipeline killed at once"
count 60 'set -m; sleep 50 | sleep 51 & kill %1; wait' 2>/dev/null
echo "== pipeline killed later"
count 15 'set -m; sleep 50 | sleep 51 | sleep 52 & sleep 0.05; kill %1; wait' 2>/dev/null
echo "== stopped job"
count 10 'set -m; sleep 50 & sleep 51 | sleep 52 & sleep 0.05; kill -STOP %2; kill %2; kill -CONT %2; kill %1; wait' 2>/dev/null
echo "== group killed at once"
python3 -c '
import os, signal, subprocess
bad = 0
for i in range(40):
    p = subprocess.Popen(["sleep", "50"], start_new_session=True)
    try: os.killpg(p.pid, signal.SIGTERM)
    except OSError: bad += 1; p.kill()
    p.wait()
print("bad", bad)
bad = 0
for i in range(40):
    pid = os.fork()
    if pid == 0: signal.pause()
    try: os.setpgid(pid, pid); os.killpg(pid, signal.SIGKILL)
    except OSError: bad += 1; os.kill(pid, signal.SIGKILL)
    os.waitpid(pid, 0)
print("bad", bad)'
