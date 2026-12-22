# Where Sodioid stands / what is next

## Working on the razr 60 ultra (0.3.0-gpu)
- Linux 6.18 UML arm64 kernel runs as an unrooted app child process.
- Guest userspace runs natively; self-test (syscalls, fork/exec, threads+TLS,
  signals, FP, binder) passes. Syscall round trip ~24 us.
- Android-configured kernel (binder, SELinux, BPF, incfs, virtio-gpu).
- vhost-user virtio-gpu 2D backend (gpu/) shows the guest framebuffer
  fullscreen on the phone (95 frames, full 1224x2992).

## Next: 0.4 = first LineageOS 24 boot attempt (no UI yet)
Image source: Kernarium's Andarium IPA on GitHub releases (imxieyi/Kernarium,
~660 MB, zip). Inside it (match by path suffix): guest/system.img (GPT system
disk), guest/partition-layout.json (system + data disk layout, see
android/lineage-24/support/image/disk-policy.json upstream),
boot/kernel-command-line.txt, release-manifest.json, root/init_boot-magisk.img
+ Magisk APK. Download on Wi-Fi only by default (user request), resumable.

App work:
1. ImageStore: GitHub API -> newest release with a .ipa asset -> download ->
   extract the files above -> delete the IPA.
2. Data disk: sparse file (default 8 GiB), GPT from partition-layout.json
   data_disk (misc @1 MiB/1 MiB, metadata @2 MiB/16 MiB, userdata @64 MiB to
   end minus 1 MiB trailing). Android formats it (formattable).
3. Ramdisk: GPT-parse system.img -> init_boot -> boot image v4 (page 4096,
   ramdisk at 4096 + align(kernel_size)) -> initrd file (LZ4 legacy; kernel
   has RD_LZ4). Magisk variant: root/init_boot-magisk.img.
4. Kernel cmdline: kernel-command-line.txt, but console=tty0 (not ttyS0),
   drop androidboot.console=hvc0 and panic=-1, add mem=4096M seccomp=on
   stub_exe=... uml_dir=... con0=fd:0,fd:1 ubd0r=<system.img>
   ubd1=<data.img> initrd=<ramdisk> virtio_uml.device=<gpu.sock>:16.
   Block devices are uml-blkdev.0/.1 (matches androidboot.boot_devices).
5. Boot log tells how far Android gets without 3D.

## Then: 3D GPU
virglrenderer (Venus) builds for Android already (see notes in
docs/DESIGN.md); add VIRGL/RESOURCE_BLOB/CONTEXT_INIT/host-visible shmem
(VHOST_USER_GET_SHMEM_CONFIG = 44 handler + vu_shmem_map) to gpu/gpu_core.c.
The guest image also needs virgl (GLES) => virglrenderer vrend on Android
GLES (epoxy + EGL) or zink.

## Known limits
- Snapdragon 8 Elite has no AArch32: 32-bit-only apps cannot run.
- Single vCPU for now (SMP later); syscall cost to optimise.
