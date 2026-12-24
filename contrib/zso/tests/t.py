#!/usr/bin/python3
"""Helpers for the tests that a shell is too slow or too coarse for."""
import errno
import fcntl
import mmap
import multiprocessing
import os
import random
import signal
import struct
import sys
import time

GETCHANGE = 0x80408305		# _IOR(0x83, 5, 64 bytes)
SETDELEG = 1024 + 16


def getchange(path):
    fd = os.open(path, os.O_RDONLY)
    try:
        return struct.unpack("8Q", fcntl.ioctl(fd, GETCHANGE, bytes(64)))
    finally:
        os.close(fd)


def cmd_ver(path):
    names = "pool_epoch ds_guid ds_epoch mount_id object gen seq flags"
    for name, value in zip(names.split(), getchange(path)):
        print("%s=%#x" % (name, value))


def cmd_ctime(path, count="2000"):
    """How often do two writes leave the same ctime?  And the same seq?"""
    same_time = same_seq = 0
    last = None
    for i in range(int(count)):
        with open(path, "wb") as f:
            f.write(b"%08d" % i)
        now = (os.stat(path).st_ctime_ns, getchange(path)[6])
        if last is not None:
            same_time += now[0] == last[0]
            same_seq += now[1] == last[1]
        last = now
    print("writes=%s same_ctime=%d same_seq=%d" % (count, same_time, same_seq))
    return same_seq != 0


def write_open(path, n, state):
    with open(path, "r+b", buffering=0) as f:
        f.write(b"%016d" % n)


def write_keep(path, n, state):
    if "f" not in state:
        state["f"] = open(path, "r+b", buffering=0)
    os.pwrite(state["f"].fileno(), b"%016d" % n, 0)


def write_mmap(path, n, state):
    with open(path, "r+b") as f:
        m = mmap.mmap(f.fileno(), 16)
        m[0:16] = b"%016d" % n
        m.close()


def write_rename(path, n, state):
    with open(path + ".new", "wb") as f:
        f.write(b"%016d" % n)
    os.rename(path + ".new", path)


WRITERS = {"open": write_open, "keep": write_keep, "mmap": write_mmap,
           "rename": write_rename}


def race_writer(path, how, shared, stop):
    state = {}
    n = 1
    while not stop.is_set():
        WRITERS[how](path, n, state)
        shared.value = n
        n += 1
        if how != "keep" or random.random() < 0.01:
            time.sleep(random.random() * 0.02)


def cmd_race(origin, cache, how, seconds="10"):
    """A read that starts after a write returned must not see less."""
    with open(origin, "wb") as f:
        f.write(b"%016d" % 0)
    shared = multiprocessing.Value("Q", 0)
    stop = multiprocessing.Event()
    w = multiprocessing.Process(target=race_writer,
                                args=(origin, how, shared, stop))
    w.start()
    reads = old = gone = 0
    top = -1
    end = time.time() + float(seconds)
    while time.time() < end:
        before = shared.value
        try:
            with open(cache, "rb", buffering=0) as f:
                got = int(f.read(16))
        except OSError as e:
            # Replaced between the lookup and the open.
            if e.errno in (errno.ESTALE, errno.ENOENT) and how == "rename":
                gone += 1
                continue
            raise
        reads += 1
        if got < before or got < top:
            old += 1
            if old <= 3:
                print("read %d, but %d was written (last %d)" %
                      (got, before, top))
        top = max(top, got)
    stop.set()
    w.join()
    print("%s: writes=%d reads=%d old=%d retried=%d" %
          (how, shared.value, reads, old, gone))
    return old != 0 or reads < 100 or shared.value < 50


def cmd_mmaphole(origin, cache):
    """A page that is still dirty takes a second store without a page fault."""
    size = 65536
    with open(origin, "wb") as f:
        f.write(b"0" * size)
    bad = 0
    for i in range(1, 30):
        for letter in (b"A", b"B"):
            with open(origin, "r+b") as f:
                m = mmap.mmap(f.fileno(), size)
                m[0:8] = letter + b"%07d" % i
                m.close()
            with open(cache, "rb") as f:
                got = f.read(8)
            bad += got != letter + b"%07d" % i
    print("mmaphole: bad=%d" % bad)
    return bad != 0


def splice_read(fd):
    r, w = os.pipe()
    try:
        os.splice(fd, w, 16, offset_src=0)
        return int(os.read(r, 16))
    finally:
        os.close(r)
        os.close(w)


def cmd_splice(origin, cache, wait="0"):
    """splice() on a descriptor that stays open uses pages of the kernel.

    After more than a second there is a grant, and then what a write replaced
    is gone when it returns.  Without one the pages live for some ms."""
    write_open(origin, 0, {})
    fd = os.open(cache, os.O_RDONLY)
    wait = float(wait)
    old = 0
    for i in range(1, 11 if wait > 1 else 101):
        time.sleep(wait if wait > 1 else 0)
        splice_read(fd)
        write_open(origin, i, {})
        time.sleep(0 if wait > 1 else wait)
        old += splice_read(fd) != i
        old += splice_read(fd) != i
    print("splice: old=%d" % old)
    return old != 0


def cmd_splicecut(cache, seconds):
    """The same when the origin goes away: an error, not what it was."""
    fd = os.open(cache, os.O_RDONLY)
    print("before: %d" % splice_read(fd))
    time.sleep(float(seconds))
    got = outcome(splice_read, fd)
    print("after: %s" % (got,))
    return got[0] != "error"


def cmd_watch(cache, log, seconds):
    """Read again and again.  Log the time, and the value or the error."""
    end = time.time() + float(seconds)
    with open(log, "w", buffering=1) as out:
        while time.time() < end:
            start = time.time()
            try:
                with open(cache, "rb", buffering=0) as f:
                    got = f.read(64).decode().strip()
            except OSError as e:
                got = "E:" + errno.errorcode[e.errno]
            out.write("%.3f %.3f %s\n" % (start, time.time(), got))
            time.sleep(0.05)


def cmd_judge(log, done, old):
    """No read that started after `done` may have returned `old`."""
    late = served = 0
    kinds = {}
    slowest = 0
    for line in open(log):
        start, stop, got = line.split(None, 2)
        got = got.strip()
        kinds[got] = kinds.get(got, 0) + 1
        slowest = max(slowest, float(stop) - float(start))
        if got == old:
            served += 1
            late += float(start) > float(done)
    print("judge: %s, slowest %.1f s, old after the write: %d" %
          (kinds, slowest, late))
    return late != 0 or served == 0


def cmd_lease(path, ready, kind="lease"):
    """Hold a lease or delegation and tell when the kernel wants it back."""
    fd = os.open(path, os.O_RDONLY)
    signal.pthread_sigmask(signal.SIG_BLOCK, [signal.SIGIO])
    if kind == "deleg":
        fcntl.fcntl(fd, SETDELEG, struct.pack("IHH", 0, fcntl.F_RDLCK, 0))
    else:
        fcntl.fcntl(fd, fcntl.F_SETLEASE, fcntl.F_RDLCK)
    open(ready, "w").close()
    got = signal.sigtimedwait([signal.SIGIO], 15)
    print("broken" if got else "not broken")
    if kind == "deleg":
        fcntl.fcntl(fd, SETDELEG, struct.pack("IHH", 0, fcntl.F_UNLCK, 0))
    else:
        fcntl.fcntl(fd, fcntl.F_SETLEASE, fcntl.F_UNLCK)


def cmd_fsync(path, script):
    """write, run the script, fsync: it must tell that data may be lost."""
    fd = os.open(path, os.O_WRONLY | os.O_CREAT, 0o644)
    os.write(fd, b"first\n")
    os.fsync(fd)
    os.write(fd, b"second\n")
    if os.system(script) != 0:
        raise SystemExit("script failed")
    try:
        os.fsync(fd)
        print("fsync: ok")
    except OSError as e:
        print("fsync: " + errno.errorcode[e.errno])


def cmd_append(path, tag, count):
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o644)
    for i in range(int(count)):
        os.write(fd, b"%s %06d\n" % (tag.encode(), i))
    os.close(fd)


def excl_one(args):
    path, who = args
    try:
        os.close(os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY))
        return who
    except FileExistsError:
        return None


def cmd_excl(a, b, count):
    """Two clients make the same names.  Each name has one winner."""
    wrong = 0
    with multiprocessing.Pool(2) as pool:
        for i in range(int(count)):
            r = pool.map(excl_one, [("%s/x%d" % (a, i), "a"),
                                    ("%s/x%d" % (b, i), "b")], 1)
            wrong += sum(x is not None for x in r) != 1
    print("excl: wrong=%s" % wrong)
    return wrong != 0


def outcome(func, *args, **kw):
    try:
        return ("ok", func(*args, **kw))
    except OSError as e:
        return ("error", errno.errorcode.get(e.errno, e.errno))


def slurp(path):
    with open(path, "rb") as f:
        return f.read()


def put(path, off, data):
    fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o644)
    try:
        os.pwrite(fd, data, off)
    finally:
        os.close(fd)


def renameat2(a, b, flags):
    import ctypes
    libc = ctypes.CDLL(None, use_errno=True)
    if libc.renameat2(-100, a.encode(), -100, b.encode(), flags) != 0:
        e = ctypes.get_errno()
        raise OSError(e, os.strerror(e))


def look(path):
    st = os.lstat(path)
    kind = st.st_mode
    size = 0 if os.path.isdir(path) and not os.path.islink(path) \
        else st.st_size
    return (oct(kind), size, st.st_uid, st.st_gid)


def model_step(rng, roots, ref, sizes):
    """One random operation, on the reference and on one of the mounts."""
    top = rng.choice(roots)
    def name():
        depth = rng.choice((1, 1, 2, 2, 3))
        return "/".join(rng.choice("abcdefgh") for _ in range(depth))
    p, q = name(), name()
    data = os.urandom(rng.choice(sizes))
    off = rng.choice((0, 0, 1, 4096, 131072, 1048570))
    mode = rng.choice((0o600, 0o644, 0o755))
    op, func = rng.choice((
        ("put", lambda r: put(r + p, off, data)),
        ("put", lambda r: put(r + p, off, data)),
        ("read", lambda r: slurp(r + p)),
        ("read", lambda r: slurp(r + p)),
        ("mkdir", lambda r: os.mkdir(r + p, mode)),
        ("mkdir", lambda r: os.mkdir(r + p, mode)),
        ("rmdir", lambda r: os.rmdir(r + p)),
        ("unlink", lambda r: os.unlink(r + p)),
        ("rename", lambda r: os.rename(r + p, r + q)),
        ("rename", lambda r: os.rename(r + p, r + q)),
        ("rename", lambda r: os.rename(r + p, r + q)),
        ("renamex", lambda r: renameat2(r + p, r + q, 1)),
        ("symlink", lambda r: os.symlink(q, r + p)),
        ("readlink", lambda r: os.readlink(r + p)),
        ("chmod", lambda r: os.chmod(r + p, mode)),
        ("truncate", lambda r: os.truncate(r + p, off)),
        ("list", lambda r: sorted(os.listdir(r + p))),
        ("stat", lambda r: look(r + p)),
    ))
    want = outcome(func, ref + "/")
    got = outcome(func, top + "/")
    return op, p, q, want, got


def tree(top):
    out = {}
    for d, dirs, files in os.walk(top):
        for n in dirs + files:
            p = os.path.join(d, n)
            out[os.path.relpath(p, top)] = (
                look(p), os.readlink(p) if os.path.islink(p)
                else slurp(p) if os.path.isfile(p) else None)
    return out


def cmd_model(ref, seed, count, *roots):
    """Do the same on a local file system, and compare each answer."""
    rng = random.Random(int(seed))
    wrong = 0
    ops = {}
    for i in range(int(count)):
        op, p, q, want, got = model_step(rng, roots, ref, (0, 5, 5000, 70000))
        ops[op, want[0]] = ops.get((op, want[0]), 0) + 1
        if want != got:
            wrong += 1
            if wrong <= 10:
                print("%d %s %s %s: want %.80r, got %.80r" %
                      (i, op, p, q, want, got))
    a, b = tree(ref), tree(roots[0])
    if a != b:
        wrong += 1
        print("trees differ:", sorted(k for k in set(a) | set(b)
                                      if a.get(k) != b.get(k))[:10])
    done = sum(v for k, v in ops.items() if k[1] == "ok")
    print("model: ops=%s ok=%d wrong=%d files=%d" % (count, done, wrong,
                                                   len(a)))
    return wrong != 0 or done < int(count) // 10


def cmd_down(top, count, reference):
    """With a member down: right data or EHOSTDOWN, and nothing else."""
    kinds = {}
    for i in range(int(count)):
        p = "%s/f%d" % (top, i)
        r = outcome(slurp, p)
        if r[0] == "ok":
            r = ("ok", r[1] == slurp("%s/f%d" % (reference, i)))
        kinds[r] = kinds.get(r, 0) + 1
    print("down: %s" % kinds)
    return not (set(kinds) == {("ok", True), ("error", "EHOSTDOWN")})


def cmd_rewrite(top, count, reference, tag):
    """Replace what can be replaced, and keep the reference in step."""
    done = 0
    for i in range(int(count)):
        data = b"%s %d\n" % (tag.encode(), i)
        r = outcome(put_new, "%s/f%d" % (top, i), data)
        if r[0] == "ok":
            put_new("%s/f%d" % (reference, i), data)
            done += 1
        elif r[1] != "EHOSTDOWN":
            print("f%d: %s" % (i, r[1]))
            return 1
    print("rewrite: %d of %s" % (done, count))


def put_new(path, data):
    with open(path, "wb") as f:
        f.write(data)


def cmd_shuffle(top, seed):
    """Rename files at random until killed."""
    rng = random.Random(int(seed))
    while True:
        a = "%s/d%d/%d" % (top, rng.randrange(4), rng.randrange(400))
        b = "%s/d%d/%d" % (top, rng.randrange(4), 1000 + rng.randrange(10**6))
        outcome(os.rename, a, b)
        c = b.rsplit("/", 1)[0] + "/%d" % rng.randrange(400)
        if not os.path.lexists(c):
            outcome(renameat2, b, c, 1)


def cmd_contents(top):
    """All different contents below top."""
    seen = {}
    for d, _, files in os.walk(top):
        for n in files:
            data = slurp(os.path.join(d, n))
            seen[data] = seen.get(data, 0) + 1
    print("contents: different=%d files=%d" % (len(seen), sum(seen.values())))


if __name__ == "__main__":
    sys.exit(globals()["cmd_" + sys.argv[1]](*sys.argv[2:]) or 0)
