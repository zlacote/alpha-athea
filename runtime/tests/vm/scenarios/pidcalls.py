"""What the calls that name a process do in a process namespace. Prints the same on Linux and in Ayana."""
import errno, os, signal, sys, time

CLONE_NEWPID = 0x20000000
sys.stdout.reconfigure(line_buffering=True)


def show(name, f):
    try:
        print(name, f())
    except OSError as e:
        print(name, errno.errorcode[e.errno])


def child(f, flags=0):
    """f() in a new process; returns its number and how it ended."""
    if flags:
        os.unshare(flags)
    p = os.fork()
    if p == 0:
        code = 1
        try:
            code = f() or 0
        finally:
            sys.stdout.flush()
            os._exit(code)
    return p, os.waitstatus_to_exitcode(os.waitpid(p, 0)[1])


def reads(path):
    with open(path) as f:
        return f.read()


def ps(what, *of):
    """What ps would show: `all` the commands, the `kids` of a process, the number of the one with that `args`."""
    for d in sorted((d for d in os.listdir("/proc") if d.isdigit()), key=int):
        try:
            stat = reads("/proc/%s/stat" % d)
            args = reads("/proc/%s/cmdline" % d).rstrip("\0").replace("\0", " ")
        except OSError:
            continue
        ppid = stat.rsplit(")", 1)[1].split()[1]
        if what == "all" and int(d) != os.getpid():
            print(stat.split("(", 1)[1].rsplit(")", 1)[0], *(ppid if of else ()))
        if (what == "kids" and ppid == of[0]) or (what == "args" and args == of[0]):
            print(d)


def init():
    print("ids", os.getpid(), os.getppid(), os.getpgid(0) == os.getpgrp(), os.getsid(0))
    show("setsid", os.setsid)
    print("group", os.getpgrp(), os.getsid(0), os.getpgid(1), os.getsid(1))
    show("setpgid", lambda: os.setpgid(1, 1))
    show("kill of nobody", lambda: os.kill(99999, 0))
    show("kill all", lambda: os.kill(-1, 0))
    for s in signal.SIGKILL, signal.SIGTERM, signal.SIGSEGV, signal.SIGSTOP:
        show("kill self", lambda: os.kill(1, s))
    show("by pidfd", lambda: signal.pidfd_send_signal(os.pidfd_open(1), signal.SIGKILL))
    print("child is not spared", spawn("kill $$"), spawn("(sleep 1; true) & kill $!; wait $!"))
    got = []
    signal.signal(signal.SIGTERM, lambda *a: got.append(1))
    os.kill(1, signal.SIGTERM)
    print("with a handler", got)
    r, w = os.pipe()
    p = os.fork()
    if p == 0:
        print("child", os.getppid(), os.getpgid(0), os.getpgid(1), os.getpid() == os.getpgid(0))
        os.kill(1, signal.SIGTERM)
        sys.stdout.flush()
        if os.fork() == 0:  # it loses its parent
            time.sleep(0.4)
            os.write(w, str(os.getppid()).encode())
            os._exit(0)
        os._exit(7)
    print("wait", os.waitpid(p, 0)[0] == p, len(got))
    print("orphan of", os.read(r, 9))
    print("reaped", os.wait()[0] > 1)
    si = os.fork()
    if si == 0:
        os._exit(5)
    x = os.waitid(os.P_PID, si, os.WEXITED)
    print("waitid", x.si_pid == si, x.si_status)
    signal.pthread_sigmask(signal.SIG_BLOCK, [signal.SIGUSR1, signal.SIGCHLD])
    p = os.fork()
    if p == 0:
        os.kill(1, signal.SIGUSR1)
        os._exit(0)
    for s in signal.SIGUSR1, signal.SIGCHLD:
        x = signal.sigwaitinfo([s])
        print("signal", x.si_signo, x.si_pid == p)
    print("spawned", spawn("echo $PPID; test $$ -gt 1; echo $?; exit 4"))
    print("threads", len(os.listdir("/proc/self/task")), os.listdir("/proc/self/task") == [os.readlink("/proc/self")])
    show("wait of nobody", lambda: os.waitpid(-1, 0))
    fd = os.pidfd_open(1)
    print("pidfd", reads("/proc/self/fdinfo/%d" % fd).count("Pid:") if os.path.exists("/proc/self/fdinfo/%d" % fd) else 1)
    show("pidfd of nobody", lambda: os.pidfd_open(99999))
    show("sched", lambda: os.sched_getaffinity(1) == os.sched_getaffinity(0))
    show("priority", lambda: os.getpriority(os.PRIO_PROCESS, 1))
    print("nested", child(lambda: print("ids", os.getpid(), os.getppid()), CLONE_NEWPID)[1])


def joined():
    print("ids", os.getpid() > 1, os.getppid())
    show("group of it", lambda: os.getpgid(1) >= 0)
    show("setpgid of it", lambda: os.setpgid(1, 0))
    show("wait for it", lambda: os.waitpid(1, 0))


def spawn(script):
    p = os.posix_spawn("/bin/sh", ["sh", "-c", script], os.environ)
    return os.waitstatus_to_exitcode(os.waitpid(p, 0)[1])


def told():
    """A signal from outside comes from nobody."""
    r, w = os.pipe()
    r2, w2 = os.pipe()
    os.unshare(CLONE_NEWPID)
    p = os.fork()
    if p == 0:
        signal.pthread_sigmask(signal.SIG_BLOCK, [signal.SIGUSR1])
        os.write(w, b"r")
        x = signal.sigwaitinfo([signal.SIGUSR1])
        print("told", x.si_pid, os.getppid())
        os._exit(0)
    os.read(r, 1)
    os.kill(p, signal.SIGUSR1)
    os.waitpid(p, 0)
    os.unshare(0)


def vforked():
    os.unshare(CLONE_NEWPID)
    print("first spawned", spawn("echo $$ $PPID; readlink /proc/self | grep -c .; sh -c 'echo $PPID'; exit 2"))
    show("spawn after it", lambda: spawn("true"))


def back():
    fd = os.open("/proc/self/ns/pid", os.O_RDONLY)
    os.unshare(CLONE_NEWPID)
    os.setns(fd, 0)
    print("back", child(lambda: print("first", os.getpid() == 1))[1])
    print("up", child(lambda: show("setns", lambda: os.setns(fd, CLONE_NEWPID)), CLONE_NEWPID)[1])


def outside():
    for f in back, told, vforked:
        print(f.__name__, child(f)[1])
    me = os.getpid()
    print("unshare", child(lambda: print("ids", os.getpid(), os.getppid()), CLONE_NEWPID)[1])
    print("still", os.getpid() == me)
    show("its first process has ended", lambda: os.fork() or os._exit(0))
    show("unshare again", lambda: os.unshare(CLONE_NEWPID))


{"init": init, "joined": joined, "outside": outside, "ps": ps}[sys.argv[1]](*sys.argv[2:])
