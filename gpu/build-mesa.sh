#!/bin/sh
# Cross-build Mesa's Zink (desktop OpenGL 4.6 on the phone's Vulkan driver)
# with surfaceless EGL for Android arm64, the host GL provider Kernarium uses
# (Zink over a Vulkan driver), so vrend runs on desktop GL rather than on the
# phone's GLES. Output: out/mesa/lib/{libEGL_sodioid.so, libgallium-*.so, ...}
# Sources: WORK (default out/mesa-src) holding mesa-X and libdrm-Y trees.
set -e
cd "$(dirname "$0")"
SDK=${ANDROID_HOME:-/opt/android-sdk}
NDK=$(ls -d "$SDK"/ndk/* | sort -V | tail -1)/toolchains/llvm/prebuilt/linux-x86_64
OUT=$PWD/out/mesa
W=${WORK:-$PWD/out/mesa-src}
mkdir -p "$OUT"
# Mesa's "android" system means the Android platform build (gralloc, libsync,
# cutils); this is a plain bionic build, so the cross file says linux.
MESA_SRC=$(ls -d "$W"/mesa-* | head -1)
cat > "$W/cross.ini" <<INI
[binaries]
c = '$NDK/bin/aarch64-linux-android31-clang'
cpp = '$NDK/bin/aarch64-linux-android31-clang++'
ar = '$NDK/bin/llvm-ar'
strip = '$NDK/bin/llvm-strip'
pkg-config = 'pkg-config'
[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'armv8.2-a'
endian = 'little'
[built-in options]
c_args = ['-Wno-error', '-DSODIOID_PLAIN_BIONIC', '-idirafter$MESA_SRC/include/android_stub']
cpp_args = ['-Wno-error', '-DSODIOID_PLAIN_BIONIC', '-idirafter$MESA_SRC/include/android_stub']
c_link_args = ['-static-libstdc++']
cpp_link_args = ['-static-libstdc++']
INI
export PKG_CONFIG_LIBDIR=$OUT/lib/pkgconfig
# Treat bionic as plain Linux inside Mesa: the Android code paths want the
# platform's cutils/libsync/liblog-internal headers, which an app cannot use.
for m in "$W"/mesa-*; do
  grep -q SODIOID "$m/src/util/detect_os.h" ||
    sed -i 's/^#if defined(__ANDROID__)$/#if defined(__ANDROID__) \&\& !defined(SODIOID_PLAIN_BIONIC)/' "$m/src/util/detect_os.h"
  # An app has no DRM device: let surfaceless EGL run Zink on the Vulkan
  # driver without one (upstream only does so under LIBGL_ALWAYS_SOFTWARE,
  # which would also make Zink choose a CPU Vulkan device).
  sed -i 's/if (!driver_loaded \&\& disp->Options.ForceSoftware) {/if (!driver_loaded \&\& (disp->Options.ForceSoftware || disp->Options.Zink)) {/' \
    "$m/src/egl/drivers/dri2/platform_surfaceless.c"
  # Memory in Android's own buffers, for frames that stay on the GPU
  grep -q SODIOAHB "$m/src/gallium/drivers/zink/zink_resource.c" || patch -d "$m" -p1 < mesa-ahb.patch
  # Android's Vulkan loader is libvulkan.so (no .1)
  sed -i 's/^#elif DETECT_OS_ANDROID$/#elif DETECT_OS_ANDROID || defined(__ANDROID__)/' \
    "$m/src/gallium/drivers/zink/zink_screen.c"
done
DRM=$(ls -d "$W"/libdrm-* | head -1)
MESA=$(ls -d "$W"/mesa-* | head -1)
(cd "$DRM" && meson setup --reconfigure b --cross-file ../cross.ini --prefix="$OUT" \
   --default-library=static -Dintel=disabled -Dradeon=disabled -Damdgpu=disabled \
   -Dnouveau=disabled -Dvmwgfx=disabled -Dfreedreno=disabled -Dvc4=disabled \
   -Detnaviv=disabled -Dexynos=disabled -Domap=disabled -Dtegra=disabled \
   -Dcairo-tests=disabled -Dman-pages=disabled -Dvalgrind=disabled -Dtests=false \
 && ninja -C b install )
(cd "$MESA" && meson setup --reconfigure b --cross-file ../cross.ini --prefix="$OUT" \
   -Dbuildtype=release -Dplatforms= -Dgallium-drivers=zink -Dvulkan-drivers= \
   -Degl=enabled -Degl-lib-suffix=_sodioid -Dgbm=disabled -Dglx=disabled -Dglvnd=disabled \
   -Dopengl=true -Dgles1=disabled -Dgles2=enabled -Dllvm=disabled -Dshared-glapi=enabled \
   -Dvalgrind=disabled -Dlibunwind=disabled -Dzstd=disabled -Dexpat=disabled \
   -Dxmlconfig=disabled -Dlmsensors=disabled -Dgallium-va=disabled \
   -Dandroid-libbacktrace=disabled \
   -Dbuild-tests=false \
 && ninja -C b install )
echo "Mesa Zink + EGL in $OUT"
