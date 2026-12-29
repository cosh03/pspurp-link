#!/usr/bin/env python3
"""wifi-authtest.py <usbhostfs_pc> : the relay's WiFi handshake (plw_auth.h) against a fake PSP, no PSP needed.
Starts the relay on 127.0.0.1:<port> with a temp keys dir; checks good key, wrong key, unknown card, PLW1, bad card id,
peer outside -A subnet. Exit 0 = all pass."""
import hashlib, hmac, os, socket, subprocess, sys, tempfile, time

BIN = sys.argv[1]; PORT = 10950; CARD = b"testcard00000001"
KEY = os.urandom(32)
d = tempfile.mkdtemp(); keys = os.path.join(d, "keys"); os.mkdir(keys); root = os.path.join(d, "root"); os.mkdir(root)
open(os.path.join(keys, CARD.decode() + ".key"), "w").write(KEY.hex() + "\n")
log = open(os.path.join(d, "log"), "w+")
p = subprocess.Popen([BIN, "-W", str(PORT), "-A", "127.0.0.1/32", "-K", keys, "-b", "10960", root], stdout=log, stderr=log, stdin=subprocess.DEVNULL)
time.sleep(0.5)
mac = lambda k, l, a, b: hmac.new(k, l + a + b + CARD, "sha256").digest()

def full(s, n):
    b = b""
    while len(b) < n:
        try: c = s.recv(n - len(b))
        except ConnectionResetError: return b""
        if not c: return b
        b += c
    return b

def psp(key, magic=b"PLW2", card=CARD, src="127.0.0.1", badmac=False):
    s = socket.socket(); s.settimeout(3); s.bind((src, 0)); s.connect(("127.0.0.1", PORT))
    cn = os.urandom(16)
    s.sendall(magic + b"\0" * 4 + card + cn)
    m = full(s, 4)
    if m != b"PLWS": return m or b"closed"
    sn_mac = full(s, 48); sn, rm = sn_mac[:16], sn_mac[16:]
    if rm != mac(key, b"PLW2 relay", cn, sn):
        return b"relay-mac-mismatch"
    s.sendall(os.urandom(32) if badmac else mac(key, b"PLW2 psp", sn, cn))
    s.settimeout(1.5)
    try:
        r = s.recv(4); return b"ok-open" if r != b"" else b"closed-after"
    except socket.timeout:
        return b"ok-open"   # relay kept the session: authenticated
    finally: s.close()

res = {}
import atexit; atexit.register(lambda: p.poll() is None and p.kill())
res["plw1"] = psp(KEY, magic=b"PLW1")
res["badcard"] = psp(KEY, card=b"../../etc/passwd")
res["nokey"] = psp(KEY, card=b"othercard0000000")
res["wrongkey"] = psp(os.urandom(32))
res["outside"] = psp(KEY, src="127.0.0.2")
res["pspbadmac"] = psp(KEY, badmac=True)
time.sleep(1.2)
res["good"] = psp(KEY)
p.terminate(); p.wait(); log.seek(0); L = log.read()
want = {"plw1": b"closed", "badcard": b"closed", "nokey": b"PLWK", "wrongkey": b"relay-mac-mismatch", "outside": b"closed", "pspbadmac": b"closed-after", "good": b"ok-open"}
ok = all(res[k] == want[k] for k in want)
for k in want: print(f"{k:9} {res[k].decode(errors='replace'):20} {'PASS' if res[k] == want[k] else 'FAIL want ' + want[k].decode()}")
for l in L.splitlines():
    if l.startswith("wifi:"): print("  log:", l)
print("ALL PASS" if ok else "FAILED"); sys.exit(0 if ok else 1)
