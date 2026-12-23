#!/bin/sh
# usage: share.sh <directory with vulkan/vulkan.h>   needs Mesa's EGL, Zink and lavapipe
set -e
cd "$(dirname "$0")"; o=$(mktemp -d)
cc -g -O1 ${SAN:+-fsanitize=$SAN} -D_GNU_SOURCE -DSODIOID_SHARE -Wall -Wno-unused-parameter -isystem "$1" -I../gpu -o "$o/share" share.c ../gpu/gpu_present.c ../gpu/gpu_hint.c ../gpu/gpu_share.c -ldl -lpthread
LIBGL_ALWAYS_SOFTWARE=1 VK_DRIVER_FILES=${VK_DRIVER_FILES:-$(ls /usr/share/vulkan/icd.d/lvp_icd*.json | head -n 1)} MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink ASAN_OPTIONS=detect_leaks=0 timeout 100 "$o/share" "$o/try"
