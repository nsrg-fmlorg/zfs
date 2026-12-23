#!/usr/bin/env python3
"""Measure how often zfs_anomalyd notices simulated encryption, and how often
it wrongly does so during ordinary work.

The simulation replaces files, that this script itself made in a dataset that
it created, by random bytes.  Nothing outside that dataset is touched.
"""
import csv
import hashlib
import os
import random
import re
import signal
import statistics
import subprocess
import time

POOL = "anomeval"
FS = POOL + "/watched"
DIR = "/" + FS
SRC = "/mnt/anomeval-src"
IMG = "/mnt/anomeval.img"
WORK = "/mnt/anomeval-work"
RUNS = int(os.environ.get("RUNS", "3"))
MARKER = ".anomaly-eval"
ROWS = []


def sh(cmd, check=True, timeout=300, **kw):
    try:
        r = subprocess.run(cmd, shell=True, text=True, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, errors="replace",
                           timeout=timeout, **kw)
    except subprocess.TimeoutExpired:
        print("stuck:", cmd, flush=True)
        os.system("ps axo pid,stat,wchan:30,etime,args | "
                  "awk '$2 ~ /D/ || /zfs|zpool/' | cut -c1-160 | head -40")
        raise
    if check and r.returncode:
        print(cmd, "\n", r.stdout[-3000:], flush=True)
        raise RuntimeError("failed: " + cmd)
    return r.stdout


def text(rng, size):
    words = [bytes(rng.choices(b"etaoinshrdlucmfwypvbgkjqxz",
                               k=rng.randint(2, 9))) for _ in range(400)]
    out = bytearray()
    while len(out) < size:
        out += b" ".join(rng.choices(words, k=200)) + b".\n"
    return bytes(out[:size])


def make_docs(path, nfiles, small=False, media=False):
    """Office-like files: text, tables, binaries, and compressed formats."""
    rng = random.Random(1)
    bins = [p for p in (os.path.join("/usr/bin", f)
                        for f in sorted(os.listdir("/usr/bin")))
            if os.path.isfile(p) and not os.path.islink(p) and
            20000 < os.path.getsize(p) < 2000000]
    for i in range(nfiles):
        d = os.path.join(path, "dir%02d" % (i % 20))
        os.makedirs(d, exist_ok=True)
        if small:
            size = rng.randint(600, 4000)
        else:
            size = min(max(int(rng.lognormvariate(11.5, 1.2)), 4096), 4 << 20)
        kind = rng.random()
        if media:
            ext, data = "jpg", rng.randbytes(size)
        elif small or kind < 0.45:
            ext, data = "txt", text(rng, size)
        elif kind < 0.6:
            ext, data = "csv", b"".join(
                b"%d,%.4f,%s\n" % (j, rng.random(), rng.choice(
                    [b"tokyo", b"osaka", b"nagoya"]))
                for j in range(size // 22 + 1))
        elif kind < 0.7:
            ext = "bin"
            with open(rng.choice(bins), "rb") as f:
                data = f.read()
        else:
            ext, data = "docx", rng.randbytes(size)
        with open(os.path.join(d, "doc%04d.%s" % (i, ext)), "wb") as f:
            f.write(data)


def files(path):
    out = []
    for d, _, names in sorted(os.walk(path)):
        out += [os.path.join(d, n) for n in sorted(names) if n != MARKER]
    return out


def digest(p):
    with open(p, "rb") as f:
        return hashlib.sha1(f.read()).digest()


def scramble(f, how):
    """Replace one test file by random bytes."""
    size = os.path.getsize(f)
    if how in ("inplace", "inplace-rename"):
        with open(f, "r+b") as o:
            o.write(os.urandom(size))
        if how == "inplace-rename":
            os.rename(f, f + ".locked")
    elif how == "truncate":
        with open(f, "wb") as o:
            o.write(os.urandom(size))
    elif how == "copy":
        with open(f + ".locked", "wb") as o:
            o.write(os.urandom(size))
        os.unlink(f)
    elif how == "copy-openssl":
        sh("head -c %d /dev/zero | openssl enc -aes-256-ctr -K %s -iv %s "
           "-out %s.locked" % (size, os.urandom(32).hex(),
                               os.urandom(16).hex(), f))
        os.unlink(f)
    elif how == "head64k":
        with open(f, "r+b") as o:
            o.write(os.urandom(min(size, 65536)))
    elif how == "every-other-16k":
        with open(f, "r+b") as o:
            for off in range(0, size, 32768):
                o.seek(off)
                o.write(os.urandom(min(size - off, 16384)))
    else:
        raise ValueError(how)
    return size


def simulate(path, how, mbps=None, per_file=0.0):
    assert os.path.realpath(path).startswith(DIR + "/")
    assert os.path.exists(os.path.join(path, MARKER))
    start, done = time.time(), 0
    for f in files(path):
        done += scramble(f, how)
        if mbps:
            time.sleep(max(0, start + done / mbps / 1e6 - time.time()))
        time.sleep(per_file)
    return time.time() - start


class Daemon:
    def __init__(self, learn=0):
        for f in ("state", "log", "notified"):
            if os.path.exists(os.path.join(WORK, f)):
                os.unlink(os.path.join(WORK, f))
        with open(WORK + "/notify", "w") as f:
            f.write('#!/bin/sh\necho "$(date +%%s.%%N)|$2|$3|$4" '
                    ">>%s/notified\n" % WORK)
        os.chmod(WORK + "/notify", 0o755)
        self.log = open(WORK + "/log", "w")
        self.p = subprocess.Popen(
            ["zfs_anomalyd", "-F", "-v", "-l", str(learn), "-s",
             WORK + "/state", "-n", WORK + "/notify"],
            stdout=self.log, stderr=subprocess.STDOUT)
        time.sleep(1.5)

    def stop(self):
        with open("/proc/%d/stat" % self.p.pid) as f:
            st = f.read().split()
        self.cpu = (int(st[13]) + int(st[14])) / os.sysconf("SC_CLK_TCK")
        self.p.send_signal(signal.SIGTERM)
        self.p.wait(20)
        self.log.close()
        with open(WORK + "/log") as f:
            out = f.read()

        def most(what):
            return max([int(x) for x in re.findall(
                r" %s=(\d+)" % what, out)] or [-1])
        self.score = most("score")
        self.bytes = most("bytes")
        self.files = most("files")

    def alarms(self):
        if not os.path.exists(WORK + "/notified"):
            return []
        with open(WORK + "/notified") as f:
            return [x.strip().split("|") for x in f]


def fresh(opts):
    for s in sh("zfs list -H -o name -t snapshot -r %s 2>/dev/null" % FS,
                check=False).split():
        sh("zfs release org.openzfs:anomaly '%s'" % s, check=False)
    sh("zfs destroy -r %s 2>/dev/null" % FS, check=False)
    sh("echo password | zfs create -o org.openzfs:anomaly=on %s %s" %
       (opts, FS))


def record(kind, name, run, alarmed, **kw):
    row = dict(kind=kind, name=name, run=run, alarm=int(bool(alarmed)), **kw)
    ROWS.append(row)
    print(time.strftime("%T"), row, flush=True)
    summarize([], quiet=True)


def attack(name, how, opts="-o compression=lz4", docs="docs", learn=0,
           runs=RUNS, **kw):
    for run in range(runs):
        fresh(opts)
        base = DIR + "/docs"
        sh("cp -r %s/%s %s" % (SRC, docs, base))
        open(base + "/" + MARKER, "w").close()
        orig = {os.path.relpath(p, base): digest(p) for p in files(base)}
        sh("zpool sync " + POOL)
        time.sleep(random.random() * 5)
        d = Daemon(learn)
        t0 = time.time()
        took = simulate(base, how, **kw)
        time.sleep(12)
        al = d.alarms()
        d.stop()
        saved = 0
        snaps = [s.split("@")[1] for s in sh(
            "zfs list -H -o name -s createtxg -t snapshot -d 1 " +
            FS).split()]
        if snaps:
            sd = "%s/.zfs/snapshot/%s/docs" % (DIR, snaps[0])
            saved = sum(1 for p, h in orig.items()
                        if os.path.exists(os.path.join(sd, p)) and
                        digest(os.path.join(sd, p)) == h)
        record("attack", name, run, al, score=d.score, bytes=d.bytes,
               files=d.files, seconds=round(took, 1),
               alarm_after=round(float(al[0][0]) - t0, 1) if al else "",
               saved_pct=round(100 * saved / len(orig)), snaps=len(snaps))


def normal(name, prepare, work, opts="-o compression=lz4", runs=2,
           kind="normal"):
    for run in range(runs):
        fresh(opts)
        sh(prepare, cwd=DIR)
        sh("zpool sync " + POOL)
        d = Daemon()
        t0 = time.time()
        failed = ""
        try:
            sh(work, cwd=DIR, timeout=2400)
        except RuntimeError:
            failed = "work failed"
        took = time.time() - t0
        time.sleep(12)
        al = d.alarms()
        d.stop()
        snaps = len(sh("zfs list -H -o name -t snapshot -d 1 " + FS).split())
        record(kind, name, run, al, snaps=snaps, score=d.score, bytes=d.bytes,
               files=d.files, seconds=round(took, 1), cpu=d.cpu, note=failed)


def busy_seconds():
    with open("/proc/stat") as f:
        v = f.readline().split()[1:]
    return (int(v[0]) + int(v[2]) + int(v[5]) + int(v[6])) / 100


def overhead():
    out = ["| data | recordsize | compression | MB/s off | MB/s on | "
           "CPU s off | CPU s on |", "|---|---|---|---|---|---|---|"]
    param = "/sys/module/zfs/parameters/zfs_dataset_sample_random"
    os.makedirs("/dev/shm/ov", exist_ok=True)
    sh("head -c 1000M /dev/urandom >/dev/shm/ov/random")
    sh("truncate -s 3G /dev/shm/ov/disk")
    sh("zpool create -f -O sync=disabled anomov /dev/shm/ov/disk")
    for rs, comp in (("128k", "lz4"), ("8k", "lz4"), ("128k", "off"),
                     ("8k", "off")):
        res = {0: [], 1: []}
        for i in range(12):
            on = (i + i // 2) % 2
            with open(param, "w") as f:
                f.write(str(on))
            sh("zfs destroy anomov/t 2>/dev/null", check=False)
            sh("zfs create -o recordsize=%s -o compression=%s "
               "-o primarycache=metadata anomov/t" % (rs, comp))
            sh("zpool sync anomov")
            time.sleep(1)
            c, t = busy_seconds(), time.time()
            sh("dd if=/dev/shm/ov/random of=/anomov/t/f bs=1M status=none; "
               "zpool sync anomov")
            res[on].append((1000 * 1.048576 / (time.time() - t),
                            busy_seconds() - c))
        m = [statistics.median(x[k] for x in res[on])
             for k in (0, 1) for on in (0, 1)]
        out.append("| random | %s | %s | %.0f | %.0f | %.2f | %.2f |" %
                   (rs, comp, *m))
        print(out[-1], flush=True)
    with open(param, "w") as f:
        f.write("1")
    sh("zpool destroy anomov; rm -rf /dev/shm/ov")
    return out


def summarize(extra, quiet=False):
    out = ["| kind | scenario | alarms / runs | alarm after s | "
           "work took s | whole in first snapshot | snapshots | max score |",
           "|---|---|---|---|---|---|---|---|"]
    keys = []
    for r in ROWS:
        if (r["kind"], r["name"]) not in keys:
            keys.append((r["kind"], r["name"]))
    for k in keys:
        rs = [r for r in ROWS if (r["kind"], r["name"]) == k]
        after = [r["alarm_after"] for r in rs if r.get("alarm_after")]
        saved = [r["saved_pct"] for r in rs if "saved_pct" in r]
        out.append("| %s | %s | %d / %d | %s | %s | %s | %d | %s |" % (
            *k, sum(r["alarm"] for r in rs), len(rs),
            "%s-%s" % (min(after), max(after)) if after else "-",
            max(r["seconds"] for r in rs),
            "%d-%d%%" % (min(saved), max(saved)) if saved else "-",
            max(r["snaps"] for r in rs), max(r["score"] for r in rs)))
    summary = "\n".join(out + [""] + extra) + "\n"
    with open("eval-summary.md", "w") as f:
        f.write(summary)
    if not quiet:
        print(summary, flush=True)
    cols = sorted({c for r in ROWS for c in r})
    with open("eval-rows.csv", "w") as f:
        w = csv.DictWriter(f, cols)
        w.writeheader()
        w.writerows(ROWS)


def attacks():
    enc = "-o compression=lz4 -o encryption=on -o keyformat=passphrase"
    off = "-o compression=off"
    attack("in place, 20 MB/s", "inplace", mbps=20)
    attack("in place, full speed", "inplace")
    attack("in place and rename, 20 MB/s", "inplace-rename", mbps=20)
    attack("truncate and rewrite, 20 MB/s", "truncate", mbps=20)
    attack("new file and remove, 20 MB/s", "copy", mbps=20)
    attack("new file by openssl and remove", "copy-openssl")
    attack("in place, 20 MB/s, while learning", "inplace", mbps=20,
           learn=604800)
    attack("in place, encrypted dataset", "inplace", enc, mbps=20)
    attack("in place, compression=off", "inplace", off, mbps=20)
    attack("new file and remove, compression=off", "copy", off, mbps=20)
    attack("first 64K of each file", "head64k", mbps=40)
    attack("every other 16K", "every-other-16k", mbps=20)
    attack("files under 4K, in place", "inplace", docs="small",
           per_file=0.005)
    attack("files under 4K, in place and rename", "inplace-rename",
           docs="small", per_file=0.005)
    attack("files under 4K, new file and remove", "copy", docs="small",
           per_file=0.005)
    attack("only compressed files, in place", "inplace", docs="media",
           mbps=20)
    attack("only compressed files, in place and rename", "inplace-rename",
           docs="media", mbps=20)
    # Too slow for the fast window
    attack("in place, one file in 2 s", "inplace", docs="slow", per_file=2.0,
           runs=1)


def ordinary(top):
    copy_docs = "cp -r %s/docs ." % SRC
    normal("git commit, repack and gc", "true",
           "git init -q a && cd a && cp -r %s/module . && git add module && "
           "git -c user.name=t -c user.email=t@example.org commit -qm a && "
           "git repack -adq && git gc -q --prune=now" % top)
    normal("build, clean, build", "cp -r %s/eval-src src" % SRC,
           "cd src && ./autogen.sh >/dev/null 2>&1 && ./configure "
           "--with-config=user >/dev/null && make -j4 >/dev/null 2>&1 && "
           "make clean >/dev/null && make -j4 >/dev/null 2>&1", runs=1)
    normal("copy 2 GB of video, replace 1 GB",
           "head -c 1G /dev/urandom >old.mp4",
           "head -c 2G /dev/urandom >new.mp4; rm old.mp4; "
           "head -c 1G /dev/urandom >old.mp4")
    normal("rsync office files twice", "true",
           "rsync -a %s/docs . && rsync -a --ignore-times %s/docs ." %
           (SRC, SRC))
    normal("backup with rotation",
           copy_docs + " && tar cf - docs | zstd -q >b1.tar.zst",
           "tar cf - docs | zstd -q >b2.tar.zst && rm b1.tar.zst && "
           "tar cf - docs | zstd -q >b1.tar.zst")
    logs = ("mkdir logs; for i in $(seq 40); do seq $i 300000 | awk "
            "'{print \"Dec 24 host app[\" $1%991 \"]: request \" "
            "$1*7919%100003 \" served in \" $1%337 \" ms\"}' "
            ">logs/app.log.$i; done")
    normal("gzip logs", logs, "gzip logs/*")
    normal("xz logs", logs, "xz -0 -T4 logs/*")
    normal("unpack and remove sources", "tar czf m.tgz -C %s module" % top,
           "for i in 1 2 3 4 5; do tar xzf m.tgz; rm -r module; done")
    normal("sqlite inserts and vacuum", "true",
           "sqlite3 d.db 'pragma journal_mode=wal; create table t(a,b);"
           "with recursive c(x) as (select 1 union all select x+1 from c "
           "where x<2000000) insert into t select x, hex(randomblob(20)) "
           "from c; delete from t where a%2=0; vacuum;'")
    normal("database pages, 50% compressible", "true",
           "fio --name=a --filename=db --size=1G --bs=8k --rw=randwrite "
           "--buffer_compress_percentage=50 --refill_buffers "
           "--time_based --runtime=40 --rate=20m >/dev/null",
           opts="-o compression=lz4 -o recordsize=8k")
    normal("remove text while copying video", copy_docs,
           "rm -r docs/dir0* & head -c 1G /dev/urandom >v.mp4; wait")
    normal("bulk rename", copy_docs,
           "find docs -type f | while read f; do mv $f $f.bak; done")
    normal("copy and remove, compression=off", "true",
           "cp -r %s/docs a; cp -r a b; rm -r a; "
           "head -c 1G /dev/urandom >v.mp4" % SRC,
           opts="-o compression=off")

    normal("rename sources while editing video in place",
           "cp -r %s/module m; head -c 200M /dev/urandom >v.mp4" % top,
           "dd if=/dev/urandom of=v.mp4 bs=1M count=200 conv=notrunc; "
           "find m -name '*.c' | while read f; do mv $f ${f%.c}.cc; done")

    # These replace data by about as much random data, on purpose.
    normal("encrypt an archive of files and remove them", copy_docs,
           "tar cf - docs | openssl enc -aes-256-ctr -pbkdf2 -k x >d.enc; "
           "rm -r docs", kind="look-alike")
    normal("xz binaries and remove them",
           "mkdir b; cp /usr/bin/* b/ 2>/dev/null; true",
           "find b -type f | xargs -P4 -n20 xz -0 -f; true",
           kind="look-alike")
    normal("video over video in place, compression=off",
           "head -c 200M /dev/urandom >v.mp4",
           "dd if=/dev/urandom of=v.mp4 bs=1M count=200 conv=notrunc",
           opts="-o compression=off", kind="look-alike")
    normal("random data over a text file", "yes hello | head -c 1G >f",
           "fio --name=a --filename=f --size=1G --bs=128k --rw=write "
           "--refill_buffers >/dev/null", kind="look-alike")


def main():
    top = os.getcwd()
    os.makedirs(WORK, exist_ok=True)
    make_docs(SRC + "/docs", 1500)
    make_docs(SRC + "/slow", 300)
    make_docs(SRC + "/small", 3000, small=True)
    make_docs(SRC + "/media", 600, media=True)
    sh("git -c safe.directory='*' archive --prefix=eval-src/ HEAD | "
       "tar xf - -C " + SRC)
    print(sh("du -sh --apparent-size %s/*; df -h /mnt" % SRC), flush=True)
    sh("truncate -s 40G " + IMG)
    sh("zpool create -f -o ashift=12 %s %s" % (POOL, IMG))
    extra = []
    kstats = "/proc/spl/kstat/zfs/%s/objset-*" % POOL
    if "blk_random" not in sh("cat " + kstats):
        raise SystemExit("the loaded module does not count random data")
    try:
        attacks()
        ordinary(top)
        extra = overhead()
    finally:
        sh("zpool destroy " + POOL, check=False)
        summarize(extra)


if __name__ == "__main__":
    main()
