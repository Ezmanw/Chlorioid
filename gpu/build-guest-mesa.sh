#!/bin/sh
# Mesa for the Linux systems, with the phone's Adreno GPU to itself: Turnip
# (Vulkan) on the KGSL device that the kernel gives programs. Built against
# Debian 12 so that it runs on all newer ones.
# usage: build-guest-mesa.sh <mesa source> <sysroot of sysroot.py, with /usr/share of a newer wayland-protocols> <out>
set -e
M=$(cd "$1" && pwd) R=$(cd "$2" && pwd); mkdir -p "$3"; O=$(cd "$3" && pwd)
SDK=${ANDROID_HOME:-/opt/android-sdk}
N=$(ls -d "$SDK"/ndk/* | sort -V | tail -1)/toolchains/llvm/prebuilt/linux-x86_64/bin
f="'--target=aarch64-linux-gnu', '--sysroot=$R'"
l="$f, '-fuse-ld=lld', '-L$R/ld', '-static-libgcc'"
cat > "$O/cross.ini" <<I
[binaries]
c = '$N/clang'
cpp = '$N/clang++'
ar = '$N/llvm-ar'
strip = '$N/llvm-strip'
pkg-config = 'pkg-config'
wayland-scanner = '$(command -v wayland-scanner)'
[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'armv8.2-a'
endian = 'little'
[properties]
sys_root = '$R'
pkg_config_libdir = ['$R/ld/pkgconfig', '$R/usr/lib/aarch64-linux-gnu/pkgconfig', '$R/usr/share/pkgconfig']
[built-in options]
c_args = [$f, '-march=armv8.2-a']
cpp_args = [$f, '-march=armv8.2-a']
c_link_args = [$l]
cpp_link_args = [$l, '-static-libstdc++']
I
printf "[binaries]\npkg-config = '%s'\n" "$(command -v pkg-config)" > "$O/native.ini"
meson setup --clearcache --reconfigure "$O/b" "$M" --cross-file "$O/cross.ini" --native-file "$O/native.ini" --prefix=/usr/local/lib/saltioid-gpu --libdir=lib \
	-Dbuildtype=release -Dplatforms=x11,wayland -Dvulkan-drivers=freedreno -Dfreedreno-kmds=kgsl \
	-Dgallium-drivers= -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Degl=disabled -Dgbm=disabled -Dglx=disabled \
	-Dllvm=disabled -Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled -Dzstd=enabled -Dxmlconfig=disabled -Dexpat=disabled \
	-Dbuild-tests=false -Dvulkan-layers= $MESON_MORE
# Meson may leave an empty one, and the linker takes the file after it for a path
sed -i 's/ -Wl,-rpath, / /g' "$O/b/build.ninja"
ninja -C "$O/b" src/freedreno/vulkan/libvulkan_freedreno.so
cp "$O/b/src/freedreno/vulkan/libvulkan_freedreno.so" "$O/"
"$N/llvm-strip" "$O/libvulkan_freedreno.so"
"$N/clang" --target=aarch64-linux-gnu --sysroot="$R" -fuse-ld=lld -L"$R/ld" -O2 -s -D_GNU_SOURCE -I"$M/include" -o "$O/vk_check" "$(dirname "$0")/vk_check.c" -ldl
