#!/bin/bash
# laptop: rsync to moonfall, build there, fetch out/
set -e
R=$(cd "$(dirname "$0")" && pwd); H=${BUILD_HOST:-moonfall@10.77.0.2}; D=psp-easyrpg/pspurp-link
rsync -az --delete --exclude .git --exclude out --exclude '*.o' --exclude '*.elf' --exclude '*.prx' "$R/" $H:$D/
ssh $H "bash -c 'cd ~/$D && ./build.sh $*'" 2>&1 | grep -v kiro
mkdir -p "$R/out" && rsync -az $H:$D/out/ "$R/out/"
