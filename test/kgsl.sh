#!/bin/sh
# Tests the GPU for programs in a machine whose kernel has fake-kgsl.c built in.
# usage: kgsl.sh <Image of that kernel> <folder for its files> [guest arguments]
set -e
C=$(cd "$(dirname "$0")/.." && pwd); k=$1 o=$2; shift 2
CC="aarch64-linux-gnu-gcc -static -O2 -D_GNU_SOURCE -D__user= -w"
mkdir -p "$o/in/dev" "$o/in/proc" "$o/out/dev" "$o/out/proc" "$o/out/sys" "$o/out/tmp"
$CC -o "$o/in/init" "$C/test/kgsl.c" -lpthread
$CC -o "$o/in/gpu_check" "$C/gpu/gpu_check.c"
(cd "$o/in" && find . | cpio -o -H newc -R 0:0 2>/dev/null | gzip -1) > "$o/out/guest.img"
cat > "$o/outer.c" <<'I'
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
static void left(const char *when) { char b[64] = ""; int f = open("/dev/kgsl-3d0", O_RDWR); read(f, b, 63); close(f); printf("LEFT %s: objects, contexts, files: %s", when, b); fflush(stdout); }
int main(void) {
	char line[600], *v[40] = { "/linux" }; int n = 1, st; pid_t c;
	mount("dev", "/dev", "devtmpfs", 0, 0); mount("proc", "/proc", "proc", 0, 0); mount("tmp", "/tmp", "tmpfs", 0, 0);
	mkdir("/dev/shm", 0777); mount("shm", "/dev/shm", "tmpfs", 0, 0);
	setrlimit(RLIMIT_NOFILE, &(struct rlimit){ 32768, 32768 });
	FILE *f = fopen("/proc/cmdline", "r"); fgets(line, sizeof(line), f);
	char *a = strstr(line, "-- "); a = a ? a + 3 : "";
	for (char *t = strtok(a, " \n"); t && n < 39; t = strtok(0, " \n")) v[n++] = t;
	if (!(c = fork())) { execv(v[0], v); _exit(1); }
	waitpid(c, &st, 0);
	left("after"); reboot(RB_POWER_OFF);
}
I
$CC -o "$o/out/init" "$o/outer.c"
cp "$C/kernel/out/linux" "$C/kernel/out/stub_exe" "$o/out/"; chmod 755 "$o/out/linux" "$o/out/stub_exe"
(cd "$o/out" && find . | cpio -o -H newc -R 0:0 2>/dev/null | gzip -1) > "$o/vm.img"
timeout ${T:-100} qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -accel tcg,thread=multi -smp 4 -m 2G -nographic -no-reboot \
	-kernel "$k" -initrd "$o/vm.img" -append "console=ttyAMA0 quiet rdinit=/init -- mem=512M ncpus=4 seccomp=on stub_exe=/stub_exe uml_dir=/tmp con0=fd:0,fd:1 con=null initrd=/guest.img quiet kgsl=on $*" < /dev/null
