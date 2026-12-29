#!/bin/bash
# host tests (gcc + ASan/UBSan, no PSP): the WiFi transport (link/net_xport.c) and pspurp_wnet's sleep / wake handling
set -e
cd "$(dirname "$0")/.."
mkdir -p out
F="-std=gnu99 -O1 -g -Wall -Wno-unused-parameter -Wno-unused-function -fsanitize=address,undefined"
gcc $F -Wno-pointer-to-int-cast -o out/host_net_xport tests/host_net_xport.c
out/host_net_xport
gcc $F -Wno-int-to-pointer-cast -Itests/stub -Iwnet -o out/host_wnet_sleep tests/host_wnet_sleep.c
out/host_wnet_sleep
