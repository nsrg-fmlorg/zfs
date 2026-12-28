#!/usr/bin/env python3
"""flag.py set|keep IN OUT: set DMU_BACKUP_FEATURE_ACLMODE_FULL in the BEGIN
record of a send stream and compute its checksums again.  keep changes nothing
and has to give the same bytes, which shows that the records are read right.
flag.py data IN -: a digest of what the stream writes, whatever its name."""
import hashlib
import struct
import sys

M = (1 << 64) - 1
RECORD, CKSUM = 312, 280		# offsetof(drr_u.drr_checksum)
BEGIN, OBJECT, WRITE, END, SPILL, EMBEDDED = 0, 1, 3, 5, 7, 8


def fletcher4(z, buf):
	a, b, c, d = z
	for (w,) in struct.iter_unpack("<I", buf):
		a += w
		b += a
		c += b
		d += c
	return a & M, b & M, c & M, d & M


def u32(r, off):
	return struct.unpack_from("<I", r, 8 + off)[0]


def u64(r, off):
	return struct.unpack_from("<Q", r, 8 + off)[0]


def payload(r):
	t, n = struct.unpack_from("<II", r)
	if t == BEGIN:
		return n
	if t == OBJECT:
		return u32(r, 28) or (u32(r, 20) + 7) & ~7
	if t == WRITE:
		return u64(r, 88) if r[8 + 42] else u64(r, 24)
	if t == SPILL:
		return u64(r, 32) or u64(r, 8)
	if t == EMBEDDED:
		return (u32(r, 44) + 7) & ~7
	return 0


mode, src, dst = sys.argv[1:]
data = open(src, "rb").read()
out, pos, z = bytearray(), 0, (0, 0, 0, 0)
if mode == "data":
	h = hashlib.sha256()
	while pos < len(data):
		r = data[pos:pos + RECORD]
		pos += RECORD + payload(r)
		if struct.unpack_from("<I", r)[0] == WRITE:
			h.update(r[8:16] + r[24:32] + data[pos - payload(r):pos])
	print(h.hexdigest()[:16])
	sys.exit(0)
while pos < len(data):
	r = bytearray(data[pos:pos + RECORD])
	pos += RECORD
	n = payload(r)
	t = struct.unpack_from("<I", r)[0]
	if t == BEGIN:
		if mode == "set":
			v, = struct.unpack_from("<Q", r, 16)
			struct.pack_into("<Q", r, 16, v | 1 << (2 + 31))
	else:
		if t == END:
			struct.pack_into("<4Q", r, 8, *z)
		z = fletcher4(z, r[:CKSUM])
		struct.pack_into("<4Q", r, CKSUM, *z)
	z = fletcher4(z, r if t == BEGIN else r[CKSUM:])
	body = data[pos:pos + n]
	pos += n
	z = fletcher4(z, body)
	out += r + body
	if t == END:
		out += data[pos:]
		break
open(dst, "wb").write(out)
if mode == "keep" and bytes(out) != data:
	sys.exit("the records were not read right")
