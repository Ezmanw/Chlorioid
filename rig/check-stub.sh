#!/bin/bash
# Fails if code in the stub page branches outside it (the stub runs inside
# guest processes where nothing else of the kernel is mapped).
V=${1:?usage: check-stub.sh <build>/vmlinux}
read start size <<<$(aarch64-linux-gnu-objdump -h $V | awk '/\.syscall_stub/{print $4, $3}')
s=$((16#$start)); e=$((s + 16#$size))
bad=$(aarch64-linux-gnu-objdump -d --section=.syscall_stub $V | awk '/\t(bl|b)\t[0-9a-f]+ </{print $4}' | while read t; do t=$((16#$t)); [ $t -lt $s -o $t -ge $e ] && printf '%x\n' $t; done)
if [ -n "$bad" ]; then echo "stub calls outside its page: $bad"; exit 1; fi
echo "stub page self-contained ($((16#$size)) bytes)"
