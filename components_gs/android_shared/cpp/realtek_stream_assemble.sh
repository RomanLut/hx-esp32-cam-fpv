#!/bin/sh
# Assembles realtek_stream.S into realtek_stream_8822b.inc and realtek_stream_8822e.inc. Needs the
# package binutils-mipsel-linux-gnu. With -l it lists the code.
set -e
cd "$(dirname "$0")"
T=$(mktemp -d)
# Chip, address behind the vendor's start-up code, more options for the assembler.
assemble()
{
    mipsel-linux-gnu-as -EL -mips32r2 -mmips16e2 $3 -o "$T/a.o" realtek_stream.S
    mipsel-linux-gnu-ld -EL -Ttext "$2" -e start -o "$T/a.elf" "$T/a.o"
    mipsel-linux-gnu-objcopy -O binary -j .text "$T/a.elf" "$T/a.bin"
    [ "$list" = "-l" ] && mipsel-linux-gnu-objdump -d "$T/a.elf"
    { echo "// Made by realtek_stream_assemble.sh from realtek_stream.S."; xxd -i < "$T/a.bin"; } > "realtek_stream_$1.inc"
    echo "$1: $(wc -c < "$T/a.bin") bytes"
}
list=$1
assemble 8822b 0x80000230
assemble 8822e 0x8003003c "--defsym RTL8822E=1"
rm -r "$T"
