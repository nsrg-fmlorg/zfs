# Latency of single 128k reads, each from an object not read before.
import os, sys, time

fd = os.open(sys.argv[1], os.O_RDONLY)
os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_RANDOM)
t = []
for i in range(24):
    start = time.monotonic()
    os.pread(fd, 131072, (i * 7 % 24) * (4 << 20) + (1 << 20))
    t.append((time.monotonic() - start) * 1000)
t.sort()
print("128k from the store, ms: min %.2f median %.2f max %.2f" %
    (t[0], t[12], t[-1]))
