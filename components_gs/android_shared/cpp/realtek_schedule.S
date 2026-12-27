# Takes recordings with the logic analyzer of an RTL8822B or, with RTL8822E defined, an RTL8822E at set times,
# sends them over USB 2, and opens the chip's transmitter at other set times, for a link where both sides have
# their turns.
#
# Runs on the chip's embedded processor like realtek_stream.S, which explains the memory, the layout of
# the USB packets and the limits of the processor. A recording is both banks once, 819 us at 20 MS/s. It is sent
# half by half from when the first one is complete, which takes about 3.3 ms. The next recording may start
# as soon as most of the second half is gone, as it needs that half again only 410 us later.
#
# Both chips get whole headers here, unlike in realtek_stream.S, as there is time for them. Only the places of
# the packets differ: the RTL8822B sends a bank from its first byte on.
#
# The transmitter holds a packet of the host back while register 0x522 is 0x10. So the host may queue it
# at any time while the gate is closed, and it goes out when the gate opens.
#
# All times are in fifths of a microsecond, 32 bits, and count on from the chip's clock.
#
# The moments must be kept to about a microsecond, but one access to the packet memory takes almost as
# long. So whatever this program does is cut into pieces of less than GUARD, and `service` runs in between.
# When something is due before the next piece could be over, it waits for it.
#
# The packets that are transmitted are in the first half of the packet memory. Two users disturb each other
# there, so after the start the parameters are read from the stack, and the host steers with a register:
#
#   0x1f0: 0 ends the program, which then writes 0xd04e there. Any other new value moves the next recording and
#          all later ones by its lower 24 bits (signed). The upper 8 bits only make it another value.

    .set    mips16
    .set    noreorder

    .equ    REG_ANALYZER, 0x7c0
    .equ    REG_CLOCK, 0x568
    .equ    REG_SEND, 0x294
    .equ    REG_GATE, 0x522
    .equ    REG_STEER, 0x1f0

    .equ    GATE_CLOSED, 0x10
    .equ    GUARD, 150
    # A recording that would start later than this is left out.
    .equ    LATEST, 50

    # The parameters, in this order (see ScheduleParameters in realtek_iq_stream.cpp).
    .equ    P_ARM, 0            # value that starts the analyzer
    .equ    P_FIRST, 4          # from the start of the program to the first recording
    .equ    P_INTERVALS, 8      # from each recording to the next one: four, then again
    .equ    P_HALF, 24          # from the start of a recording until its first half is complete
    .equ    P_STOP, 28          # and until it has to end
    .equ    P_GATE_FIRST, 32    # from the first recording to the first opening of the gate
    .equ    P_GATE_OPEN, 36     # how long it is open, and closed
    .equ    P_GATE_SHUT, 40
    .equ    P_REQUESTS, 44      # send requests, one for each packet of the two banks
    .equ    P_WORDS, 21

    .equ    S_REQUEST, 16
    .equ    S_BUFFER, 20
    .equ    S_BANK, 24
    # Of the recording that is being sent.
    .equ    S_SENT_ARMED, 28
    .equ    S_SENT_SLOT, 32
    .equ    S_SENT_STEER, 36
    # Of the latest one.
    .equ    S_ARMED, 40
    .equ    S_ARMED_SLOT, 44
    .equ    S_ARMED_STEER, 48
    .equ    S_FRESH, 52         # it was not looked at yet
    .equ    S_ON, 56            # the analyzer runs
    .equ    S_STOP, 60          # until then
    .equ    S_ALLOWED, 64       # another one may start
    .equ    S_NEXT, 68          # when it is due
    .equ    S_SLOT, 72          # counts them, also those left out
    .equ    S_STEER, 76         # the latest value of the register
    .equ    S_GATE, 80          # when the gate changes
    .equ    S_GATE_VALUE, 84    # to this
    .equ    S_P, 96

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

    # Changes $2 to $5 and $7. $4 is the time then.
    .macro SERVICE
    jal     service
    nop
    .endm

    # Lets the chip send the packet of the next request and waits until it has taken it. Changes $2 to $5
    # and $7.
    .macro SEND
    lw      $5, S_REQUEST($sp)
    nop
    lw      $2, 0($5)
    addiu   $5, 4
    sw      $2, REG_SEND($16)
    sw      $5, S_REQUEST($sp)
1:  SERVICE
    lw      $2, REG_SEND($16)
    lui     $3, 1
    and     $2, $3
    bnez    $2, 1b
    .endm

    # Saves the 24 bytes at $17 to the buffer and writes the header of a large packet there. Changes $2 to $5
    # and $7.
    .macro PREPARE
    SERVICE
    .irp    n, 0, 4, 8, 12, 16, 20
    lw      $2, \n($17)
    nop
    sw      $2, 40+\n($6)
    .endr
    HEADER  16352
    addiu   $6, 24
    .endm

    # Goes to \due when the time in \time has come. When it comes soon, $7 gets 1. Changes $5, which is how late it is.
    .macro CHECK time, due
    lw      $5, \time($sp)
    nop
    subu    $5, $4, $5
    slti    $5, 0
    bteqz   \due
    slti    $5, -GUARD
    btnez   1f
    li      $7, 1
1:
    .endm

    # The time, in $4. Changes $3.
    .macro TIME
    lw      $4, REG_CLOCK($16)
    nop
    sll     $3, $4, 2
    addu    $4, $4, $3
    .endm

    .globl  start
start:
    addiu   $sp, $sp, -256
    lui     $16, 0xb864

    # The parameters.
    lui     $5, 0xb878
    addiu   $5, 0x5000
    addiu   $6, $sp, S_P
    li      $4, P_WORDS
1:  lw      $2, 0($5)
    addiu   $5, 4
    sw      $2, 0($6)
    addiu   $6, 4
    addiu   $4, -1
    bnez    $4, 1b

    li      $2, 0
    sw      $2, S_FRESH($sp)
    sw      $2, S_ON($sp)
    sw      $2, S_SLOT($sp)
    sw      $2, S_GATE_VALUE($sp)
    li      $2, 1
    sw      $2, S_ALLOWED($sp)
    lw      $2, REG_STEER($16)
    nop
    sw      $2, S_STEER($sp)
    TIME
    lw      $2, S_P+P_FIRST($sp)
    nop
    addu    $4, $4, $2
    sw      $4, S_NEXT($sp)
    lw      $2, S_P+P_GATE_FIRST($sp)
    nop
    addu    $4, $4, $2
    sw      $4, S_GATE($sp)

    # A packet that may get lost, see realtek_stream.S.
    lui     $17, 0xb870
    addiu   $17, 0x1000
    HEADER  8
    addiu   $5, $sp, S_P+P_REQUESTS+16
    sw      $5, S_REQUEST($sp)
    SEND

capture:
    SERVICE
    lw      $2, S_FRESH($sp)
    nop
    beqz    $2, capture
    li      $2, 0
    sw      $2, S_FRESH($sp)
    sw      $2, S_BANK($sp)
    lw      $2, S_ARMED($sp)
    lw      $3, S_ARMED_SLOT($sp)
    sw      $2, S_SENT_ARMED($sp)
    sw      $3, S_SENT_SLOT($sp)
    lw      $2, S_ARMED_STEER($sp)
    nop
    sw      $2, S_SENT_STEER($sp)

    addiu   $5, $sp, S_P+P_REQUESTS
    sw      $5, S_REQUEST($sp)
half:
    SERVICE
    lw      $2, S_SENT_ARMED($sp)
    lw      $3, S_P+P_HALF($sp)
    nop
    addu    $2, $2, $3
    subu    $2, $4, $2
    slti    $2, 0
    btnez   half

bank:
    lw      $3, S_BANK($sp)
    lui     $17, 0xb87a
    sll     $4, $3, 16
    addu    $17, $17, $4
    sll     $3, $3, 10
    lui     $6, 0xb870
    addiu   $6, 0x1000
    addu    $6, $6, $3
    sw      $6, S_BUFFER($sp)

.ifdef RTL8822E
    addiu   $17, 28640
    addiu   $17, 28640
    PREPARE
    addiu   $17, 8096-32768
    addiu   $17, 32768-57280
    PREPARE
    addiu   $17, 24576-8096
    PREPARE
    addiu   $17, 40928-24576
    PREPARE
    .equ    TAIL, 0x6000-104-40928
.else
    PREPARE
    addiu   $17, 16352
    PREPARE
    addiu   $17, 16352
    PREPARE
    addiu   $17, 16352
    PREPARE
    .equ    TAIL, 0x10000-104-3*16352
.endif

    SEND
    SEND
    SEND
    # Three of four packets of the second half: the next recording may start.
    lw      $2, S_BANK($sp)
    nop
    beqz    $2, 1f
    sw      $2, S_ALLOWED($sp)
1:  SEND

    .irp    n, 0, 4, 8, 12, 16, 20, 24, 28, 32
    lw      $2, TAIL+\n($17)
    nop
    sw      $2, 40+\n($6)
    .endr
    SERVICE
    .irp    n, 36, 40, 44, 48, 52, 56, 60, 64, 68
    lw      $2, TAIL+\n($17)
    nop
    sw      $2, 40+\n($6)
    .endr
    SERVICE
    .irp    n, 72, 76, 80, 84, 88, 92, 96, 100
    lw      $2, TAIL+\n($17)
    nop
    sw      $2, 40+\n($6)
    .endr

    lw      $17, S_BUFFER($sp)
    nop
    HEADER  216
    lw      $2, S_SENT_SLOT($sp)
    lw      $3, S_BANK($sp)
    sll     $2, $2, 1
    addu    $2, $2, $3
    sw      $2, 24($17)
    lw      $2, S_SENT_ARMED($sp)
    lw      $3, S_SENT_STEER($sp)
    sw      $2, 28($17)
    sw      $3, 32($17)
    SERVICE
    sw      $4, 36($17)
    SEND

    lw      $2, S_BANK($sp)
    nop
    bnez    $2, sent
    li      $2, 1
    sw      $2, S_BANK($sp)
full:
    SERVICE
    lw      $2, S_ON($sp)
    nop
    bnez    $2, full
    b       bank
sent:
    lw      $2, S_STEER($sp)
    nop
    bnez    $2, capture

    sw      $2, REG_ANALYZER($16)
    li      $2, GATE_CLOSED
    sb      $2, REG_GATE($16)
    li      $2, 0xd04e
    sw      $2, REG_STEER($16)
halt:
    b       halt

    # Does what is due.
service:
    li      $7, 0
    TIME
    lw      $5, S_ON($sp)
    nop
    beqz    $5, 2f
    CHECK   S_STOP, stop_due
2:  CHECK   S_NEXT, arm_due
    CHECK   S_GATE, gate_due
    bnez    $7, service
    jr      $31
    nop

stop_due:
    li      $2, 0
    sw      $2, REG_ANALYZER($16)
    sw      $2, S_ON($sp)
    b       service

gate_due:
    lw      $2, S_GATE_VALUE($sp)
    nop
    sb      $2, REG_GATE($16)
    lw      $3, S_GATE($sp)
    beqz    $2, 1f
    li      $2, 0
    lw      $4, S_P+P_GATE_SHUT($sp)
    b       2f
1:  li      $2, GATE_CLOSED
    lw      $4, S_P+P_GATE_OPEN($sp)
2:  sw      $2, S_GATE_VALUE($sp)
    addu    $3, $3, $4
    sw      $3, S_GATE($sp)
    b       service

arm_due:
    lw      $2, S_ALLOWED($sp)
    nop
    beqz    $2, 1f
    slti    $5, LATEST
    bteqz   1f
    li      $2, 0
    sw      $2, S_ALLOWED($sp)
    lw      $2, S_P+P_ARM($sp)
    nop
    sw      $2, REG_ANALYZER($16)
    TIME
    sw      $4, S_ARMED($sp)
    lw      $2, S_P+P_STOP($sp)
    nop
    addu    $2, $4, $2
    sw      $2, S_STOP($sp)
    li      $2, 1
    sw      $2, S_ON($sp)
    sw      $2, S_FRESH($sp)
    lw      $2, S_SLOT($sp)
    lw      $3, S_STEER($sp)
    sw      $2, S_ARMED_SLOT($sp)
    sw      $3, S_ARMED_STEER($sp)
    # The next one.
1:  lw      $2, S_SLOT($sp)
    li      $3, 3
    and     $3, $2
    sll     $3, $3, 2
    addiu   $2, 1
    sw      $2, S_SLOT($sp)
    addiu   $5, $sp, S_P+P_INTERVALS
    addu    $3, $5, $3
    lw      $2, 0($3)
    lw      $3, S_NEXT($sp)
    nop
    addu    $2, $3, $2
    lw      $3, REG_STEER($16)
    lw      $5, S_STEER($sp)
    nop
    cmp     $3, $5
    bteqz   3f
    sw      $3, S_STEER($sp)
    sll     $3, $3, 8
    sra     $3, $3, 8
    addu    $2, $2, $3
3:  sw      $2, S_NEXT($sp)
    b       service
