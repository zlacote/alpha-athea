# A tracer written like strace logs every stop of a program.
for m in cont syscall; do for t in calls signal fork; do
  echo "== traceme $m $t"
  timeout -s KILL 20 ./trace_log traceme $m ./trace_target $t < /dev/null
  echo "rc=$?"
done; done
