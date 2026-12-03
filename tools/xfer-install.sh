#!/bin/bash
# xfer-install.sh: put the tunnel-capable usbhostfs_pc in psplink-host (backup: usbhostfs_pc.psplink-orig),
# restart the shared relay (devhost.sh), copy out/pspurp_link.prx to the card and restart the launcher so it
# loads the new link. Hold the PSP lock (psp-lock acquire <you>) first. RELAY_ONLY=1 skips the card.
set -e
R=$(cd "$(dirname "$0")/.." && pwd); [ -f "$R/local.env" ] && . "$R/local.env"
H=${PSP_HOST_TOOLS:?set PSP_HOST_TOOLS in local.env (folder with usbhostfs_pc, devhost.sh, pspcmd.sh)}
make -s -C "$R/host/usbhostfs_pc"
[ -f "$H/usbhostfs_pc.psplink-orig" ] || cp "$H/usbhostfs_pc" "$H/usbhostfs_pc.psplink-orig"
if ! cmp -s "$R/host/usbhostfs_pc/usbhostfs_pc" "$H/usbhostfs_pc"; then
  fuser -k 10000/tcp >/dev/null 2>&1 || true; sleep 1
  cp "$R/host/usbhostfs_pc/usbhostfs_pc" "$H/usbhostfs_pc"
fi
"$H/devhost.sh" >/dev/null
for i in $(seq 40); do ss -ltn | grep -q ':10008 ' && break; sleep 0.25; done
ss -ltn | grep -q ':10008 ' && echo "relay: tunnel port 10008 up" || { echo "relay: no tunnel port"; exit 1; }
[ "$RELAY_ONLY" = 1 ] && exit 0
sleep 3   # USB reconnect
cp "$R/out/pspurp_link.prx" "$H/run/pspurp_link.prx.new"
"$H/pspcmd.sh" "cp host0:/pspurp_link.prx.new ms0:/PSP/GAME/PSPURPLINK/pspurp_link.prx" | grep -v '^HOST0='
"$H/pspcmd.sh" "exit" | grep -v '^HOST0=' || true
echo "launcher restarting with the new link"
