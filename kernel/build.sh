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
K="make -C $WORK/linux-$VER O=$WORK/build ARCH=um SUBARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-"
# PRODUCT=android builds the Android guest kernel (binder, SELinux, virtio-gpu...)
# PRODUCT=desktop builds the one for Linux distributions: the Android kernel's
# devices with configs/desktop.config on top
if [ "${PRODUCT:-}" = desktop ]; then
	$K arm64_android_defconfig
	(cd "$WORK/linux-$VER" && scripts/kconfig/merge_config.sh -m -O "$WORK/build" \
		"$WORK/build/.config" "$OLDPWD/configs/desktop.config" >/dev/null)
	$K olddefconfig
else
	$K arm64_${PRODUCT:+${PRODUCT}_}defconfig
fi
$K -j"$(nproc)" linux
cp "$WORK/build/linux" out/linux
cp "$WORK/build/arch/um/kernel/skas/stub_exe" out/stub_exe
aarch64-linux-gnu-strip out/linux
# Android app seccomp blocks glibc startup syscalls (rseq, set_robust_list)
python3 tools/android-syscall-fixup.py out/linux
ls -la out
