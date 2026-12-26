# Streams the logic analyzer ring of an RTL8822B or, with RTL8822E defined, an RTL8822E over USB
# without gaps.
#
# Runs on the chip's embedded processor in place of the vendor firmware, from RAM only, right after
# the vendor's start-up code: 0x230 bytes, or 0x3c on the RTL8822E. The analyzer fills two banks of
# 64 KB in turn; each bank is sent while the analyzer fills the other one, straight from where it lies.
#
# The sending has to be over before the analyzer comes back to the bank. The packet memory does not keep two
# users of the same bank apart, also not the processor or the copy engine and USB: about every sixth access
# goes wrong. A sample of the analyzer is then not stored, and one that is being sent comes out as a copy of its
# neighbour. In the picture that is a pair of dashed lines for each bank. realtek_iq_repair.h replaces what
# still gets lost with an RTL8822B.
#
# RTL8822B:
#
#   packets 0..3: 16376 bytes of samples at 16376*k. Their first 24 bytes are where the chip wants the USB
#                 header, but it only looks at the first word of it. The others stay samples.
#   packet 4:     from a buffer in the receive memory: USB header, 16 bytes of report, the 4 words that the
#                 headers overwrote, and the last 32 bytes of the bank
#
# The processor needs almost 1 us to read or write a word of the packet memory, and USB waits until it is done
# with the bank. With whole headers a bank took 1625 us of its 1638 on a Raspberry Pi 4, and a wireless
# keyboard on the hub was enough to keep the sending late for good.
#
# RTL8822E, with whole headers:
#
#   packets 0..3: 24 byte USB header at 16352*k, then 16352 bytes of samples
#   packet 4:     from a buffer in the receive memory: USB header, 16 bytes of report, the 4 * 24
#                 bytes that the headers overwrote, and the last 104 bytes of the bank
#
# The USB side of the RTL8822E sees the first 0x6000 bytes of a bank behind the rest. So 16352*k counts
# from byte 0x6000 there, one packet goes from the end of the bank on to its start, and the last 104 bytes
# are those before 0x6000. That packet is sent first, as the analyzer refills the bank from byte 0 on:
# its header is at byte 57280, those of the others are at 8096, 24576 and 40928.
#
# The packets are that long because of USB: each ends with a short USB packet, and the Oculus Go begins
# the next one only in the next 125 us microframe. Five packets of 12 to 14 KB took 3 microframes each,
# just as these four do, and that was 1874 us for a bank.
#
# All headers are written as soon as a bank is complete. After that nothing is stored into it, so when USB
# pauses the sending may end after the analyzer has come back to the bank: some samples get lost as described
# above, but no header lands among the new ones. Reading only has to stay ahead of the analyzer. The Oculus Go
# pauses now and then for 250 us; writing each header just before its packet left room for 160 us only.
#
# Of the MIPS16e2 additions the processor knows only LUI, and data in the code cannot be read, so
# constants come from LUI and ADDIU and everything variable from the parameter block, which the PC
# writes (see StreamParameters in realtek_iq_stream.cpp). A store into the bank that is being filled gets
# corrupted, so nothing here touches a bank before it is complete.

    .set    mips16
    .set    noreorder

    .equ    REG_ANALYZER, 0x7c0
    .equ    REG_CLOCK, 0x568
    .equ    REG_SEND, 0x294
    .equ    REG_COPY, 0x1200

    .equ    P_PERIOD, 0         # bank time, whole microseconds
    .equ    P_FIFTHS, 4         # and the rest in 1/5 us
    .equ    P_BANKS, 8          # banks to send; read after each, so that writing 0 ends the stream
    .equ    P_ARM, 12           # value that starts the analyzer
    .equ    P_ALIVE, 16         # written here: 0x600d after the start, 0xd04e at the end
    .equ    P_LATEST, 20        # RTL8822B: latest start of the sending, us; the analyzer would overtake a later one
    .equ    P_REQUESTS, 32      # send requests, one for each packet of the two banks

    .equ    S_PARAMS, 0
    .equ    S_SEQUENCE, 4
    .equ    S_TARGET, 8
    .equ    S_FIFTHS, 12
    .equ    S_LATE, 16
    .equ    S_REQUEST, 20
    .equ    S_BUFFER, 24

    # Header at $17 for a payload of \size bytes. Changes $2 and $3.
    .macro HEADER size
    li      $2, \size
    lui     $3, 0x8000
    or      $3, $2
    sw      $3, 0($17)
    lui     $3, 0x1000
    sw      $3, 8($17)
    li      $2, 0
    sw      $2, 4($17)
    sw      $2, 12($17)
    sw      $2, 16($17)
    sw      $2, 20($17)
    .endm

    # Lets the chip send the packet of the next request. Changes $2 and $5.
    .macro REQUEST
    lw      $5, S_REQUEST($sp)
    nop
    lw      $2, 0($5)
    addiu   $5, 4
    sw      $2, REG_SEND($16)
    sw      $5, S_REQUEST($sp)
    .endm

    # Waits until the chip has taken the packet. Changes $2 and $3.
    .macro TAKEN
    lui     $3, 1
1:  lw      $2, REG_SEND($16)
    nop
    and     $2, $3
    bnez    $2, 1b
    .endm

    # Both. Changes $2, $3, $5.
    .macro SEND
    REQUEST
    TAKEN
    .endm

    # Saves the 24 bytes at $17 to the buffer and writes the header of a large packet there. Changes $2
    # and $3.
    .macro PREPARE
    .irp    n, 0, 4, 8, 12, 16, 20
    lw      $2, \n($17)
    nop
    sw      $2, 40+\n($6)
    .endr
    HEADER  16352
    .endm

    .globl  start
start:
    addiu   $sp, $sp, -64
    lui     $16, 0xb864
    lui     $5, 0xb878
    addiu   $5, 0x5000
    sw      $5, S_PARAMS($sp)
    li      $2, 0
    sw      $2, S_SEQUENCE($sp)
    lw      $6, P_FIFTHS($5)
    nop
    sw      $6, S_FIFTHS($sp)

    # USB packets of an endpoint carry a bit that alternates. The adapter keeps its bit over resets
    # of its processor and ignores the host's endpoint reset, so at the start the bits may disagree;
    # the host then drops one USB packet (512 bytes of the first samples) without an error. This
    # packet is there to be dropped: after it the bits agree in either case.
    lui     $17, 0xb870
    addiu   $17, 0x1000
    HEADER  8
    lw      $5, S_PARAMS($sp)
    nop
    addiu   $5, P_REQUESTS+16  # the request for this buffer
    sw      $5, S_REQUEST($sp)
    SEND

    lw      $5, S_PARAMS($sp)
    nop
    lw      $4, P_PERIOD($5)
    lw      $3, P_ARM($5)
    nop
    sw      $3, REG_ANALYZER($16)
    lw      $2, REG_CLOCK($16)
    nop
    addu    $2, $2, $4
    addiu   $2, 2               # the clock was read up to 1 us after the start
    sw      $2, S_TARGET($sp)
    li      $2, 0x600d
    sw      $2, P_ALIVE($5)

bank:
    lw      $6, S_TARGET($sp)
wait:
    lw      $2, REG_CLOCK($16)
    nop
    subu    $2, $2, $6
    slti    $2, 0
    btnez   wait
    sw      $2, S_LATE($sp)
.ifndef RTL8822E
    # After a long pause of USB: leave banks out until there is one that can still be sent.
    lw      $5, S_PARAMS($sp)
    nop
    lw      $3, P_LATEST($5)
    nop
    slt     $2, $3
    bteqz   next
.endif

    lw      $3, S_SEQUENCE($sp)
    li      $4, 1
    and     $3, $4
    lui     $17, 0xb87a
    sll     $4, $3, 16
    addu    $17, $17, $4
    sll     $4, $3, 4
    sll     $3, $3, 2
    addu    $4, $4, $3
    lw      $5, S_PARAMS($sp)
    nop
    addu    $5, $5, $4
    addiu   $5, P_REQUESTS
    sw      $5, S_REQUEST($sp)

    # Two buffers in turn: the last packet of the bank before may still be on its way.
    lw      $3, S_SEQUENCE($sp)
    li      $4, 1
    and     $3, $4
    sll     $3, $3, 10
    lui     $6, 0xb870
    addiu   $6, 0x1000
    addu    $6, $6, $3
    sw      $6, S_BUFFER($sp)

.ifndef RTL8822E
    # The last 32 bytes, with the addresses as the copy engine sees them.
    lui     $2, 0xa000
    xor     $2, $17
    lui     $3, 1
    addiu   $3, -32
    addu    $2, $3
    sw      $2, REG_COPY($16)
    lui     $2, 0xa000
    xor     $2, $6
    addiu   $2, 56
    sw      $2, REG_COPY+4($16)
    lui     $2, 0x8000
    addiu   $2, 32
    sw      $2, REG_COPY+8($16)

    # One word of each packet. From here to the first request USB has nothing to do.
    lui     $5, 0x8000
    addiu   $5, 16352
    lw      $2, 0($17)
    lw      $3, 16376($17)
    lw      $4, 32752($17)
    sw      $5, 0($17)
    sw      $5, 16376($17)
    sw      $5, 32752($17)
    addiu   $17, 32752
    lw      $7, 16376($17)
    nop
    sw      $5, 16376($17)
    sw      $2, 40($6)
    sw      $3, 44($6)
    sw      $4, 48($6)
    sw      $7, 52($6)
1:  lw      $2, REG_COPY+8($16)
    nop
    slti    $2, 0
    btnez   1b
    REQUEST

    # The rest of packet 4 while packet 0 is on its way.
    move    $17, $6
    HEADER  64
    lw      $2, S_SEQUENCE($sp)
    nop
    sw      $2, 24($17)
    lw      $2, S_LATE($sp)
    nop
    sw      $2, 28($17)
    lw      $2, S_TARGET($sp)
    nop
    sw      $2, 32($17)
    TAKEN
    SEND
    SEND
    SEND
    lw      $2, REG_CLOCK($16)
    nop
    sw      $2, 36($17)
    SEND
.else
    addiu   $17, 28640
    addiu   $17, 28640
    PREPARE
    addiu   $6, 24
    addiu   $17, 8096-32768
    addiu   $17, 32768-57280
    PREPARE
    addiu   $6, 24
    addiu   $17, 24576-8096
    PREPARE
    addiu   $6, 24
    addiu   $17, 40928-24576
    PREPARE
    addiu   $6, 24
    .equ    TAIL, 0x6000-104-40928

    li      $7, 0
packet:
    SEND
    addiu   $7, 1
    cmpi    $7, 4
    btnez   packet

    .irp    n, 0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 40, 44, 48, 52, 56, 60, 64, 68, 72, 76, 80, 84, 88, 92, 96, 100
    lw      $2, TAIL+\n($17)
    nop
    sw      $2, 40+\n($6)
    .endr

    lw      $17, S_BUFFER($sp)
    nop
    HEADER  216
    lw      $2, S_SEQUENCE($sp)
    nop
    sw      $2, 24($17)
    lw      $2, S_LATE($sp)
    nop
    sw      $2, 28($17)
    lw      $2, S_TARGET($sp)
    nop
    sw      $2, 32($17)
    lw      $2, REG_CLOCK($16)
    nop
    sw      $2, 36($17)
    SEND
.endif

next:
    lw      $5, S_PARAMS($sp)
    lw      $2, S_TARGET($sp)
    lw      $3, P_PERIOD($5)
    nop
    addu    $2, $2, $3
    lw      $3, S_FIFTHS($sp)
    lw      $4, P_FIFTHS($5)
    nop
    addu    $3, $3, $4
    slti    $3, 5
    btnez   same
    addiu   $3, -5
    addiu   $2, 1
same:
    sw      $3, S_FIFTHS($sp)
    sw      $2, S_TARGET($sp)
    lw      $2, S_SEQUENCE($sp)
    nop
    addiu   $2, 1
    sw      $2, S_SEQUENCE($sp)
    lw      $3, P_BANKS($5)
    nop
    slt     $2, $3
    btnez   bank

    li      $2, 0
    sw      $2, REG_ANALYZER($16)
    li      $2, 0xd04e
    sw      $2, P_ALIVE($5)
halt:
    b       halt
