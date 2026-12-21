#!/bin/bash
# usage: mkinitrd.sh <uml-binary> [guest.cpio]  (STUB=<path to stub_exe>) -> initrd.cpio.gz
set -e
cd "$(dirname "$0")"
rm -rf root && mkdir -p root/{proc,sys,dev,tmp}
cp init root/init && cp "$1" root/linux && cp "${STUB:?set STUB=<build>/arch/um/kernel/skas/stub_exe}" root/stub && chmod 755 root/stub
[ -n "$2" ] && cp "$2" root/rootfs.img
(cd root && find . | cpio -o -H newc 2>/dev/null | gzip -1) > initrd.cpio.gz
