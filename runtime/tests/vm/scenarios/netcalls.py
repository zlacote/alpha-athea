# Calls of a network namespace whose answers do not depend on the machine. netcalls.py <what> [...]
import errno, fcntl, os, signal, socket as s, struct, sys, time
STREAM, DGRAM, V4, V6 = s.SOCK_STREAM, s.SOCK_DGRAM, s.AF_INET, s.AF_INET6

def said(name, f):
    try: r = f()
    except OSError as e: r = errno.errorcode.get(e.errno, e.errno)
    print(name, r)
    return r

def ifreq(req, name, data=b''):
    with s.socket(V4, DGRAM) as x: return fcntl.ioctl(x, req, struct.pack('16s24s', name.encode(), data))[16:]

def lo(up):
    flags = struct.unpack('h', ifreq(0x8913, 'lo')[:2])[0]
    ifreq(0x8914, 'lo', struct.pack('h', flags | 1 if up else flags & ~1))

def reach():
    for f, a in ((V4, '127.0.0.1'), (V4, '127.0.0.2'), (V4, '0.0.0.0'), (V4, '8.8.8.8'), (V4, '224.0.0.1'), (V6, '::1'), (V6, '::'),
                 (V6, '2001:db8::1'), (V6, '::ffff:127.0.0.1'), (V6, '::ffff:8.8.8.8')):
        for k in (STREAM, DGRAM):
            kind = ' tcp' if k == STREAM else ' udp'
            if a != '8.8.8.8' and a != '224.0.0.1' and a[:5] != '2001:' and a[-7:] != '8.8.8.8': said('bind ' + a + kind, lambda: s.socket(f, k).bind((a, 8088)))
            said('connect ' + a + kind, lambda: s.socket(f, k).connect((a, 9)))
            if k == DGRAM: said('send ' + a + kind, lambda: s.socket(f, k).sendto(b'x', (a, 9)))

def quiet():
    x = s.socket(); x.setblocking(False)
    said('without waiting', lambda: x.connect(('127.0.0.1', 9)))
    time.sleep(0.2)
    print(errno.errorcode[x.getsockopt(s.SOL_SOCKET, s.SO_ERROR)])
    u = s.socket(V4, DGRAM); u.connect(('127.0.0.1', 9)); u.send(b'x'); time.sleep(0.1)
    said('nobody there', lambda: u.send(b'x'))

def serve():
    for f, listen, ask in ((V4, '127.0.0.1', '127.0.0.1'), (V4, '0.0.0.0', '127.0.0.3'), (V6, '::1', '::1'), (V6, '::', '::1'), (V6, '::', '127.0.0.1')):
        with s.socket(f, STREAM) as l:
            l.setsockopt(s.SOL_SOCKET, s.SO_REUSEADDR, 1)
            l.bind((listen, 80)); l.listen()
            print(listen, 'is', l.getsockname()[:2])
            with s.create_connection((ask, 80)) as c:
                a, who = l.accept()
                print(' peer', c.getpeername()[:2], who[0], who[1] == c.getsockname()[1], a.getsockname()[:2], a.getpeername()[:2] == who[:2])
                c.sendall(b'hello'); print(' got', a.recv(9)); a.close()
    a, b = s.socket(V4, DGRAM), s.socket(V4, DGRAM)
    a.bind(('127.0.0.1', 53)); b.sendto(b'who?', ('127.0.0.1', 53))
    m, who = a.recvfrom(99); print(m, who[1] == b.getsockname()[1]); a.sendto(b'me', who)
    m, _, _, who = b.recvmsg(99); print(m, who)
    b.connect(('127.0.0.1', 53)); b.send(b'again'); print(a.recv(9), b.getpeername())
    b.sendmsg([b'mes', b'sage'], [], 0, ('127.0.0.1', 53)) if False else b.sendmsg([b'mes', b'sage']); print(a.recv(9))
    c = s.socket(V4, DGRAM); c.sendmsg([b'one'], [], 0, ('127.0.0.1', 53)); m, who = a.recvfrom(9); print(m, who[1] == c.getsockname()[1])
    r = s.socket(V4, DGRAM); r.bind(('127.0.0.1', 0)); c.sendto(b'free', r.getsockname()); print(r.recv(9))

def taken():
    a, b = s.socket(), s.socket()
    a.bind(('127.0.0.1', 8080)); said('twice', lambda: b.bind(('127.0.0.1', 8080))); said('elsewhere', lambda: b.bind(('127.0.0.2', 8080)))
    c = s.socket(); said('all of them', lambda: c.bind(('0.0.0.0', 8080)))
    a.close(); b.close(); said('free again', lambda: c.bind(('0.0.0.0', 8080)))
    d, e = s.socket(), s.socket()
    for x in (d, e): x.setsockopt(s.SOL_SOCKET, s.SO_REUSEPORT, 1)
    d.bind(('127.0.0.1', 90)); said('shared', lambda: e.bind(('127.0.0.1', 90)))
    said('it has a name', lambda: d.bind(('127.0.0.1', 91)))
    six, four = s.socket(V6), s.socket()
    six.setsockopt(s.IPPROTO_IPV6, s.IPV6_V6ONLY, 1)
    six.bind(('::', 70)); said('each its own', lambda: four.bind(('0.0.0.0', 70)))

def abstract():
    a = s.socket(s.AF_UNIX); a.bind('\0ayana-name'); a.listen()
    c = s.socket(s.AF_UNIX); c.connect('\0ayana-name'); print(c.getpeername(), a.getsockname(), a.accept()[0].getsockname())

def netlink(kind, flags, body, extra=b''):
    x = s.socket(s.AF_NETLINK, s.SOCK_RAW, 0); x.bind((0, 0)); x.settimeout(3)
    x.sendto(struct.pack('IHHII', 16 + len(body) + len(extra), kind, flags | 1, 7, 0) + body + extra, (0, 0))
    out, more = [], True
    while more:
        d, who = x.recvfrom(65536)
        assert who == (0, 0), who
        while d:
            n, t, f, seq, pid = struct.unpack('IHHII', d[:16])
            assert seq == 7 and pid == x.getsockname()[0]
            if t == 3: more = False
            elif t == 2:
                e = -struct.unpack('i', d[16:20])[0]; out.append(errno.errorcode[e] if e else 'done'); more = False
            else:
                out.append(d[16:n]); more = bool(f & 2)
            d = d[(n + 3) & ~3:]
    return out

def links():
    print('ifaces', s.if_nameindex(), said('no such', lambda: s.if_nametoindex('eth0')))
    for m in netlink(18, 0x300, bytes(16)): print('link', struct.unpack('BxHiII', m[:16])[1:])
    print('addresses', sorted((m[0], m[1], m[3]) for m in netlink(22, 0x300, bytes(8))))
    for name, req in ('flags', 0x8913), ('address', 0x8915), ('mask', 0x891b), ('mtu', 0x8921), ('hw', 0x8927), ('index', 0x8933), ('queue', 0x8942):
        said(name, lambda: ifreq(req, 'lo')[:8].hex())
        said(name, lambda: ifreq(req, 'wlan0')[:8].hex())
    print('add one', netlink(16, 0x605, bytes(16), struct.pack('HH4s', 8, 3, b'xx0')))
    print('add again', netlink(20, 0x605, struct.pack('BBBBi', 2, 8, 0x80, 254, 1), struct.pack('HH4sHH4s', 8, 2, s.inet_aton('127.0.0.1'), 8, 1, s.inet_aton('127.0.0.1'))))
    print('a way out', netlink(24, 0x605, struct.pack('BBBBBBBBI', 2, 0, 0, 0, 254, 4, 0, 1, 0), struct.pack('HH4s', 8, 5, s.inet_aton('10.0.0.1'))))

def held():
    # A server that whoever started it does not outlive.
    l = s.socket(); l.setsockopt(s.SOL_SOCKET, s.SO_REUSEADDR, 1); l.bind(('127.0.0.1', int(sys.argv[2]))); l.listen()
    n = s.socket(s.AF_UNIX); n.bind('\0held' + sys.argv[2]); n.listen()
    if os.fork(): os._exit(0)
    signal.alarm(60); open('/tmp/held.' + sys.argv[3], 'w').write(str(os.getpid()))
    while True:
        c, _ = l.accept(); c.sendall(sys.argv[3].encode()); c.close()

def ask():
    said('port', lambda: s.create_connection(('127.0.0.1', int(sys.argv[2])), 5).recv(99).decode())
    def named():
        c = s.socket(s.AF_UNIX); c.connect('\0held' + sys.argv[2]); return 'there'
    said('name', named)

def nobody(): print(said('may', lambda: lo(True)), netlink(16, 5, struct.pack('BxHiII', 0, 0, 1, 1, 1)))

what = sys.argv[1]
if what == 'up': lo(True)
elif what == 'down': lo(False)
else: globals()[what]()
