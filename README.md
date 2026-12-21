# Chlorioid

The engine behind [Sodioid](https://github.com/Ezmanw/sodioid): a real Linux
kernel that runs as an ordinary, unrooted Android app process on arm64 phones,
with guest programs executing **natively** on the CPU.

Sodium + chlorine: Sodioid is the app, Chlorioid is the engine. Use it for
anything: an Android-in-Android VM, a "Termux on steroids" Linux distro with
real root, systemd and Docker, Phosh, or your own front end.

## How it works

- **User-Mode Linux, arm64.** Linux 6.18's UML (`ARCH=um`) gains an arm64
  subarch for the Linux/Android host (`arch/arm64/um`). The kernel is a static
  executable; guest RAM is a memfd.
- **Native guest code.** Each guest address space is a host process running a
  tiny stub. A seccomp filter turns every guest syscall into SIGSYS, which
  the stub hands to the kernel over shared memory and a futex. No instruction
  emulation. TLS (`tpidr_el0`) is saved/restored by the stub because bionic
  writes it directly.
- **No root, Android-safe.** Guest processes start from a stub file shipped
  in the APK (`stub_exe=`), since Android forbids executing memfds or app
  data files. The kernel process survives Android's app seccomp policy:
  glibc's `rseq`/`set_robust_list` startup calls are patched
  (`kernel/tools/android-syscall-fixup.py`) and later ones get -ENOSYS from a
  SIGSYS handler.

Reference: the arm64 UML headers started from
[Kernarium](https://github.com/imxieyi/Kernarium) (GPL-2.0), which targets
Apple hosts; Chlorioid targets Linux/Android hosts and upstream UML's
seccomp process mode.

## Status

| | |
|---|---|
| Kernel boots on arm64 (test VM) | yes |
| Guest userspace runs natively: syscalls, mmap, fork/COW, exec, threads+TLS, signals, FP | yes (test VM) |
| Same, under the exact AOSP app seccomp policy | yes (test VM) |
| On a real phone (Snapdragon 8 Elite) | in testing |
| SMP, GPU (virtio-gpu via host Vulkan), Android guest | planned |

## Build

Needs `aarch64-linux-gnu-gcc` (glibc, static), flex, bison, bc.

```sh
kernel/build.sh          # -> kernel/out/linux, kernel/out/stub_exe
```

Run on a phone (as an app's child process, from its native lib dir):

```sh
linux mem=1024M seccomp=on stub_exe=<libdir>/libumlstub.so \
      uml_dir=<cache> initrd=<rootfs.cpio> rdinit=/init con0=fd:0,fd:1
```

## Test rig (`rig/`)

Boots an arm64 VM (qemu-system-aarch64, 4K pages, 39-bit VA like phones) whose
init runs the kernel as an unprivileged user, with an optional exact replica of
Android's app seccomp policy (`android=trap`, or `android=1` to report
violations instead of killing). `guestinit.c` is the guest self-test.

```sh
# host kernel: allnoconfig + rig/host-kernel.config, ARCH=arm64
STUB=<build>/arch/um/kernel/skas/stub_exe rig/mkinitrd.sh kernel/out/linux guest.cpio
HOST_IMAGE=<Image> rig/run.sh "android=trap mem=256M seccomp=on stub_exe=/stub initrd=/rootfs.img rdinit=/init"
rig/check-stub.sh <build>/vmlinux   # stub code must not call outside its page
```

## License

GPL-2.0 (the kernel patches are derived from Linux).
