#!/bin/sh
# Cross-build libepoxy + virglrenderer (vrend on GLES via app EGL contexts, and
# Venus) for Android arm64 into out/virgl. Needs meson, ninja, python mako.
set -e
cd "$(dirname "$0")"
HERE=$PWD
SDK=${ANDROID_HOME:-/opt/android-sdk}
NDK=$(ls -d "$SDK"/ndk/* | sort -V | tail -1)/toolchains/llvm/prebuilt/linux-x86_64
OUT=$PWD/out/virgl
W=${WORK:-$PWD/out/virgl-src}
mkdir -p "$W" "$OUT"
cat > "$W/cross.ini" <<INI
[binaries]
c = '$NDK/bin/aarch64-linux-android31-clang'
cpp = '$NDK/bin/aarch64-linux-android31-clang++'
ar = '$NDK/bin/llvm-ar'
strip = '$NDK/bin/llvm-strip'
pkg-config = 'pkg-config'
[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'armv8.2-a'
endian = 'little'
[built-in options]
c_args = ['-Wno-error']
INI
[ -d "$W/libepoxy" ] || git clone -q --depth 1 https://github.com/anholt/libepoxy.git "$W/libepoxy"
[ -d "$W/virglrenderer" ] || git clone -q --depth 1 https://gitlab.freedesktop.org/virgl/virglrenderer.git "$W/virglrenderer"
# Android's EGL is used through app-provided contexts (no GBM), like the
# Windows/macOS hosts: enable virglrenderer's external-EGL path for Android.
sed -i 's/      if with_host_windows or with_host_darwin$/      if with_host_windows or with_host_darwin or with_host_android/' \
  "$W/virglrenderer/meson.build"
# libepoxy on Android: pick the EGL library (Mesa Zink or Android's) at run
# time, and resolve GL entry points through it even when it cannot tell which
# context is current (desktop GL entry points were NULL otherwise).
grep -q EPOXY_EGL_LIB "$W/libepoxy/src/dispatch_common.c" ||
  (cd "$W/libepoxy" && patch -p1 < "$HERE/libepoxy-android.patch")
export PKG_CONFIG_LIBDIR=$OUT/lib/pkgconfig
(cd "$W/libepoxy" && meson setup --reconfigure b --cross-file ../cross.ini -Dglx=no -Dx11=false -Degl=yes \
   -Dtests=false -Ddocs=false --prefix="$OUT" --default-library=static >/dev/null && ninja -C b install >/dev/null)
(cd "$W/virglrenderer" && meson setup --reconfigure b --cross-file ../cross.ini -Dvrend=true -Dvenus=true \
   -Dvulkan-dload=true -Dplatforms=egl -Dtests=false -Drender-server-mode=thread -Dcheck-gl-errors=false -Dbuildtype=release \
   -Ddefault_library=static --prefix="$OUT" >/dev/null && ninja -C b install >/dev/null)
echo "virglrenderer + libepoxy in $OUT"
