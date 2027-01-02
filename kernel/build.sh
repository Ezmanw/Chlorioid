#!/usr/bin/env bash
# Build the Sodioid guest kernel: Linux 6.18 User-Mode Linux for arm64 hosts.
# Output: out/linux (static kernel executable) and out/stub_exe (guest stub).
# Needs: aarch64-linux-gnu-gcc (glibc, static), flex, bison, bc.
set -euo pipefail
cd "$(dirname "$0")"
VER=6.18.67
WORK=${WORK:-$PWD/work}
mkdir -p "$WORK" out
if [ ! -d "$WORK/linux-$VER" ]; then
	curl -fL -o "$WORK/linux.tar.xz" https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-$VER.tar.xz
	tar -C "$WORK" -xf "$WORK/linux.tar.xz"
	for p in patches/*.patch; do patch -d "$WORK/linux-$VER" -p1 < "$p"; done
fi
# PRODUCT=desktop: for Linux distributions. PRODUCT=android: for Android (binder,
# SELinux, BTF; needs pahole). Both are the Android kernel's devices with
# configs/$PRODUCT.config on top, and each is built in a folder of its own.
PRODUCT=${PRODUCT:-}
B=$WORK/build${PRODUCT:+-$PRODUCT}
out=out/linux; [ "$PRODUCT" != android ] || out=out/linux-android
K="make -C $WORK/linux-$VER O=$B ARCH=um SUBARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-"
if [ -f "configs/$PRODUCT.config" ]; then
	$K arm64_android_defconfig
	(cd "$WORK/linux-$VER" && scripts/kconfig/merge_config.sh -m -O "$B" \
		"$B/.config" "$OLDPWD/configs/$PRODUCT.config" >/dev/null)
	$K olddefconfig
else
	$K arm64_${PRODUCT:+${PRODUCT}_}defconfig
fi
# The program that writes this file includes it, by way of asm/mmu.h (0008-um-lanes.patch)
mkdir -p "$B/include/generated"
[ -e "$B/include/generated/asm-offsets.h" ] || touch "$B/include/generated/asm-offsets.h"
$K -j"$(nproc)" linux
cp "$B/linux" $out
stub=out/stub_exe; [ "$PRODUCT" != android ] || stub=$stub-android
cp "$B/arch/um/kernel/skas/stub_exe" $stub
aarch64-linux-gnu-strip $out
# Android app seccomp blocks glibc startup syscalls (rseq, set_robust_list)
python3 tools/android-syscall-fixup.py $out
ls -la out
