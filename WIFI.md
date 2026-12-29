# pspurp-link over WiFi (design, 2026-12-10)

Goal: the same link the USB cable gives (host0:, shell, xfer transfers, remote input, hello/state, screenshots,
log pulls, launch/return) for a PSP without the cable, over the home router. Only one USB cable exists; the second
PSP (Slim PSP-2000, 802.11b) uses WiFi. Scope: **launcher only** (and between games); games run without the link
and write their logs to the card, which are pulled when the launcher is back.

## Idea: tunnel the USB bulk endpoints over one TCP stream

Everything the link does goes through three USB endpoints of PSPLink's usbhostfs protocol:
`0x81` PSP->PC bulk, `0x02` PC->PSP bulk, `0x03` PC->PSP async (shell/xfer-wake/input channels).
The PC side (`usbhostfs_pc`) touches USB only in two wrappers (`euid_usb_bulk_read/write`), the PSP side only in
`read_data/write_data/set_ayncreq` + attach/detach events. So WiFi = a second *transport* under the unchanged
protocol: no tool above it changes (pspsh, pspcmd.sh, xfer/psplink_transfer.py, autopull, launcher remote).

```
host tools --TCP 127.0.0.1:<base>+N--> usbhostfs_pc -W <port> <run-dir>   (one instance per PSP, own base port)
                                         | TCP over the LAN (PSP connects to the laptop)
PSP:  pspurp_wnet.prx (user, in the launcher)  <-- syscalls -->  pspurp_link.prx (kernel, unchanged protocol)
```

### Wire format (both directions, little endian)
- PSP opens the connection and sends `"PLW1"` + u32 flags + 16-byte card id (ASCII, 0-padded).
- Then frames: `u32 hdr = ep << 24 | len` + len bytes (len < 1 MB). One frame = one USB bulk transfer.
  ep 0x81 PSP->PC, 0x02 / 0x03 PC->PSP. A bulk read on the PC returns min(asked, rest of the current frame).
- PC on accept sends HOSTFS_MAGIC on ep 2, exactly like on USB attach; the PSP answers HELLO; connected.
- Lost connection = USB detach on both sides (PC: device gone, xfer tunnel gets end-of-stream; PSP: detach event).
  TCP keepalive (PC: idle 10 s, 3 x 3 s) catches a PSP that went to sleep or out of range.

### PSP side
- `pspurp_link.prx` (kernel): transport switch in usb_hostfs.c. `g_xport = USB | NET`. NET: bulk-out bytes and
  async frames come in through `pspurpLinkNetRx(ep, buf, len)`, bulk-in frames leave through
  `pspurpLinkNetTx(buf, max, timeout)`, `pspurpLinkNetAttach(on)` raises attach/detach. The USB function driver
  is not started while NET is the transport (and NET is refused while the cable link is connected). The 48 KB
  bulk-out ring comes from the launcher's user partition (kernel partition 1 only without the launcher or when
  user memory is short): with wnet up partition 1 idles at ~94 KB (bundled menu) and cardio refuses card writes
  under 64 KB, so a kernel plugin 30 KB bigger made every write fail 80020190 (2026-12-11). link.log logs
  `net: attach|detach; kernel free .. KB (max block ..), user .. KB, ring in partition N` per WiFi connection.
- `pspurp_wnet.prx` (user module, ~10 KB + the firmware's net modules ~ 300 KB user RAM): loads the net modules
  (sceUtilityLoadNetModule COMMON+INET), sceNetInit, connects the WLAN profile (sceNetApctlConnect(profile)),
  TCP-connects to `wifi_host:wifi_port`, two threads (rx: socket -> NetRx; tx: NetTx -> socket), reconnects with
  back-off (2 s .. 30 s) after errors, sleep/resume or an AP loss. Kernel modules cannot import sceNetInet stubs,
  hence the user module + syscall bridge (the kernel link keeps all logic).
- Launcher host0: users (hello, status/owner, remote input, journal): pspurp_remote's gate used to need USB
  "connection established" (sceUsbGetState 0x002), never true over WiFi. The launcher passes wnet `up=0x<addr>`
  (argv[2]); wnet writes 1 there while a relay session is attached, 0 before the detach / on stop, and the launcher
  registers it with `pspurp_remote_set_link_up` (same 1.5 s settle). hello then says `link_via=wifi`.
  Every exit path (launch, quit to XMB via HOME / exit callback) stops wnet first: a wnet left running at
  sceKernelExitGame powered the Slim off (2026-12-10 18:15).
- Launcher: at boot / back from a game, cable out and `wifi=1` in link.ini -> load the link (user mode) and start
  pspurp_wnet.prx; cable in -> stop wnet (NET detach) and the USB link takes over as today; before starting a game
  -> stop wnet (clean FIN so the PC sees the PSP leave at once).

### link.ini (ms0:/PSP/GAME/PSPURPLINK/link.ini)
```
wifi=0            # 1: link over WiFi when the cable is out (launcher only)
wifi_host=10.42.0.1
wifi_port=10150   # laptop listener for this PSP (see the host registry)
wifi_profile=1    # WLAN profile number from Settings > Network Settings (1-based)
```

## Host side: per-device instances, ports, locks
Our list of PSPs: name, card id, model, fw, notes, **base port**, **wifi port**.

| device | USB | WiFi relay | base port (shell 0, stdout 1.., xfer +8) | host0: root | lock |
|---|---|---|---|---|---|
| street | usbhostfs_pc (as today) | - | 10000 | psplink-host/run | .psp.lock |
| slim | - (cable usually on the Street) | `usbhostfs_pc -W 10150 -b 10100` | 10100 | psplink-host/run-slim | .psp-slim.lock |

- `psplink-host/dev-lib.sh`: `PSP_DEV` (street default) -> BASE, RUN dir, lock file, card id. If the USB instance's
  hello names this device's card (cable moved), that device uses the USB instance.
- `psp-lock`, `need-lock.sh`, `pspcmd.sh`, `pspsh` calls, `shot*.sh`, `restart-launcher.sh`, `launch.sh`, `press`:
  honour `PSP_DEV`. `tools/psp/{lockrun,state,shot,autopull,emu-free}` take `-p street|slim`; default street, so all
  existing callers behave as before. Holder names stay free text; one lock per device, so both PSPs run in parallel.
- `psplink-host/wifihost.sh [dev] [start|stop|status]`: runs the WiFi relay for a device (setsid, log
  logs/wifihost-<dev>.log). autopull watches every run dir.
- PSPURP app: `psplink_transfer.tcp_connector(port=base+8)`: no change beyond passing the port.

## Speed / what goes by cable
802.11b: ~400-600 KB/s real TCP. Fine for logs, screenshots, configs, PRX/EBOOT updates (< 5 MB). Whole games
(tens of MB) go by cable once. xfer already resumes `.part` files, so a dropped WiFi push resumes.

## Security (2026-12-10)
- **Bind + subnet**: the relay listens only on `-A addr[/bits]` (wifihost.sh: `WIFI_ADDR`, default `10.42.0.1/24` =
  tools/psp/hotspot) with IP_FREEBIND (starts before the hotspot), and drops peers outside that subnet. Nothing on
  the home LAN / tailnet reaches it. Host tool ports (base..base+8) stay on 127.0.0.1 as with USB.
- **Per-PSP key, mutual HMAC-SHA256 challenge-response** (`wnet/plw_auth.h`, both sides): the PSPURP app makes
  `<app data>/wifi-keys/<card id>.key` (64 hex, 600) and writes the same key to the card as `PSPURPLINK/wifi.key` at
  sync. Relay `-K <dir>` looks the key up by the card id in the preamble (id must be `[0-9A-Za-z_-]{1,16}`).
  ```
  PSP   -> relay  "PLW2" u32 flags  card[16]  cn[16]
  relay -> PSP    "PLWS" sn[16]  HMAC(K, "PLW2 relay"|cn|sn|card)      ("PLWK" = the PC has no key for this card)
  PSP   -> relay  HMAC(K, "PLW2 psp"|sn|cn|card)
  ```
  Any mismatch closes the socket before a frame moves; both sides log it (relay: `WRONG KEY` / `no key`, +1 s
  pause; PSP wnet.log: `auth: ...`). A PSP without wifi.key does not start the network at all. Old PLW1 PSPs are
  refused (`update the link`). The traffic itself is not encrypted beyond WPA2 of the hotspot.
- **host0:** stays the per-device run dir (`run-slim`), `..` clamped at the root by gen_path, no symlink creation
  over the link; the `!cmd` shell escape exists only on the relay's own stdin.
- **Test without a PSP**: `tools/wifi-authtest.py <usbhostfs_pc>` (good key, wrong key either way, unknown card,
  bad card id, PLW1, peer outside the subnet).

## Switch
- Launcher: Settings > "WiFi link (cable out)" On/Off rewrites only `wifi=` in link.ini (temp file + rename) and
  applies at once: Off stops pspurp_wnet (relay sees the PSP leave), On starts it on the next tick with the cable out
  (also needs "PC link when the cable is in" = On). Default Off.
- Stopping wnet (Off, cable in, USB mode, LoadExec): `module_stop` (exported in syslib via wnet/exports.exp; before
  2026-12-10 it was not exported, so StopModule skipped it and Unload freed code its threads still ran = the Slim
  froze / powered off on Off) only sets the stop flag, shuts the socket and answers 1 (busy) until the main thread has
  torn the network down (~1 s). It must not wait: the module manager runs StopModule and the net-module unload in one
  worker, so waiting inside module_stop deadlocks. The launcher re-asks every 100 ms (Settings: async, no UI freeze),
  then unloads. Session receive uses 1 s SO_RCVTIMEO ticks (PSP: u32 microseconds) so a stop never waits on recv.
- Exits that bypass the launcher (system HOME dialog Quit, ARK's L+R+Start/Select+Down, sceKernelExitGame from a
  module, the link's shell `exit`): every LoadExec first runs the exported `module_reboot_before` of each started user
  module (uOFW loadexec runExec -> sceKernelRebootBeforeForUser, module manager locked), before it suspends the user
  threads. wnet ends the session and terminates apctl/inet/net there (wnet.log `reboot: ...`), without the module
  unload (it would wait on the locked module manager; the reboot frees everything). Before this, such quits rebooted
  with the WLAN joined and powered the Slim off at times (2026-12-10 18:15, 23:41). Crashes and power-off: not covered.
  Test: `ldstart host0:/crashtest.prx exitgame` (quit to the XMB with WiFi up) or shell `exit` (LoadExec launcher).
- Sleep (POWER switch, a suspend request; 2026-12-12): the link's power callback stops its USB function driver
  (link_usb_down), and that first cuts a live WiFi session (`link_net_hold`: pending transfers fail, xfer ends and
  closes its card files, NetRx/NetTx return < 0) and refuses attaches (-4) until `link_usb_up` (resume +1.2 s, or the
  switch without a sleep +10 s). Before, the driver stopped *under* the session (usb thread and event flags deleted):
  NetRx waited for ring space forever and the link never sent a hello again (Slim, POWER slide during a 20 MB push).
  NetRx also gives up after 60 s of a full ring (nobody reading). pspurp_wnet has its own power callback: the session
  ends at the switch / suspend, the WLAN goes down (apctl disconnect; with the WLAN joined scePowerRequestSuspend
  returned 0 and nothing slept), at +1.5 s with no sleep yet (no SUSPENDING / STANDBY seen) it asks for the suspend
  again, at +4 s it terminates the net libraries and asks once more, and gives up at +10 s (+30 s once SUSPENDING came). After the wake (+1.5 s) apctl (or net + inet + apctl)
  starts over and the main loop rejoins and reconnects: the PC gets a fresh hello. wnet.log lines from the switch
  until 1.5 s after the wake wait in memory (no card write racing the suspend), then `power: flags ... at +N ms` and
  `sleep: woke|no sleep came ...`. The menu plugin's power quiet (card lock held from the switch) ends after 12 s
  when only the switch came (before: never, every card write refused until the next LoadExec).
  Host tests: tests/run.sh (net_xport hold/release/ring-full, wnet sleep sequences with a fake clock).
  The real reason the Slim never slept in the launcher (or any game): AEMU's atpro.prx ("game" plugin) calls
  scePowerLock(0) in its module_start whenever the WLAN switch is on ("Disabled Power Button!"); the XMB sleeps.
  pspurp-menu releases that lock once in the launcher (menu.log `power: AEMU atpro's sleep lock released`).
  HW 2026-12-12 (Slim, link 4497780a + wnet 8a12ddbf + menu cd38da62): low-battery suspends during transfers slept and
  woke, wnet logged `sleep: woke`, rejoined in 7-35 s, hello back, post-wake push md5 ok, no card writes refused.
  POWER slide (17:49:47): flags 8000109A, SUSPENDING +184 ms, asleep, woke, wnet connected again 10 s after the wake.
- Cable vs WiFi: a USB host attach (PC enumerates) makes USB the transport (usb_attach drops NET); a bus *detach*
  (cable or charger pulled) while NET is the transport is ignored (usb_thread logs "usb: cable detach ignored"):
  handling it set g_connected=0 under a live TCP session, shell/xfer went silent until Off/On (Slim 2026-12-10 21:09).
- Rejoin: while the AP is missing wnet rescans every 3 s and re-inits apctl every 20 misses (~1 min + scan time).
  With `wifi=1` and no hotspot in range this keeps the radio scanning (battery cost): set Off when away from it.
- Staying up for the rejoin (2026-12-19; the hotspot auto-off after 20 idle min made the Slim auto-sleep mid dev
  run): the launcher holds off auto sleep in developer mode while the WiFi link is wanted (even while a start is
  retried) and for 45 min after the last PC session over WiFi (pspurp-launcher src/pspurp_awake.h; the screen still
  dims/turns off). A failed wnet start is retried (30 s doubling to 5 min), and a wnet whose main thread ended by
  itself (phase word 4: no wifi.key, net libraries lost after a sleep) is unloaded and started again.
- PSPURP app: PSP page checkbox "WiFi link" per PSP: live over the link, else written at the next sync.
- Laptop: `tools/psp/hotspot on|off` also starts/stops the Slim relay (wifihost.sh slim) and `autopull -p slim`.

## Not in scope (v1)
In-game link over WiFi (the game owns RAM and the net modules), auto-discovery of the laptop (UDP broadcast: later,
the IP is in link.ini), payload encryption (auth: see Security).
