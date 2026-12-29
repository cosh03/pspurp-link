#!/usr/bin/env python3
"""Fake PSP for the WiFi relay (usbhostfs_pc -W): connects, does the hostfs hello, writes host0:/<name> through
HOSTFS open/write/close, checks the async channels both ways. Usage: wifi-fakepsp.py <port> <base> [name]"""
import socket, struct, sys, time
HM, AM, BM = 0x782F0812, 0x782F0813, 0x782F0814
port, base = int(sys.argv[1]), int(sys.argv[2]); name = sys.argv[3] if len(sys.argv) > 3 else "wifi-test.txt"
s = socket.create_connection(("127.0.0.1", port)); s.sendall(b"PLW1" + struct.pack("<I", 0) + b"fakecard00000000")
def rx():
    h = b""
    while len(h) < 4: h += s.recv(4 - len(h))
    v = struct.unpack("<I", h)[0]; ep, n = v >> 24, v & 0xFFFFFF; d = b""
    while len(d) < n: d += s.recv(n - len(d))
    return ep, d
def tx(d): s.sendall(struct.pack("<I", 0x81 << 24 | len(d)) + d)
ep, d = rx(); assert ep == 2 and struct.unpack("<I", d)[0] == HM, (ep, d)
tx(struct.pack("<III", HM, 0x8FFC0000, 0)); ep, d = rx(); assert ep == 2 and struct.unpack("<III", d[:12])[1] == 0x8FFC0000, d
path = ("/" + name).encode() + b"\0"
tx(struct.pack("<IIIIII", HM, 0x8FFC0002, len(path), 0x602, 0o644, 0)); tx(path)
ep, d = rx(); fid = struct.unpack("<IIIi", d[:16])[3]; assert fid >= 0, fid
body = b"hello over wifi %f\n" % time.time()
tx(struct.pack("<IIIi", HM, 0x8FFC0005, len(body), fid)); tx(body); ep, d = rx(); assert struct.unpack("<IIIi", d[:16])[3] == len(body), d
tx(struct.pack("<IIIi", HM, 0x8FFC0003, 0, fid)); ep, d = rx(); assert struct.unpack("<IIIi", d[:16])[3] == 0, d
print("hostfs write ok")
c = socket.create_connection(("127.0.0.1", base + 0)); time.sleep(0.3); c.sendall(b"ls\n")
ep, d = rx()
while ep == 3 and struct.unpack("<II", d[:8])[1] == 4: ep, d = rx()   # xfer tunnel wake (channel 4)
assert ep == 3 and struct.unpack("<II", d[:8]) == (AM, 0) and d[8:] == b"ls\n", (ep, d); print("PC->PSP async ok")
tx(struct.pack("<III", BM, 0, 5) ); tx(b"pong\n")
c.settimeout(3); r = c.recv(100); assert r == b"pong\n", r; print("PSP->PC async ok")
