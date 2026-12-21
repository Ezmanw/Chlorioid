#!/bin/bash
# usage: run.sh "<uml args>"   (boots the arm64 test VM and runs /linux with args)
cd "$(dirname "$0")"
timeout ${TIMEOUT:-600} qemu-system-aarch64 -M virt -cpu ${CPU:-cortex-a76} -smp 4 -m 3G -nographic -no-reboot \
  -kernel "${HOST_IMAGE:?set HOST_IMAGE=<arm64 host kernel Image>}" -initrd initrd.cpio.gz \
  -append "console=ttyAMA0 quiet rdinit=/init -- $1"
