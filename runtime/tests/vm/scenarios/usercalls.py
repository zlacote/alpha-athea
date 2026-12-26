# What the calls about users and groups answer in a user namespace of one's own.
import os, struct, sys

def say(what, f, *a):
    try: print(what + ":", f(*a), flush=True)
    except OSError as e: print(what + ":", e.strerror, flush=True)

def text(path):
    with open(path) as f: return " ".join(f.read().split())

def put(path, what):
    fd = os.open(path, os.O_WRONLY)
    try: return os.write(fd, what.encode())
    finally: os.close(fd)

def me():
    s = dict(l.split(":", 1) for l in open("/proc/self/status"))
    return " ".join([str(os.getresuid()), str(os.getresgid()), str(os.getgroups())] + [" ".join(s[k].split()) for k in ("Uid", "Gid", "Groups", "CapEff", "CapPrm")])

def owner(path):
    s = os.stat(path)
    return "%d:%d %o" % (s.st_uid, s.st_gid, s.st_mode)

U, G, S = "/proc/self/uid_map", "/proc/self/gid_map", "/proc/self/setgroups"
part = sys.argv[1]
if part == "own":
    # One who has no rights gives itself the only number it may: its own.
    say("before", me)
    say("maps before", lambda: (text(U), text(G), text(S)))
    say("a map without a namespace", put, U, "0 1000 1")
    say("unshare", os.unshare, os.CLONE_NEWUSER)
    say("no map yet", me)
    say("maps", lambda: (text(U), text(G), text(S)))
    say("a user it knows not", os.setuid, 0)
    say("groups", os.setgroups, [])
    say("somebody else", put, U, "0 0 1")
    say("too many", put, U, "0 1000 2")
    say("no number", put, U, "0 x 1")
    say("nothing", put, U, "0 1000 0")
    say("too long", put, U, " " * 5000)
    say("group first", put, G, "0 1000 1")
    say("deny", put, S, "deny")
    say("group", put, G, "0 1000 1")
    say("deny again", put, S, "deny")
    say("allow", put, S, "allow")
    say("user", put, U, "0 1000 1\n")
    say("once more", put, U, "0 1000 1\n")
    say("maps", lambda: (text(U), text(G), text(S)))
    say("root here", me)
    say("groups", os.setgroups, [])
    for p in ("/tmp/u/mine", "/tmp/u/of-root", "/tmp/u/of-7", "/proc/self/status", "/proc/1/status"): say(p, owner, p)
    say("read what is not mine", lambda: open("/tmp/u/of-root").read())
    say("make mine another's", os.chown, "/tmp/u/mine", 5, -1)
    say("make mine mine", os.chown, "/tmp/u/mine", 0, 0)
    say("take another's", os.chown, "/tmp/u/of-7", 0, 0)
    say("open another's", os.chmod, "/tmp/u/of-7", 0o666)
    say("a device", os.mknod, "/tmp/u/dev", 0o020600, os.makedev(1, 3))
    say("a pipe", os.mkfifo, "/tmp/u/pipe"); os.unlink("/tmp/u/pipe")
    say("a name of the container", lambda: open("/proc/sys/kernel/hostname", "w"))
    say("a signal to another's", os.kill, int(sys.argv[2]), 0)
    say("a new file", lambda: (open("/tmp/u/new", "w").close(), owner("/tmp/u/new"))[1])
    if os.fork() == 0:
        os.execv("/bin/sh", ["sh", "-c", "id -u; id -g; grep CapEff /proc/self/status; cat /proc/self/uid_map; stat -c %u:%g /tmp/u/new /tmp/u/of-root"])
    os.wait()
    say("another inside", os.unshare, os.CLONE_NEWUSER)
    say("a map of it", lambda: (put(S, "deny"), put(U, "3 0 1"), put(G, "4 0 1")))
    say("inner", me)
    say("its maps", lambda: (text(U), text(G)))
    say("a file", owner, "/tmp/u/mine")
elif part == "wide":
    # Root maps many numbers into the namespace of a child, as newuidmap does for podman.
    r, w = os.pipe(); r2, w2 = os.pipe()
    os.setgroups([0])
    pid = os.fork()
    if pid == 0:
        os.unshare(os.CLONE_NEWUSER); os.write(w, b"x"); os.read(r2, 1)
        say("inside", me)
        say("maps", lambda: (text(U), text(G)))
        say("groups", os.setgroups, [0, 5, 70])
        say("unknown group", os.setgroups, [900000])
        say("shown", os.getgroups)
        say("a user", lambda: (os.setresgid(33, 33, 33), os.setresuid(33, 33, 33), me())[2])
        say("a file of it", lambda: (open("/tmp/u/wide", "w").close(), owner("/tmp/u/wide"))[1])
        say("back", os.setuid, 0)
        sys.exit()
    os.read(r, 1); p = "/proc/%d/" % pid
    say("overlap", put, p + "uid_map", "0 100 5\n3 200 5\n")
    say("user map", put, p + "uid_map", "0 1000 1\n1 100000 65536\n")
    say("group map", put, p + "gid_map", "0 1000 1\n1 100000 65536\n")
    say("seen from outside", text, p + "uid_map")
    os.write(w2, b"x"); os.waitpid(pid, 0)
    say("the file outside", owner, "/tmp/u/wide")
elif part == "files":
    # Without any namespace: who may do what to whose file.
    say("chown to itself", os.chown, "/tmp/u/of-root", 1000, -1)
    say("group of it", os.chown, "/tmp/u/mine", -1, 1000)
    say("group not of it", os.chown, "/tmp/u/mine", -1, 4)
    say("chmod", os.chmod, "/tmp/u/of-root", 0o777)
    say("proc of its own", owner, "/proc/self/status")
    fd = os.open("/proc/self", os.O_RDONLY); say("proc opened", lambda: "%d:%d" % (os.fstat(fd).st_uid, os.fstat(fd).st_gid))
    say("proc of root", owner, "/proc/1")
elif part == "sockets":
    import _socket as so
    SOL, PEERCRED, PASSCRED, PEERGROUPS, CREDS = 1, 17, 16, 59, 2
    def who(raw, pids):
        pid, uid, gid = struct.unpack("iII", raw)
        return "%s %d:%d" % (pids.get(pid, "?%d" % pid), uid, gid)
    a, b = so.socketpair(so.AF_UNIX, so.SOCK_DGRAM); names = {os.getpid(): "me"}
    say("pair", lambda: who(a.getsockopt(SOL, PEERCRED, 12), names))
    say("groups", lambda: struct.unpack("i", a.getsockopt(SOL, PEERGROUPS, 64) or b"none"))
    b.setsockopt(SOL, PASSCRED, 1)
    def got(s):
        data, extra, flags, name = s.recvmsg(10, 100)
        return data, [who(d, names) for l, t, d in extra if t == CREDS], name
    a.send(b"plain"); say("sent plainly", got, b)
    mine = struct.pack("iII", os.getpid(), os.getuid(), os.getgid())
    say("sent with a name", lambda: (a.sendmsg([b"named"], [(SOL, CREDS, mine)]), got(b)))
    if os.getuid(): say("another's number", lambda: a.sendmsg([b"x"], [(SOL, CREDS, struct.pack("iII", 1, os.getuid(), 0))]))
    if os.getuid(): say("another user", lambda: a.sendmsg([b"x"], [(SOL, CREDS, struct.pack("iII", os.getpid(), 0, 0))]))
    for path in ("/tmp/u/sock%d" % os.getuid(), "\0sock"):
        r = so.socket(so.AF_UNIX, so.SOCK_DGRAM); r.bind(path)
        c = so.socket(so.AF_UNIX, so.SOCK_DGRAM); c.bind(path + "c")
        say("to a name", lambda: (c.sendmsg([b"note"], [], 0, path), got(r)))
    l = so.socket(so.AF_UNIX, so.SOCK_STREAM); l.bind("/tmp/u/listen%d" % os.getuid()); l.listen(1)
    pid = os.fork()
    if pid == 0:
        if os.getuid() == 0: os.setresgid(5, 5, 5); os.setresuid(5, 5, 5)
        s = so.socket(so.AF_UNIX, so.SOCK_STREAM); s.connect("/tmp/u/listen%d" % (int(sys.argv[2]))); names[os.getppid()] = "parent"
        say("who listens", lambda: who(s.getsockopt(SOL, PEERCRED, 12), names)); s.recv(1); os._exit(0)
    fd, addr = l._accept(); s = so.socket(fileno=fd); names[pid] = "child"
    came = who(s.getsockopt(SOL, PEERCRED, 12), names); s.send(b"x"); os.wait(); print("who came:", came)
