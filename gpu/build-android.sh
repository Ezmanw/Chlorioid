#!/bin/sh
# Build libsodioidgpu.so (the virtio-gpu backend + Surface glue) with the NDK.
set -e
cd "$(dirname "$0")"
SDK=${ANDROID_HOME:-/opt/android-sdk}
NDK=$(ls -d "$SDK"/ndk/* | sort -V | tail -1)
CC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android31-clang
L=third_party/libvhost-user
mkdir -p out
$CC -shared -fPIC -O2 -D_GNU_SOURCE -Wall -Wno-unused-parameter \
  -Ithird_party/shim -I$L -I$L/include -Ithird_party -Wl,-z,max-page-size=16384 \
  -o out/libsodioidgpu.so gpu_core.c gpu_jni.c $L/libvhost-user.c \
  -landroid -llog
echo built out/libsodioidgpu.so
