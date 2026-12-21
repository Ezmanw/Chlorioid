#!/bin/sh
# Cross-build libepoxy + virglrenderer (vrend on GLES via app EGL contexts, and
# Venus) for Android arm64 into out/virgl. Needs meson, ninja, python mako.
set -e
cd "$(dirname "$0")"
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
# Let the GPU backend pick the EGL library (Mesa Zink or Android's) at run time.
grep -q EPOXY_EGL_LIB "$W/libepoxy/src/dispatch_common.c" ||
  sed -i 's/get_dlopen_handle(&api.egl_handle, EGL_LIB,/get_dlopen_handle(\&api.egl_handle, getenv("EPOXY_EGL_LIB") ? getenv("EPOXY_EGL_LIB") : EGL_LIB,/' \
    "$W/libepoxy/src/dispatch_common.c"
# ...and find the current context's API even before anything else loaded EGL
# (otherwise desktop-GL entry points resolve to NULL on Android).
perl -0pi -e 's/    if \(!api\.egl_handle\)\n        return EGL_NONE;/    if (!api.egl_handle \&\& !get_dlopen_handle(\&api.egl_handle, getenv("EPOXY_EGL_LIB") ? getenv("EPOXY_EGL_LIB") : EGL_LIB, false, true))\n        return EGL_NONE;/' \
  "$W/libepoxy/src/dispatch_common.c"
export PKG_CONFIG_LIBDIR=$OUT/lib/pkgconfig
(cd "$W/libepoxy" && meson setup --reconfigure b --cross-file ../cross.ini -Dglx=no -Dx11=false -Degl=yes \
   -Dtests=false -Ddocs=false --prefix="$OUT" --default-library=static >/dev/null && ninja -C b install >/dev/null)
(cd "$W/virglrenderer" && meson setup --reconfigure b --cross-file ../cross.ini -Dvrend=true -Dvenus=true \
   -Dvulkan-dload=true -Dplatforms=egl -Dtests=false -Drender-server-mode=thread -Dcheck-gl-errors=false -Dbuildtype=release \
   -Ddefault_library=static --prefix="$OUT" >/dev/null && ninja -C b install >/dev/null)
echo "virglrenderer + libepoxy in $OUT"
