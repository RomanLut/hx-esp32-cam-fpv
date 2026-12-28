#!/bin/sh
# Assembles realtek_stream.S and realtek_schedule.S for both chips, into realtek_stream_8822b.inc and so on, and
# realtek_pieces.S for the RTL8822B. Needs the package binutils-mipsel-linux-gnu. With -l it lists the code.
set -e
cd "$(dirname "$0")"
T=$(mktemp -d)
# Source, chip, address behind the vendor's start-up code, more options for the assembler.
assemble()
{
    mipsel-linux-gnu-as -EL -mips32r2 -mmips16e2 $4 -o "$T/a.o" "$1.S"
    mipsel-linux-gnu-ld -EL -Ttext "$3" -e start -o "$T/a.elf" "$T/a.o"
    mipsel-linux-gnu-objcopy -O binary -j .text "$T/a.elf" "$T/a.bin"
    [ "$list" = "-l" ] && mipsel-linux-gnu-objdump -d "$T/a.elf"
    { echo "// Made by realtek_stream_assemble.sh from $1.S."; xxd -i < "$T/a.bin"; } > "$1_$2.inc"
    echo "$1 $2: $(wc -c < "$T/a.bin") bytes"
}
list=$1
assemble realtek_stream 8822b 0x80000230
assemble realtek_stream 8822e 0x8003003c "--defsym RTL8822E=1"
assemble realtek_schedule 8822b 0x80000230
assemble realtek_schedule 8822e 0x8003003c "--defsym RTL8822E=1"
assemble realtek_pieces 8822b 0x80000230
assemble realtek_pieces 8822e 0x8003003c "--defsym RTL8822E=1"
rm -r "$T"
