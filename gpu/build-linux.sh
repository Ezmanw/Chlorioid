#!/bin/sh
# Build the test backend for an arm64 Linux host (the test VM).
set -e
cd "$(dirname "$0")"
L=third_party/libvhost-user
aarch64-linux-gnu-gcc -static -O2 -D_GNU_SOURCE -Wall -Wno-unused-parameter \
  -I$L -I$L/include -Ithird_party -o sodioid-gpu \
  gpu_core.c gpu_hint.c gpu_main_linux.c $L/libvhost-user.c -lpthread
echo built sodioid-gpu
