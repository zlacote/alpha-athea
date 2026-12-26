"""Files with several names, links, and what a file carries with it: the same inside a container and out."""
import os

T = '/tmp/files'
os.mkdir(T)
A, B, L, GONE = T + '/a', T + '/b', T + '/link', T + '/nowhere'


def say(name, call):
    try:
        print(name, call())
    except OSError as e:
        print(name, type(e).__name__, e.errno)


with open(A, 'w') as f:
    f.write('hello')
os.link(A, B)
os.symlink(A, L)
os.symlink('/no/such/file', GONE)
print('names', os.stat(A).st_nlink, os.stat(A).st_ino == os.stat(B).st_ino)

for path in (A, B):
    for follow in (True, False):
        tag = f'{path[-1]} follow={follow}'
        say(f'set {tag}', lambda: os.setxattr(path, 'user.one', b'1', follow_symlinks=follow))
        say(f'get {tag}', lambda: os.getxattr(path, 'user.one', follow_symlinks=follow))
        say(f'list {tag}', lambda: os.listxattr(path, follow_symlinks=follow))
        say(f'other name {tag}', lambda: os.getxattr(B if path == A else A, 'user.one'))
        say(f'remove {tag}', lambda: os.removexattr(path, 'user.one', follow_symlinks=follow))
        say(f'gone {tag}', lambda: os.getxattr(path, 'user.one'))
with open(B) as f:
    say('set open file', lambda: os.setxattr(f.fileno(), 'user.two', b'22'))
    say('list open file', lambda: os.listxattr(f.fileno()))

say('link: set', lambda: os.setxattr(L, 'user.three', b'3'))
say('link: list', lambda: sorted(os.listxattr(L)))
say('link: target has it', lambda: os.getxattr(A, 'user.three'))
say('link: own list', lambda: os.listxattr(L, follow_symlinks=False))
say('link: set on the link itself', lambda: os.setxattr(L, 'user.three', b'3', follow_symlinks=False))
say('link: truncate', lambda: os.truncate(L, 2))
say('link: size', lambda: os.stat(B).st_size)
say('link: room', lambda: os.statvfs(L).f_bsize == os.statvfs(A).f_bsize)
say('link: time', lambda: (os.utime(L, (5, 6)), int(os.stat(B).st_mtime))[1])
say('link: time of the link', lambda: (os.utime(L, (7, 8), follow_symlinks=False), int(os.stat(A).st_mtime), int(os.lstat(L).st_mtime))[1:])
say('names: time', lambda: (os.utime(B, (9, 10), follow_symlinks=False), int(os.stat(A).st_mtime))[1])
say('nowhere: truncate', lambda: os.truncate(GONE, 0))
say('nowhere: list', lambda: os.listxattr(GONE))
say('nowhere: room', lambda: os.statvfs(GONE))

# Owner and rights are kept beside the file; nobody comes across how.
C = T + '/c'
open(C, 'w').close()
say('rights', lambda: (os.chown(C, 33, 44), os.chmod(C, 0o4711), oct(os.stat(C).st_mode), os.stat(C).st_uid, os.stat(C).st_gid)[2:])
say('rights: list', lambda: os.listxattr(C))
say('rights: more', lambda: (os.setxattr(C, 'user.x', b'x'), os.listxattr(C))[1])
with open(C) as f:
    say('rights: open file', lambda: os.listxattr(f.fileno()))
