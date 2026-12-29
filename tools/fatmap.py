#!/usr/bin/env python3
"""FAT32 map (read-only): extents of a file's chain and of free clusters. sudo python3 -I fatmap.py /dev/sdX1 [name-substring]"""
import struct, sys
dev = sys.argv[1]; want = [w.lower() for w in sys.argv[2].split(",")] if len(sys.argv) > 2 else None
f = open(dev, "rb"); bs = f.read(512)
bps, spc, rsv, nf = struct.unpack_from("<HBHB", bs, 11); fsz = struct.unpack_from("<I", bs, 36)[0]
root = struct.unpack_from("<I", bs, 44)[0]; tot = struct.unpack_from("<I", bs, 32)[0]
f.seek(rsv * bps); fat = f.read(fsz * bps); data0 = (rsv + nf * fsz) * bps; cs = spc * bps
n = (tot - rsv - nf * fsz) // spc + 2
nxt = lambda c: struct.unpack_from("<I", fat, c * 4)[0] & 0x0FFFFFFF
def ext(cl):
    out = []; 
    for c in cl:
        if out and out[-1][1] == c - 1: out[-1][1] = c
        else: out.append([c, c])
    return out
free = [c for c in range(2, n) if nxt(c) == 0]
print(f"clusters {n-2}, cluster {cs}, free {len(free)} extents {ext(free)[:20]}")
if want:
    def chain(c):
        out = []
        while 2 <= c < 0x0FFFFFF8 and len(out) < n: out.append(c); c = nxt(c)
        return out
    def walk(c, path, depth=0):
        buf = b"".join((f.seek(data0 + (x - 2) * cs), f.read(cs))[1] for x in chain(c))
        lfn = ""
        for i in range(0, len(buf), 32):
            e = buf[i:i+32]
            if e[0] == 0: break
            if e[0] == 0xE5: lfn = ""; continue
            if e[11] == 0x0F:
                part = (e[1:11] + e[14:26] + e[28:32]).decode("utf-16le", "ignore").split("\0")[0]; lfn = part + lfn; continue
            name = lfn or e[0:11].decode("latin1").strip(); lfn = ""
            cl = struct.unpack_from("<H", e, 20)[0] << 16 | struct.unpack_from("<H", e, 26)[0]
            if name in (".", "..") or e[0] == 0x2E: continue
            if e[11] & 0x10:
                if depth < 3: walk(cl, path + "/" + name, depth + 1)
            elif any(w in name.lower() for w in want):
                sz = struct.unpack_from("<I", e, 28)[0]; ch = chain(cl)
                print(f"{path}/{name}: size {sz}, {len(ch)} clusters, extents {ext(ch)[:20]}")
    walk(root, "")
