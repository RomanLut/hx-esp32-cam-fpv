#!/bin/sh
# Assembles realtek_stream_8822b.S into realtek_stream_8822b.inc. Needs the package binutils-mipsel-linux-gnu.
set -e
cd "$(dirname "$0")"
T=$(mktemp -d)
mipsel-linux-gnu-as -EL -mips32r2 -mmips16e2 -o "$T/a.o" realtek_stream_8822b.S
mipsel-linux-gnu-ld -EL -Ttext 0x80000230 -e start -o "$T/a.elf" "$T/a.o"
mipsel-linux-gnu-objcopy -O binary -j .text "$T/a.elf" "$T/a.bin"
[ "$1" = "-l" ] && mipsel-linux-gnu-objdump -d "$T/a.elf"
{ echo "// Made by realtek_stream_assemble.sh from realtek_stream_8822b.S."; xxd -i < "$T/a.bin"; } > realtek_stream_8822b.inc
wc -c "$T/a.bin"; rm -r "$T"
