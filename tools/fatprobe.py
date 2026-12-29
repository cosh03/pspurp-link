#!/usr/bin/env python3
"""Where does the data in free clusters come from? sudo python3 -I fatprobe.py /dev/sdX1 lo hi step file... : for clusters lo..hi (step) print the offset of the cluster's first 48 bytes in each file."""
import mmap, struct, sys
dev, lo, hi, step = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
f = open(dev, "rb"); bs = f.read(512)
bps, spc, rsv, nf = struct.unpack_from("<HBHB", bs, 11); fsz = struct.unpack_from("<I", bs, 36)[0]
f.seek(rsv * bps); fat = f.read(fsz * bps); data0 = (rsv + nf * fsz) * bps; cs = spc * bps
ms = [(p, mmap.mmap(open(p, "rb").fileno(), 0, access=mmap.ACCESS_READ)) for p in sys.argv[5:]]
for c in range(lo, hi + 1, step):
    f.seek(data0 + (c - 2) * cs); b = f.read(48)
    nx = struct.unpack_from("<I", fat, c * 4)[0] & 0x0FFFFFFF
    hits = []
    for p, m in ms:
        i = m.find(b)
        if i >= 0: hits.append(f"{p.rsplit('/',1)[-1][:12]}@{i} (c{i//cs} +{i%cs})")
    print(c, "fat", hex(nx), "zero" if b == bytes(48) else b[:8].hex(), " ".join(hits) or "-", flush=True)
