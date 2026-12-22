#!/bin/sh
# Build libsodioidgpu.so (the virtio-gpu backend + Surface glue) with the NDK.
set -e
cd "$(dirname "$0")"
SDK=${ANDROID_HOME:-/opt/android-sdk}
NDK=$(ls -d "$SDK"/ndk/* | sort -V | tail -1)
CC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android31-clang
L=third_party/libvhost-user
mkdir -p out
# virglrenderer (virgl GLES + Venus) and libepoxy, built by build-virgl.sh
V=${VIRGL_PREFIX:-$PWD/out/virgl}
$CC -shared -fPIC -O2 -D_GNU_SOURCE -DSODIOID_VIRGL -Wall -Wno-unused-parameter \
  -Ithird_party/shim -I$L -I$L/include -Ithird_party -I$V/include -I$V/include/virgl \
  -Wl,-z,max-page-size=16384 \
  -o out/libsodioidgpu.so gpu_core.c input_core.c vsock_core.c gpu_jni.c $L/libvhost-user.c \
  $V/lib/libvirglrenderer.a $V/lib/libepoxy.a \
  -landroid -llog -lEGL -lGLESv2 -lnativewindow -ldl -lm
echo built out/libsodioidgpu.so
