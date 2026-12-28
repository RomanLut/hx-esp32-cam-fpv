# Records four pieces of 819 us in every frame of an Avatar VTX with the logic analyzer of an RTL8822B or, with RTL8822E
# defined, an RTL8822E, and sends them
# all over USB 2: 8 of the 12 symbols of each of its four blocks. Used by realtek_iq_stream.cpp; realtek_stream_assemble.sh
# makes realtek_pieces_8822b.inc and realtek_pieces_8822e.inc of it.
#
# Made from realtek_schedule.S, which explains the rest. Different here:
#
#   - The analyzer writes 10 million words in a second, so a piece fills one bank. Bank 0 is sent while bank 1 is
#     recorded, and the other way round.
#   - The end of the second piece is copied to the other half of the packet memory as soon as it is recorded, and sent from
#     there. Otherwise USB has to send the first two pieces within 3.3 ms, before the fourth is recorded over the second, and
#     it was too late for that in 2 to 9 of 100 frames.
#   - Two users of the same bank at the same time damage each other's words: the recorder, the copy engine and USB. So the
#     copy has only the 0.35 ms in which USB still sends the first piece from the other bank, and no more than
#     COPIED bytes fit into that. A copy of 16480 bytes took 1 ms, and the end of the second piece came out damaged.
#   - Between two pieces the analyzer is paused with bit 29 of register 0x808, and goes on at the next word. Arming it
#     starts at bank 0 again. That is done for the first and the third piece, so it never runs from bank 1 into
#     bank 0, which is being sent then.
#   - At a pause a word of the analyzer can land where USB is just reading. In the samples that does not matter, but the
#     last 24 bytes of a packet are the header of the next one. That one became 0, and the half was lost, 2 to 20
#     times in 12000. So headers are written again after a pause.
#   - RTL8822E: the pause is another register, which leaves the receiver alone, and USB sends a bank in an order that needs no
#     copy: the last packet of the second piece is from the middle of the bank, where the fourth one comes late. But
#     with a high gain the receiver takes noise for a signal, also with its packet detection off, and no beacon leaves then:
#     none of 500 with the index 0x1c at one antenna, all with 0x28 at both. So the gain is low from the end of the
#     last piece until shortly before the next frame. The host writes the gain, and the input of the analyzer, to two
#     registers that nothing else uses, and they count from the next frame on.
#   - RTL8822E: only one antenna can be recorded at a time. So that the host knows which one is better, a few words of the other
#     one are recorded between the second and the third piece, while the VTX sends. They go to the start of the first bank, so
#     only when that was sent already, and leave with the last packet of the third piece.
#
# Each half is sent with: 4 times the number of the frame plus the number of the piece, and in the upper 8 bits how
# late a pause was at most, in fifths of a microsecond; the start of the frame; the value of the steering register that
# this frame was the first to follow, or a later one; the time of the sending. With the RTL8822E the lower 24 bits of the
# steering register are the gain of both antennas and, in bit 16, the antenna that was recorded.

    .set    mips16
    .set    noreorder

    .equ    REG_ANALYZER, 0x7c0
    .equ    REG_CLOCK, 0x568
    .equ    REG_SEND, 0x294
    .equ    REG_GATE, 0x522
    .equ    REG_STEER, 0x1f0
    .equ    REG_COPY_FROM, 0x1200
    .equ    REG_COPY_TO, 0x1204
    .equ    COPIED, 5760        # so many bytes before the last 104 of the piece, see kCopied in realtek_iq_stream.cpp
    .equ    COPY_TO, 0xc000     # the last packet with them, in the second half of the packet memory
    .equ    REG_COPY, 0x1208    # bit 31 is set until the copy is done

    .equ    GATE_CLOSED, 0x10
    .equ    GUARD, 150
    # A recording that would start later than this is left out.
    .equ    LATEST, 50

    # The parameters, in this order (see PieceParameters in realtek_iq_stream.cpp).
    .equ    P_ARM, 0            # value that starts the analyzer
    .equ    P_FIRST, 4          # from the start of the program to the first recording
    .equ    P_INTERVALS, 8      # from each recording to the next one: four, then again
    .equ    P_EVENTS, 24        # seven pauses and resumptions: time since the arming, value for REG_RUN
    .equ    P_GATE_FIRST, 80
    .equ    P_GATE_OPEN, 84
    .equ    P_GATE_SHUT, 88
    .equ    P_REQUESTS, 92
    .equ    P_WORDS, 43
.ifdef RTL8822E
    .equ    REG_RUN, 0x1cf4
.else
    .equ    REG_RUN, 0x808
.endif
    # Registers below 0x100 are at another address than the others. Writing this one at $16 does nothing.
    .equ    SYSTEM_PAGE, 0xb860
    .equ    REG_BASEBAND, 0x02  # bit 0 is 0 during a reset
    .equ    RESET, 20           # so many microseconds
    .equ    SETTLING, 5         # and so many after it
    # The gain of each antenna. A higher index in the lowest 7 bits is a lower gain.
    .equ    REG_GAIN_A, 0xc50
    .equ    REG_GAIN_B, 0xe50
.ifdef RTL8822E
    .equ    REG_GAIN, 0x1d70        # both: bits 0-6 and 8-14
    .equ    REG_INPUT, 0x1ce4       # bit 0 is the antenna
    # What the host wants in these two.
    .equ    REG_WANTED_GAIN, 0x1f8
    .equ    REG_WANTED_INPUT, 0x1fc
    .equ    GAIN_AHEAD, 500         # so long before the frame they are set
    .equ    S_GAIN_DUE, 276
    # Gain and antenna that the recorder has, those of the latest frame and of the one that is being sent.
    .equ    S_USED, 280
    .equ    S_ARMED_USED, 284
    .equ    S_SENT_USED, 288
    # The other antenna: when, after the start of the frame, for how long, and what is sent of it, see kProbeSize in
    # realtek_iq_stream.cpp. The first words are from before the change of the input.
    .equ    PROBE_AT, 12900
    .equ    PROBE_TIME, 75
    .equ    PROBE_SKIPPED, 512
    .equ    PROBE_SIZE, 128
    .equ    S_PROBE, 292            # when it starts or ends
    .equ    S_PROBING, 296
    .equ    S_PROBED, 300           # it was done in this frame
.endif
    .equ    S_EVENT, 88         # the next one of P_EVENTS
    .equ    S_HIT, 268          # the recorder was paused or went on since the last packet
    .equ    S_LATE, 92          # how late the latest one was, the most since the last report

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
    .equ    S_COPIED, 272       # COPIED for the second piece, 0 for the others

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
    # When the recorder is paused, a word of it can land where USB is just reading. The end of a packet is the
    # header of the next one, so that is written again.
    .macro RESTORE back, shorter=0
    SERVICE
    lw      $2, S_HIT($sp)
    nop
    beqz    $2, 1f
    li      $2, 0
    sw      $2, S_HIT($sp)
    .if     \back < 0
    li      $3, -(\back)
    addu    $5, $17, $3
    .else
    li      $3, \back
    subu    $5, $17, $3
    .endif
    sw      $2, 4($5)
    sw      $2, 12($5)
    sw      $2, 16($5)
    sw      $2, 20($5)
    li      $2, 16352
    .if     \shorter
    lw      $3, S_COPIED($sp)
    nop
    subu    $2, $2, $3
    .endif
    lui     $3, 0x8000
    or      $3, $2
    sw      $3, 0($5)
    lui     $3, 0x1000
    sw      $3, 8($5)
1:
    .endm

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

    # Waits for \time microseconds. Changes $2 and $4.
    .macro PAUSE time
    lw      $4, REG_CLOCK($16)
    nop
1:  lw      $2, REG_CLOCK($16)
    nop
    subu    $2, $2, $4
    slti    $2, \time
    btnez   1b
    nop
    .endm

    # RTL8822B: makes the index in the gain registers count. Changes $2.
    .macro SET_GAIN
    .irp    reg, REG_GAIN_A, REG_GAIN_B
    lw      $2, \reg($16)
    nop
    addiu   $2, -2
    sw      $2, \reg($16)
    addiu   $2, 2
    sw      $2, \reg($16)
    .endr
    .endm

    .globl  start
start:
.ifdef RTL8822E
    addiu   $sp, $sp, -304
.else
    addiu   $sp, $sp, -288
.endif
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
    sw      $2, S_LATE($sp)
    sw      $2, S_ON($sp)
    sw      $2, S_SLOT($sp)
    sw      $2, S_GATE_VALUE($sp)
    li      $2, 1
    sw      $2, S_ALLOWED($sp)
    lw      $2, REG_STEER($16)
    nop
    sw      $2, S_STEER($sp)
    TIME
    li      $2, 0
    sw      $2, S_HIT($sp)
    lw      $2, S_P+P_FIRST($sp)
    nop
    addu    $4, $4, $2
    sw      $4, S_NEXT($sp)
    lw      $2, S_P+P_GATE_FIRST($sp)
    nop
    addu    $4, $4, $2
    sw      $4, S_GATE($sp)
.ifdef RTL8822E
    lw      $4, S_NEXT($sp)
    li      $2, GAIN_AHEAD
    subu    $4, $4, $2
    sw      $4, S_GAIN_DUE($sp)
    lui     $2, 0x4000
    addu    $4, $4, $2
    sw      $4, S_PROBE($sp)
    li      $2, 0
    sw      $2, S_PROBING($sp)
    sw      $2, S_PROBED($sp)
.endif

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
.ifdef RTL8822E
    lw      $2, S_ARMED_USED($sp)
    nop
    sw      $2, S_SENT_USED($sp)
.endif

half:
    SERVICE
    lw      $3, S_BANK($sp)
    addiu   $5, $sp, S_P+P_EVENTS
    sll     $3, $3, 4
    addu    $3, $5, $3
    lw      $5, 0($3)
    lw      $2, S_SENT_ARMED($sp)
    addiu   $5, 10
    addu    $2, $2, $5
    subu    $2, $4, $2
    slti    $2, 0
    btnez   half

    lw      $3, S_BANK($sp)
    li      $2, 3
    cmp     $3, $2
    btnez   1f
    # The next frame begins in the other bank.
    sw      $2, S_ALLOWED($sp)
1:  bnez    $3, 1f
    addiu   $5, $sp, S_P+P_REQUESTS
    sw      $5, S_REQUEST($sp)
1:
    li      $4, 0
    li      $2, 1
    cmp     $3, $2
    btnez   1f
    nop
.ifndef RTL8822E
    li      $4, COPIED
.endif
1:  sw      $4, S_COPIED($sp)
    and     $3, $2
    lui     $17, 0xb87a
    sll     $4, $3, 16
    addu    $17, $17, $4
    sll     $3, $3, 10
    lui     $6, 0xb870
    addiu   $6, 0x1000
    addu    $6, $6, $3
.ifndef RTL8822E
    lw      $2, S_COPIED($sp)
    nop
    beqz    $2, 2f
    # The copy is there, right behind the place for the rest of the last packet.
    lui     $6, 0xb87a
    addiu   $6, COPY_TO - 0x10000
1:  SERVICE
    lw      $2, REG_COPY($16)
    nop
    slti    $2, 0
    btnez   1b
2:
.endif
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

    RESTORE 40928-57280
    SEND
    RESTORE 40928-8096
    SEND
    RESTORE 40928-24576
    SEND
    RESTORE 0
    SEND
.else
    PREPARE
    addiu   $17, 16352
    PREPARE
    addiu   $17, 16352
    PREPARE
    addiu   $17, 16352
    .equ    TAIL, 0x10000-104-3*16352

    RESTORE 3*16352
    SEND
    RESTORE 2*16352
    SEND
    RESTORE 16352
    SEND
    PREPARE
    lw      $2, 0($17)
    lw      $3, S_COPIED($sp)
    nop
    subu    $2, $2, $3
    sw      $2, 0($17)
    RESTORE 0, 1
    SEND
.endif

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
.ifdef RTL8822E
    lw      $2, S_BANK($sp)
    li      $3, 2
    cmp     $2, $3
    btnez   1f
    lw      $3, S_PROBED($sp)
    nop
    beqz    $3, 1f
    lw      $2, 0($17)
    nop
    addiu   $2, PROBE_SIZE
    sw      $2, 0($17)
1:
.endif
    lw      $2, 0($17)
    lw      $3, S_COPIED($sp)
    nop
    addu    $2, $2, $3
    sw      $2, 0($17)
    lw      $2, S_SENT_SLOT($sp)
    lw      $3, S_BANK($sp)
    sll     $2, $2, 2
    addu    $2, $2, $3
    lw      $3, S_LATE($sp)
    li      $5, 0
    sw      $5, S_LATE($sp)
    sll     $3, $3, 24
    or      $2, $3
    sw      $2, 24($17)
    lw      $2, S_SENT_ARMED($sp)
    sw      $2, 28($17)
    lw      $3, S_SENT_STEER($sp)
    nop
.ifdef RTL8822E
    srl     $3, $3, 24
    sll     $3, $3, 24
    lw      $2, S_SENT_USED($sp)
    nop
    or      $3, $2
.endif
    sw      $3, 32($17)
    SERVICE
    sw      $4, 36($17)
    SEND

    lw      $2, S_BANK($sp)
    nop
    addiu   $2, 1
    sw      $2, S_BANK($sp)
    slti    $2, 4
    btnez   half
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
    .align  2
service:
    li      $7, 0
    TIME
    lw      $5, S_ON($sp)
    nop
    beqz    $5, 2f
    CHECK   S_STOP, stop_due
2:
.ifdef RTL8822E
    CHECK   S_GAIN_DUE, gain_due
    CHECK   S_PROBE, probe_due
.endif
    CHECK   S_NEXT, arm_due
    CHECK   S_GATE, gate_due
    bnez    $7, service
    jr      $31
    nop

stop_due:
    lw      $3, S_EVENT($sp)
    nop
    lw      $2, 4($3)
    addiu   $3, 8
    sw      $2, REG_RUN($16)
    sw      $3, S_EVENT($sp)
    li      $2, 1
    sw      $2, S_HIT($sp)
    addiu   $2, $sp, S_P+P_EVENTS+24
    cmp     $2, $3
    btnez   1f
    # Both banks are full. The recorder must not go on into the first one, which is being sent: a packet's
    # header was read as 0 then.
    li      $2, 0
    sw      $2, REG_ANALYZER($16)
.ifndef RTL8822E
    # Not with ori: the assembler takes it, but the processor does not know it and loads the value alone.
    lui     $2, 0x187c
    addiu   $2, -104 - COPIED
    sw      $2, REG_COPY_FROM($16)
    lui     $2, 0x187a
    addiu   $2, COPY_TO - 0x10000 + 24 + 216
    sw      $2, REG_COPY_TO($16)
    lui     $2, 0x8000
    addiu   $2, COPIED
    sw      $2, REG_COPY($16)
.endif
1:  addiu   $2, $sp, S_P+P_EVENTS+32
    cmp     $2, $3
    btnez   1f
    # This starts at the first word again.
    lw      $2, S_P+P_ARM($sp)
    nop
    sw      $2, REG_ANALYZER($16)
1:
    lw      $2, S_LATE($sp)
    nop
    slt     $2, $5
    bteqz   1f
    sw      $5, S_LATE($sp)
1:  addiu   $2, $sp, S_P+P_EVENTS+56
    cmp     $2, $3
    bteqz   1f
    lw      $2, 0($3)
    lw      $3, S_ARMED($sp)
    nop
    addu    $2, $2, $3
    sw      $2, S_STOP($sp)
    b       service
1:  li      $2, 0
    sw      $2, REG_ANALYZER($16)
    sw      $2, S_ON($sp)
.ifdef RTL8822E
    lw      $2, REG_WANTED_GAIN($16)
    li      $3, 0x7f7f
    or      $2, $3
    sw      $2, REG_GAIN($16)
    lw      $3, S_NEXT($sp)
    li      $2, GAIN_AHEAD
    subu    $3, $3, $2
    sw      $3, S_GAIN_DUE($sp)
.endif
    # RTL8822B: the pause switches the whole OFDM part of the chip off. A packet that should leave then hangs until the next
    # recording, and goes out at the same time as the burst of the VTX.
    # After a pause the OFDM part often believes that it receives something, also with its packet detection off. Usually the
    # next pause ends that, but not always. No beacon leaves then: for seconds every few minutes, once for 12 minutes. So
    # it is reset while it is paused, and goes on during the reset. The recorder needs nothing until the next
    # frame, and the gate opens 0.5 ms later.
    # RTL8822E: with the low gain alone, the adapter still kept a beacon for half a second or more a few times in 12 s.
    lui     $5, SYSTEM_PAGE
    lbu     $2, REG_BASEBAND($5)
    li      $3, 1
    or      $2, $3
    xor     $2, $3
    sb      $2, REG_BASEBAND($5)
    lw      $2, S_P+P_EVENTS+12($sp)
    nop
    sw      $2, REG_RUN($16)
.ifndef RTL8822E
    # Near a busy Wi-Fi network the receiver finds the next packet right after the reset: 88 to 245 of 1055 beacons
    # did not leave then, also with the reset right before the gate opens and with the check for a busy channel off (bits 14
    # and 15 of register 0x0520). So it has no antennas until the gate shuts, when the gate opens before the next frame.
    # It never does when only recording.
    lw      $2, S_GATE($sp)
    lw      $4, S_P+P_GATE_OPEN($sp)
    nop
    addu    $2, $2, $4
    lw      $4, S_NEXT($sp)
    nop
    subu    $2, $2, $4
    slti    $2, 0
    bteqz   1f
    li      $2, 0
    sb      $2, REG_RUN($16)
1:
.endif
    PAUSE   RESET
    lbu     $2, REG_BASEBAND($5)
    or      $2, $3
    sb      $2, REG_BASEBAND($5)
.ifndef RTL8822E
    # The reset puts the receiver to a high gain of its own, and the index in the register counts again only when it changes
    # or after a packet was sent. Without this, all four pieces of a frame were far too loud when no beacon had left before it:
    # one of three frames while the VTX repeats its blocks. Right after the reset, a change of the first antenna did nothing.
    PAUSE   SETTLING
    SET_GAIN
.endif
    b       service

.ifdef RTL8822E
gain_due:
    lw      $2, REG_WANTED_INPUT($16)
    lw      $3, REG_WANTED_GAIN($16)
    sw      $2, REG_INPUT($16)
    sw      $3, REG_GAIN($16)
    sll     $2, $2, 31
    srl     $2, $2, 15
    # Not with zeh: the processor does not know it either.
    sll     $3, $3, 16
    srl     $3, $3, 16
    or      $2, $3
    sw      $2, S_USED($sp)
    # Not again before the end of the next frame.
    lw      $3, S_GAIN_DUE($sp)
    lui     $2, 0x4000
    addu    $3, $3, $2
    sw      $3, S_GAIN_DUE($sp)
    b       service

probe_due:
    # The other antenna, or back.
    lw      $2, S_PROBING($sp)
    nop
    bnez    $2, 1f
    # Not while the first piece is still being sent.
    lw      $2, S_BANK($sp)
    li      $3, 1
    cmp     $2, $3
    btnez   2f
    sw      $3, S_PROBING($sp)
    lw      $2, REG_INPUT($16)
    nop
    xor     $2, $3
    sw      $2, REG_INPUT($16)
    lw      $2, S_P+P_EVENTS+12($sp)
    lw      $3, S_P+P_ARM($sp)
    sw      $2, REG_RUN($16)
    sw      $3, REG_ANALYZER($16)
    lw      $3, S_PROBE($sp)
    nop
    addiu   $3, PROBE_TIME
    sw      $3, S_PROBE($sp)
    b       service
1:  li      $2, 0
    sw      $2, REG_ANALYZER($16)
    sw      $2, S_PROBING($sp)
    li      $3, 1
    sw      $3, S_PROBED($sp)
    lw      $2, REG_INPUT($16)
    nop
    xor     $2, $3
    sw      $2, REG_INPUT($16)
    lui     $2, 0x187a
    addiu   $2, PROBE_SKIPPED
    sw      $2, REG_COPY_FROM($16)
    lui     $2, 0x1870
    addiu   $2, 0x1000 + 24 + 216
    sw      $2, REG_COPY_TO($16)
    lui     $2, 0x8000
    addiu   $2, PROBE_SIZE
    sw      $2, REG_COPY($16)
2:  lw      $3, S_PROBE($sp)
    lui     $2, 0x4000
    addu    $3, $3, $2
    sw      $3, S_PROBE($sp)
    b       service
.endif

gate_due:
    lw      $2, S_GATE_VALUE($sp)
    nop
    sb      $2, REG_GATE($16)
.ifndef RTL8822E
    beqz    $2, 1f
    # Shut, and what should leave has started. The antennas again, for the next frame. Not while recording: this would end
    # a pause. The gain has to be set again: without that, it was 4 dB lower for one antenna and 2 dB higher for the other
    # after each frame without a beacon.
    lw      $3, S_ON($sp)
    nop
    bnez    $3, 1f
    lw      $2, S_P+P_EVENTS+12($sp)
    nop
    sw      $2, REG_RUN($16)
    SET_GAIN
1:  lw      $2, S_GATE_VALUE($sp)
    nop
.endif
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
    lw      $3, S_P+P_EVENTS+12($sp)
    lw      $2, S_P+P_ARM($sp)
    sw      $3, REG_RUN($16)
    sw      $2, REG_ANALYZER($16)
    TIME
    sw      $4, S_ARMED($sp)
    addiu   $2, $sp, S_P+P_EVENTS
    sw      $2, S_EVENT($sp)
    lw      $2, S_P+P_EVENTS($sp)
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
.ifdef RTL8822E
    lw      $2, S_USED($sp)
    nop
    sw      $2, S_ARMED_USED($sp)
    lw      $3, S_ARMED($sp)
    li      $2, PROBE_AT
    addu    $3, $3, $2
    sw      $3, S_PROBE($sp)
    li      $2, 0
    sw      $2, S_PROBED($sp)
.endif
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
