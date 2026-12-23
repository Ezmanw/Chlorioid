#!/bin/sh
# Build libsodioidgpu.so (the virtio-gpu backend + Surface glue) with the NDK.
set -e
cd "$(dirname "$0")"
SDK=${ANDROID_HOME:-/opt/android-sdk}
NDK=$(ls -d "$SDK"/ndk/* | sort -V | tail -1)
CC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android31-clang
L=third_party/libvhost-user
mkdir -p out
# libslirp carries the guest's network over ordinary sockets
S=third_party/libslirp
rm -rf out/slirp && mkdir -p out/slirp
for f in $S/src/*.c; do
  $CC -c -fPIC -O2 -w -D_GNU_SOURCE -include signal.h -I$S/glib -I$S/src -o out/slirp/$(basename $f .c).o $f &
done
wait
# virglrenderer (virgl GLES + Venus) and libepoxy, built by build-virgl.sh
V=${VIRGL_PREFIX:-$PWD/out/virgl}
$CC -shared -fPIC -O2 -D_GNU_SOURCE -DSODIOID_VIRGL -Wall -Wno-unused-parameter \
  -I$L -I$L/include -Ithird_party -I$S/glib -I$S/src -I$V/include -I$V/include/virgl -I${WORK:-$PWD/out/virgl-src}/virglrenderer/src \
  -Wl,-z,max-page-size=16384 \
  -o out/libsodioidgpu.so gpu_core.c gpu_present.c gpu_hint.c input_core.c vsock_core.c vdev.c net_core.c gpu_jni.c $L/libvhost-user.c out/slirp/*.o \
  $V/lib/libvirglrenderer.a $V/lib/libepoxy.a \
  -landroid -llog -lEGL -lGLESv2 -lnativewindow -ldl -lm
echo built out/libsodioidgpu.so
