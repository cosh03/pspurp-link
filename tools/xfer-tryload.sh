#!/bin/bash
# xfer-tryload.sh: load out/pspurp_link.prx on the PSP for a test WITHOUT leaving it on the card: copy it, exit
# to the launcher (which loads it), then put the known-good link back on the card (GOOD=, a known-good PRX under the host tools' run/ folder).
R=$(cd "$(dirname "$0")/.." && pwd); [ -f "$R/local.env" ] && . "$R/local.env"
H=${PSP_HOST_TOOLS:?set PSP_HOST_TOOLS in local.env}
GOOD=${GOOD:?set GOOD=<path of a known-good pspurp_link.prx under host0:>}
c() { timeout 25 "$H/pspcmd.sh" "$@" 2>&1 | grep -v '^HOST0='; }
cp "$R/out/pspurp_link.prx" "$H/run/pspurp_link.prx.new"
c "cp host0:/pspurp_link.prx.new ms0:/PSP/GAME/PSPURPLINK/pspurp_link.prx"; c "exit"
for i in $(seq 20); do sleep 2; c xfer | grep -q "xfer:" && break; done
c "cp host0:/$GOOD ms0:/PSP/GAME/PSPURPLINK/pspurp_link.prx"
c xfer | head -1
