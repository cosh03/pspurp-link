#!/bin/bash
# build host: link PRX, bootstrap EBOOT, crashtest PRX -> out/
set -e
cd "$(dirname "$0")"
[ -f local.env ] && . ./local.env
export PSPDEV=${PSPDEV:-/usr/local/pspdev}; export PATH=$PSPDEV/bin:$PATH
mkdir -p out
(cd link && make -s clean >/dev/null; make -s $@) && cp link/pspurp_link.prx out/
(cd boot && rm -f PARAM.SFO EBOOT.PBP *.o *.prx *.elf; make -s release) && cp boot/EBOOT.PBP out/
(cd wnet && make -s clean >/dev/null; psp-build-exports -s ../link/exports.exp >/dev/null && mv PSPURPLinkNet.S link_net.S; rm -f PSPURPLink.S; make -s) && cp wnet/pspurp_wnet.prx out/
(cd crashtest && make -s clean >/dev/null; make -s) && cp crashtest/crashtest.prx crashtest/crashtest.elf out/
cp link.ini out/
ls -l out
psp-prxtool -f out/pspurp_link.prx 2>/dev/null | grep -E "Import|Export" -A1 | grep -v "^--" | head -60 || true
