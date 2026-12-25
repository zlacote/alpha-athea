import os, signal, subprocess, time, sys
S=signal
def show(tag, si): print(tag, S.Signals(si.si_signo).name, si.si_code, 'pid-ok' if si.si_pid in (os.getpid(), ch) else si.si_pid, si.si_uid, si.si_status)
S.pthread_sigmask(S.SIG_BLOCK, {S.SIGUSR1, S.SIGCHLD, S.SIGUSR2})
ch=0; os.kill(os.getpid(), S.SIGUSR1); show('self', S.sigwaitinfo({S.SIGUSR1}))
pp=os.getpid(); ch=os.fork()
if ch==0:
    os.kill(pp, S.SIGUSR2); os._exit(4)
show('child', S.sigtimedwait({S.SIGUSR2}, 5)); show('chld', S.sigtimedwait({S.SIGCHLD}, 5))
r=os.waitid(os.P_PID, ch, os.WEXITED); print('waitid', r.si_uid, r.si_status, r.si_code)
ch=os.fork()
if ch==0:
    os.setuid(1234); os.kill(pp, S.SIGUSR2) if False else None; os._exit(5)
r=os.waitid(os.P_PID, ch, os.WEXITED|os.WNOWAIT); print('waitid user', r.si_status, r.si_code); os.waitpid(ch,0)
print('timeout', S.sigtimedwait({S.SIGUSR1}, 0.05))
# groups, sessions, setpgid race
p=subprocess.Popen(['sleep','20'], start_new_session=True); print('sess', os.getsid(p.pid)==p.pid, os.getpgid(p.pid)==p.pid)
os.killpg(p.pid, S.SIGTERM); print('killpg', p.wait())
bad=0
for i in range(30):
    c=os.fork()
    if c==0: time.sleep(0.02); os._exit(0)
    os.setpgid(c,c); bad+= os.getpgid(c)!=c; os.waitpid(c,0)
print('setpgid race', bad)
p=subprocess.run(['python3','-c','import os; print(os.getresuid(), os.getresgid(), os.getgroups())'], user=1000, group=1001, extra_groups=[5,6], capture_output=True, text=True); print(p.stdout.strip(), p.stderr[-80:])
l=subprocess.Popen(['sh','-c','sleep 20 & echo $!'], start_new_session=True, stdout=subprocess.PIPE, text=True); m=int(l.stdout.readline()); l.wait()
print('orphan group', os.getpgid(m)==l.pid); os.killpg(l.pid, S.SIGKILL); time.sleep(0.2)
try: os.killpg(l.pid, 0); print('still')
except ProcessLookupError: print('ESRCH')
print(os.readlink('/proc/self/exe'))
