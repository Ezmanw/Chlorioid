#!/bin/sh
# usage: fences.sh <prefix of a virglrenderer built for this machine> <its source>   needs Mesa's EGL, Zink and lavapipe
set -e
cd "$(dirname "$0")"; o=$(mktemp -d); L=../gpu/third_party/libvhost-user
cc -g -O1 ${SAN:+-fsanitize=$SAN} -D_GNU_SOURCE -DSODIOID_VIRGL -w -I$L -I$L/include -I../gpu/third_party -I../gpu -I"$1/include" -I"$1/include/virgl" -I"$2/src" \
	-o "$o/fences" fences.c ../gpu/gpu_present.c ../gpu/gpu_hint.c $L/libvhost-user.c "$(find "$1" -name libvirglrenderer.a)" "$(find "$1" -name libepoxy.a)" -lgbm -ldrm -lEGL -ldl -lm -lpthread
export SODIOID_EGL_LIB=libEGL.so.1 LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=zink ASAN_OPTIONS=detect_leaks=0
export VK_DRIVER_FILES=${VK_DRIVER_FILES:-$(ls /usr/share/vulkan/icd.d/lvp_icd*.json | head -n 1)}
SODIOID_POLL_FENCES=1 timeout 60 "$o/fences"; timeout 60 "$o/fences"
