"""What a program reads in /proc about itself and others: the same inside a container and out."""
import os, sys, time


def read(path):
    with open(path, 'rb') as f:
        return f.read()


def status(pid='self'):
    return dict(l.split(':\t', 1) for l in read(f'/proc/{pid}/status').decode().splitlines() if ':\t' in l)


def stat(pid='self'):
    text = read(f'/proc/{pid}/stat').decode()
    head, rest = text.rsplit(')', 1)
    return [head.split('(', 1)[1]] + rest.split()


def show(name, path, argv):
    """Runs a program that waits for its input, and prints how it looks from outside."""
    r, w = os.pipe()
    pid = os.fork()
    if pid == 0:
        os.dup2(r, 0)
        os.close(w)
        os.execv(path, argv)
    os.close(r)
    time.sleep(1.5)
    print(name, read(f'/proc/{pid}/cmdline'), read(f'/proc/{pid}/comm'), status(pid)['Name'], stat(pid)[0],
          os.readlink(f'/proc/{pid}/exe').rsplit('/', 1)[1])
    os.close(w)
    os.waitpid(pid, 0)


print('self', read('/proc/self/cmdline'), read('/proc/self/comm'))
show('plain', '/bin/cat', ['/bin/cat'])
show('other name', '/bin/cat', ['another', '-u'])
with open('/tmp/a-script', 'w') as f:
    f.write('#!/bin/sh\nread x\n')
os.chmod('/tmp/a-script', 0o755)
show('script', '/tmp/a-script', ['/tmp/a-script', 'one', 'two words', ''])
os.symlink('/bin/cat', '/tmp/a-very-long-name-of-a-program')
show('long name', '/tmp/a-very-long-name-of-a-program', ['cat'])

s = status()
for key in ('State', 'Umask', 'Threads', 'CapInh', 'CapPrm', 'CapEff', 'CapBnd', 'CapAmb', 'Seccomp', 'Uid', 'Gid'):
    print(key, s[key])
print('memory', int(s['VmRSS'].split()[0]) > 1000, int(s['VmSize'].split()[0]) > 1000)
r = os.fork()
if r == 0:
    os.setgroups([7, 9])
    os.setgid(33)
    os.setuid(33)
    s = status()
    print('user', s['Uid'], s['Gid'], s['Groups'].split(), s['CapPrm'], s['CapEff'], s['CapBnd'])
    try:
        os.readlink(f'/proc/{os.getppid()}/exe')
        print('program of another user: shown')
    except OSError as e:
        print('program of another user', e.errno)
    sys.stdout.flush()
    os._exit(0)
os.waitpid(r, 0)
for name in ('status', 'stat', 'cmdline', 'maps', 'limits'):
    try:
        print('nobody', name, len(read(f'/proc/{r}/{name}')))
    except OSError as e:
        print('nobody', name, e.errno)

before = int(stat()[12]) + int(stat()[13])
end = time.process_time() + 0.6
while time.process_time() < end:
    pass
print('time counted', int(stat()[12]) + int(stat()[13]) - before >= 40)
since_boot = float(read('/proc/uptime').split()[0])
started = int(stat()[20]) / os.sysconf('SC_CLK_TCK')
print('started', 0 <= since_boot - started < 60)
cpu = [int(x) for x in read('/proc/stat').split(b'\n')[0].split()[1:]]
print('processor', cpu[0] + cpu[2] > 0, len(cpu))

for l in read('/proc/self/limits').decode().splitlines():
    if l.startswith(('Limit', 'Max open files', 'Max core', 'Max file size')):
        print(l)
maps = read('/proc/self/maps').decode()
print('maps', '/rootfs' in maps, 'python3' in maps, '[stack]' in maps)

print('end')
