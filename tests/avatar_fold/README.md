# Avatar with half the samples

Can the whole video of a Walksnail Avatar VTX be received over USB 2? At 20 MS/s from both antennas the samples are 160 MB/s, and USB 2 carries about 40. So the ground station got 4 of 12 blocks. With the results of this test it receives all of them with an RTL8812BU or RTL8822BU, see [Walksnail Avatar](/doc/avatar.md).

This test tries 10 MS/s. The signal is 19 MHz wide, so each frequency then comes together with the one 10 MHz beside it. The two antennas give two equations for these two unknowns. That works when the antennas see the two frequencies differently, for example because one of them is a little later than the other: 50 ns later, or 150, would be best, 0 or 100 the worst.

A second way needs only one antenna, on the RTL8812BU and RTL8822BU. There the chip can write what its converters give, 8 bits instead of 12: two samples of each antenna in every word, 6.25 ns apart. The two frequencies turn differently in this time, always by the same known angle. So nothing has to be learned from the signal, and the separation is a few multiplications for each frequency. At 10 million words a second this is the same 80 MB/s as 10 MS/s.

- `record` (Windows): records the VTX at 20 MS/s, at 10 MS/s and from the converters. It only listens.
- `full` (Windows): records a part of every block over USB 2. It only listens.
- `link` (Windows): takes the place of the VRX with the ground station's own link, receiver and program for the chip: sends the beacons, and receives and joins the whole stream. **It transmits**, with the lowest power of the adapter.
- `pieces` (Linux, WSL, or Windows with clang-cl): evaluates these recordings, and finds the timing of the VTX for `full` while that records.
- `fold.py` (Linux, WSL): separates the frequencies and writes the signal at 20 MS/s again.
- `blocks` (Linux, WSL): the decoder of the ground station, for files. `fold.py` runs it. It also makes computed recordings.

## Build

In WSL, with python3-numpy:

```
cmake -S tests/avatar_fold -B ~/avatar_fold -DCMAKE_BUILD_TYPE=Release && cmake --build ~/avatar_fold --target blocks pieces
```

In a Visual Studio command prompt, with an unpacked libusb release as for [analog_stream](/tests/analog_stream/README.md):

```
cmake -S tests/avatar_fold -B build_record -G Ninja -DCMAKE_BUILD_TYPE=Release -DLIBUSB_ROOT=<libusb>
cmake --build build_record --target record
```

`full`, `link` and `pieces` need clang-cl, as MSVC does not know the vector types of the decoder: add `-DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl` with the one that comes with Visual Studio.

## Test with a VTX

The VTX only sends video to its own goggles or VRX, so these stay on during the test.

1. Connect an RTL8812BU, RTL8822BU or RTL8812EU to the PC, with both antennas. It needs the WinUSB driver.
2. Switch on the VRX and the VTX, and wait for the picture. Keep the VTX cool.
3. `record 5735 avatar`, with the channel of the VTX. It takes about 30 seconds and writes `avatar_20.u64`, `avatar_10.u64` and `avatar_raw.u64`, 360 MB in all.
4. `python3 fold.py half avatar_20.u64 --blocks ~/avatar_fold/blocks` takes the blocks that were received at 20 MS/s, drops every second sample and decodes them again. It also prints the offset of the carrier and how much later antenna B is.
5. `python3 fold.py direct avatar_10.u64 --offset <offset from step 4> --most 300 --blocks ~/avatar_fold/blocks` decodes real recordings at 10 MS/s. These are long enough for whole blocks. Without `--most` it takes some minutes.
6. `python3 fold.py raw avatar_raw.u64 --blocks ~/avatar_fold/blocks` decodes the samples of the converters.

The recordings contain pieces of the video: do not publish them.

## Computed signals

`blocks make` and `--shift-b`, 24 blocks each, with antenna B 146 ns later than A. That is what the project wifi-sdr measured with an RTL8812BU. The computed channel has two echoes. The noise is given for each antenna.

| | 10 MS/s, 12 symbols | 10 MS/s, 8 symbols (12 blocks each) |
| --- | --- | --- |
| 2 bits per carrier | all blocks at 6 dB | none at 6 dB, all at 8 |
| 4 bits | all at 11 dB | 1 at 13 dB, all at 16 |
| 6 bits | all at 17 dB | none at 17 dB, all at 20 |

Lower levels were not tried with 12 symbols. All these recordings decode at 20 MS/s.

Other delays of antenna B, with 12 symbols, 2 bits at 14 dB / 4 bits at 20 dB / 6 bits at 28 dB:

| Delay | Blocks of 24 |
| --- | --- |
| 0 ns | 6 / 0 / 0 |
| 12 ns | 24 / 0 / 0 |
| 25, 50 and 146 ns | 24 / 24 / 24 |
| 100 ns | 4 / 0 / 0 |

The converters' samples, antenna A only, rounded to 8 bits: 48 of 48 blocks each with 2 bits at 11 dB, 4 bits at 16 and 20 dB, and 6 bits at 24 and 28 dB.

## Real VTX

27 December 2026, RTL8822BU on USB 2, VTX and VRX on the desk, 5735 MHz, 6 bits per carrier. The recordings lie anywhere in the frame, so most hold only a part of a block.

| | Complete blocks |
| --- | --- |
| 20 MS/s, both antennas, 8 symbols | 37 of 43 |
| Converters, antenna A only, 12 symbols | 104 of 115 |
| The same, 8 to 11 symbols | 145 of 201 |
| 10 MS/s, both antennas, half of the 20 MS/s samples or recorded so | 0 of 44 |
| Converters, with the beacon of the VRX in the recording | 6 of 49 |

The beacon of a VRX on the same desk is much stronger than the VTX. The ground station would not record it, as it sends the beacon itself.

- Both antennas are sampled at the same moment (2 ns apart), so the way with the filtered samples of both does not work with this adapter.
- The gain must follow the VTX and not the beacon. In a first recording it was 13 dB too low.

## All blocks over USB 2

A block has 12 symbols, and the decoder needs 8. The frame of 7163 us has four blocks, and 8 symbols are 819 us, which at 10 million words a second fill one half of the recorder's memory. `full` records four such pieces in every frame, each in the other half, and sends one half while the other is recorded. The tables of this section are from when the third piece was at the start of its block; now it has the last 8 symbols, like the fourth. That is 37 MB/s.

`full test`, 27 December 2026, RTL8822BU on USB 2 of a PC, noise only, 20 seconds each:

| | Lost halves |
| --- | --- |
| First run | 2 of 11167 |
| Second | 0 of 11169 |
| Third | 0 of 11169 |

With a VTX, and its VRX on:

```
full record 5735 C:/avatar "wsl -d Ubuntu -- /root/avatar_fold/pieces"
```

This sets the gain, finds when the VTX sends, moves the recordings to its blocks, records for 15 seconds, 550 MB, and prints how many blocks came through. The files are `C:/avatar_pieces.bin` and `C:/avatar_find.bin`. They contain pieces of the video.

The recording must start 4 to 9 us after the first symbol of a block, or a part of the first or the eighth symbol is missing. With a made-up timing it stayed between 4.3 and 8.3 us.

Computed pieces, both antennas, 160 blocks each: all complete with 6 bits per carrier at 24 and 20 dB and 4 bits at 16 and 13 dB. Lower levels were not tried.

- What still gets lost comes with moments in which USB takes nothing for 1 to 10 ms. Why is not known.
- A half takes about 1.6 ms to send. The last one of a frame is gone 7.16 ms after the start of the frame on average, and its memory is needed again after 8.4 ms.
- Of 8192 words, up to 9 on average are not written in time or were read wrongly.

### Real VTX

27 December 2026, RTL8822BU on USB 2 of a PC, VTX and VRX on the desk, 5735 MHz, 6 bits per carrier, 10 to 12 seconds each. All pieces were at their places, with 8 symbols.

| Level of antenna A / B | Complete blocks | Frames with all four |
| --- | --- | --- |
| 25 / 9, the same gain for both | 1145 of 6700 | 128 of 1676 |
| 29 / 9, the same gain for both | 4734 of 6696 | 819 of 1676 |
| 42 to 47 / 34 to 43, each its own gain | 4031 of 5582 | 740 of 1396 |
| 42 / 40, and Bluetooth switched off in Windows | 6674 of 6689 | 1663 of 1674 |

**Bluetooth must be off.** The adapter has a Bluetooth part, and when it is in use it disturbs the reception. In the third recording, 99.9 % of the pieces with a steady level were complete. The lost blocks were in pieces with a sudden drop of the level, on both antennas together, by 7 dB: for 3 to 6 ms about every 25 ms, and in between for 0.14 ms, 1.25 ms apart. That is twice the slot of Bluetooth.

## With our own beacons

```
link 5735 <ID of the goggles> <ID of the VTX> 20 C:/avatar
```

The VRX must be off. `link` sends a beacon in every frame that asks for new blocks, waits for the VTX for up to ten minutes and then receives for 20 seconds. It writes the video to `C:/avatar.h265` and seven seconds of pieces to `C:/avatar_pieces.bin`. The beacon is hidden in a Wi-Fi packet of 40 MHz, for which the adapter has to be tuned 10 MHz below the VTX. Computed pieces decode as well that way.

`link replay C:/avatar_pieces.bin 5735` puts such a file, or one of `full`, through the same decoder and joiner, as fast as it came from the adapter.

The tests of this section and the next ones were made with a copy of the decoder and a link of their own, before these became a part of the ground station. The last section has what the ground station's parts do.

Without a VTX, 27 December 2026, RTL8822BU:

- While the adapter sends, its converters stand still: all samples are the same. So a recording at the same time shows when a beacon leaves. All of them did, 35 us after the opening of the transmitter, and took 0.98 ms.
- They also did with the highest gain. The limit for the ground station's other recordings, `GainControl::kLeast`, is not needed with these.
- The pause of the recorder (bit 29 of register 0x808) also switches the OFDM part of the chip off. With the pause left on after the last piece, the beacons hung until the next recording began, and would have met the burst of the VTX.
- 1 to 5 of 1000 pieces get lost, about as many as without beacons at the same time.

With the VTX and without the VRX, the same day, 5735 MHz, on the desk, Bluetooth off: the video came 18 s after the start and in the third call of the VTX, which was switched on meanwhile. Then, for 20 seconds:

| | |
| --- | --- |
| Pictures per second | 55 to 60 |
| Video | 23 Mbit/s, 1920 x 1080 |
| Complete blocks | 98 % (3923 of 4000 in the seven seconds that were saved) |
| Beacons | one in every frame, none late; the VTX hears them at 7.5 dB |

The 77 incomplete blocks nearly all came in pairs, the first and the third of a frame or the second and the fourth, which are recorded into the same half of the memory. USB was still reading the piece before when the next recording over it began. The recorder then loses about one word in ten, and both pieces are damaged. Since then the third piece starts four symbols later, as the fourth one does. That is not tested with the VTX yet. Without it, `full` and `link` count what is too late:

| | Too late |
| --- | --- |
| First piece, at the old place of the third | 20 % |
| First piece, now | 0.1 % |
| Second piece | 2 to 9 % |

Not each of these damages a block: in the test with the VTX 1.5 % of the second pieces were incomplete. The fourth piece cannot start later. The next beacon must be uploaded while the third and the fourth piece are sent: at other times it delays the first two.

### Copying the end of the second piece

The chip has a copy engine, and the packet memory has room beside the two halves. The end of the second piece is copied there as soon as it is recorded, and sent from there, so USB is done with the recorder's memory earlier. Without a VTX, 11161 pieces in 20 seconds:

| | Second piece, before | Now |
| --- | --- | --- |
| Too late | 2 to 9 % | 0; 0.3 % with beacons and two changes of the gain in every frame |
| Its last packet from the recorder's memory, after the start of the frame | about 4010 us | 3905 us on average, 4127 at most; the limit is 4114 |

- **Two users of the same half of the memory at the same time damage each other's words**: the recorder, the copy engine and USB. The first version copied 16480 bytes, which takes 1 ms, and USB began to read the same half meanwhile. The last 6 % of the second piece came out with errors of 0.15 % of the power, and only 168 of about 3000 were complete in a test with a VTX, against 1000 of each of the others. Now 5760 bytes are copied, which takes 0.35 ms, while USB still sends the first piece from the other half.
- The counters of `full test` do not see such damage. The noise does: neighbouring samples are alike, and a damaged word breaks that. With 500 pieces a change of 1 in 10000 shows.
- The copy engine moves 17 MB/s. Several of its channels at once are not faster together.
- The chip's processor does not know `ori` with a long constant, although the assembler takes it: it only loads the constant.

### Beacons that miss their opening

With Bluetooth switched on in Windows, 0 to 17 beacons in 40 s did not leave when the transmitter opened, with no VTX around. Before one of them the noise in the recording dropped by 7 dB for a moment, as in the recordings above that were disturbed by Bluetooth. Switching off the check for a busy channel made no difference.

The missed beacon then waited in the adapter, and all that followed left a frame late. After about four minutes the packet memory was full, an upload broke off in the middle, and no beacon left any more. Now `link` uploads none while the one before still waits. With two uploaded at once on purpose, the next frame but one was right again. The count is printed as "missed"; with Bluetooth off it was 0 of 5684 beacons in one test with a VTX and 1 of 3987 in the next.

### Gain

In that test with a VTX the signal was 5 to 20 dB weaker than in the first one. It changed by up to 5 dB from one frame to the next, and by 10 dB within ten. The gain was set after every 200 pieces then, and 37 % of the pieces were 6 dB or more too low. Now it is set once in each frame, by the louder one of the last two frames, between the third piece and the next frame. Computed for the levels of that recording, that leaves 2 %. With a change in every frame, 1 frame in 325 still had the gain of the one before.

### Mirror image of the converters

The samples come from before the place where the chip corrects its two mixers. One part of a sample is 0.5 to 0.7 dB stronger than the other, and the angle between them is up to 3 degrees off. That adds a mirror image of the signal 30 dB below it on antenna A and 27 dB on B, the same at all frequencies, and the unfolding makes it stronger. `Unfolder` now measures this in each piece and takes it out. The same recordings before and after:

| | Noise of the points | Frames with all four blocks |
| --- | --- | --- |
| With the beacons of the VRX | -23.4 dB, now -24.0 | 1663 of 1674, now the same |
| First test with our own beacons | -22.3 dB, now -23.7 | 960 of about 1000, now 974 |
| Second, weak signal and damaged second pieces | -19.7 dB, now -21.1 | 79, now 503 |
| Third, 27 December 2026, with the copy in the chip | -19.9 dB, now -23.2 | 358, now 993 |

With 6 bits per carrier blocks begin to fail at -20 dB, so the third test swung between 6 and 60 pictures per second while it ran. Its recording gives 59.5 with the correction, 23.7 Mbit/s. The next test, with the correction running, is below. Why the image hurt more on some days than on others is not known. On computed signals without a mirror image nothing changes, except right at the limit: 84 in place of 93 of 160 blocks with 6 bits at 17 dB, as the measurement of one piece is not exact.

The third test also shows:

- The copy works: the second piece has no more noise at its end than anywhere else, and as many complete blocks as the others.
- With Bluetooth off, 5684 beacons left and none was late or missed.
- 309 of about 6700 second pieces still were sent too late, with the VTX and all decoders running.

The fourth test, the same day, with everything above, 20 seconds from the first full second of video on:

| | |
| --- | --- |
| Pictures per second | 55 to 61 in each second, 59 or more in 15 of the 20 |
| Video | 21 to 24 Mbit/s |
| Blocks | 203 of about 12000 lost, 1.7 % |
| Noise of the points | -21.7 to -23.6 dB |
| Beacons | 3987 sent, none late, one missed; the next one left as usual |
| Second pieces too late | 98 of about 4330 |

The signal moved a lot this time: the gain was changed up to 111 times a second, over a range of at least 14 to 16 dB on each antenna. In the seven seconds that were saved, 31 of the 39 incomplete pieces were in one fade of 60 ms, on both antennas. Nearly all lost blocks of the other weak seconds are spread evenly over the four pieces too, which speaks for fades and not for USB.

### With an RTL8812BU

All of the above was measured with an RTL8822BU. The RTL8812BU has the same radio chip but no Bluetooth. A TP-Link Archer T3U Plus on USB 2 of the same PC, 27 December 2026, without a VTX:

| | |
| --- | --- |
| `full test`, 20 s | 0 of 11161 pieces lost, 2 second pieces too late |
| `link`, 40 s, a beacon in every frame | 0 of 22347 pieces lost, 10 too late |
| Beacons | 4205 sent, none late or missed |
| Damaged samples | none found in 500 pieces of each kind |

Its converters have a mirror image too, here stronger on antenna A.

With the VTX and without the VRX, 5735 MHz, on the desk, 20 seconds:

| | |
| --- | --- |
| Pictures per second | 58 to 61 in each second |
| Video | 22 to 23.4 Mbit/s; all 1207 saved pictures decode |
| Blocks | 75 of about 12000 lost, 0.6 % |
| Frames with all four blocks | 1000 of 1000 in the seven seconds that were saved |
| Noise of the points | -22.2 to -23.8 dB |
| Beacons | 3987 sent, 1 late, none missed |
| Second pieces too late | 4 of about 4330 |

All but a few of the lost blocks were in the last five seconds, when the signal on antenna B had become more than 10 dB weaker.

### On the Oculus Go

For a rooted Android headset, with the NDK: the CMake options of [analog_stream](../analog_stream/README.md), then `full`, `link` and `libusb1.0.so` in one folder under `/data/local/tmp`, run as root with `LD_LIBRARY_PATH=.`. Close the GS first.

```
link usb 5735 <ID of the goggles> <ID of the VTX> 30
```

records and sends beacons, but does not decode. 27 December 2026, Archer T3U Plus, no VTX:

| | Pieces lost | Second pieces too late | Beacons missed |
| --- | --- | --- | --- |
| `full test`, 20 s | 0 of 11143 | 0 of about 2790 | |
| `link usb`, 40 s | 25 of 22337 | 305 of about 5580 | 0 of 4204 |
| `link usb`, 14 s | 9 of 7821 | 105 of about 1950 | 1 of 1612 |
| `link usb`, 14 s, all four cores busy | 5 of 7822 | 25 of about 1950 | 0 of 1611 |

So USB is fast enough, also with the processor busy. On the PC about as many late second pieces cost under 1 % of the blocks. Receiving and sending take about half of one core.

The first version of the unfolding made three Fourier transforms for each antenna and took 12.4 ms for a piece. No transform is needed: the early samples of the words already are every other sample at 20 MS/s, and a filter makes the ones between them out of 24 early and 24 late neighbours. What it does wrong is 43 dB below the signal. With the vector instructions that takes 1.2 million cycles in place of 16 million. The recordings above decode as before, the weak one a little better: 537 whole frames, before 503. On the PC, unfolding and decoding take 0.8 ms for a piece in place of 2.

What a piece with 6 bits per carrier takes on one core of the Go, which ran at 1.13 to 1.29 GHz (1.59 at most):

| | Time | Cores for all 558 pieces of a second |
| --- | --- | --- |
| Unfolding | 1.1 to 1.6 ms | 0.6 to 0.9 |
| Decoder of the ground station | 7 to 8 ms | 3.9 to 4.6 |
| USB and beacons | | 0.5 |

So all blocks were too much for its four cores with this decoder. A recording at the speed of the air, without USB:

| | Decoded |
| --- | --- |
| All pieces | 1316 of 2000 |
| Every second frame | 992 of 1000, with 1.9 cores; the rest at the start |
| Every second frame, while `link usb` records and sends | 931 and 952 of 1000 |

The time of the decoder is spread over many steps: correcting the code words 18 %, equalizing 11 %, taking out the neighbours of the carriers 11 %, changing the rate 8 %, the Fourier transform 4 %.

### All blocks on the Oculus Go

A faster decoder takes 3.85 million cycles for a piece with unfolding, in place of 10.2 million: 3.6 ms in place of 9. It is the one of the ground station now, see `RecordingDecoder::decodePiece()` and `Unfolder`. What changed:

| | Million cycles before | After |
| --- | --- | --- |
| Unfolding and the change of the rate | 1.9 | 0.9 |
| Channel: the pilots alone first; the two rounds of refining only for a block that does not come out right | 2.3 less than before | |
| Error correction: bits that are not sure count as missing and are filled in with plain logic, for all 48 words at once. That is enough for 41 of 48 words; only the others take the old way, one by one | 2.1 | 0.9 |
| Search for symbols and pilots only around the place of the last piece of the same kind | 0.5 | 0.15 |

- On this processor reading a register of 128 bits takes 1.4 cycles, most instructions 0.6 and a multiplication 1. So the filters use 16-bit numbers, eight in a register, and use each one that was read several times. Moving the data of the error correction closer together gained nothing.
- The filter that changes the rate has 8 values in place of 16. What counts is that nothing comes out at wrong frequencies; that the edges of the band get 1.2 dB weaker looks like a part of the channel.
- With twice as large 16-bit numbers, interference went over their end and a weak signal lost 1 % of its blocks more.

Whole recordings, blocks of 4000 each:

| | Before | After |
| --- | --- | --- |
| Good signal, four recordings | 3955, 3987, 3946, 4000 | 3951, 3989, 3954, 4000 |
| Weak signal | 3162 | 3131 |

On the Go, a recording with a good signal at the speed of the air: all 2000 pieces need 1.5 of the four cores. 53 to 117 are left out in the first 0.1 to 0.25 seconds, while the tables are computed and the signal is searched, none after that; every piece that was taken came out right but for a few. With `link usb` recording and sending beside it, at 1.13 GHz: 83 to 92 of 2000 left out, nearly all at the start, 358 in the run during which the adapter was started; 17 of 14499 pieces lost over USB, 2 of 2602 beacons missed.

### With a real VTX on the Oculus Go

All blocks in the app with the RTL8812BU, picture and OSD on the display, 28 December 2026, 10 seconds each:

| | Blocks | Lost | Left out | Beacons late | Pictures per second | Mbit/s |
| --- | --- | --- | --- | --- | --- | --- |
| First version | | 10 to 30 % | | 118 to 330 | 39 to 54 | 14 to 24 |
| Now | 5578 | 15 | 0 | 0 | 60 | 24.3 |
| | 5582 | 8 | 0 | 0 | 60 | 24.6 |
| | 5650 | 2 | 0 | 0 | 60 | 24.6 |
| | 5586 | 3 | 0 | 0 | 60 | 24.6 |

A piece takes 4.4 ms of one of the four decoding threads there. When something else took the processor, it changed to 16 Mbit/s and back after 8 seconds. What was wrong before, each found with a test that showed it with and without:

- **The beacons stopped after 2 to 3 seconds.** Their packets reached into the 64 KB of the packet memory where the chip copies the end of the second piece. They have the first 64 KB alone now.
- **The gain swung from one end to the other**, and up to a second of video was lost each time. A new gain takes effect 3 to 5 frames after the piece that asked for it when the headset is busy, and until then the same change was ordered again. `PieceGain` now counts each piece with the gain it was recorded with. Outside of those swings, all but 2 of about 3800 blocks of the recording were complete.
- **6 % of the blocks were damaged, only in the app.** A beacon of about 17 KB goes to the adapter over the same USB. When that began too late in the frame, the first two pieces were not sent before the recorder wrote over them. `link` with real-time priority was always on time and did not show it; without, 118 of 700 second pieces were too late in 5 seconds, and none without beacons. `BeaconSchedule` now keeps the uploads out of that part of the frame, and holds one beacon in stock.
- **The threads for USB and the beacons waited for up to 90 ms** behind the decoders with priority -8. With -19, the most an app gets, 0 to 16 beacons are late in 10 seconds with all cores busy, before 60 to 144.

The VTX follows the modulation that a beacon asks for (byte 7 of the message) at once and without a break in the picture. `link` with a list of them as its last argument tries that:

| Asked for | Bits per carrier | Mbit/s | Needs, computed |
| --- | --- | --- | --- |
| 4 | 6 | 23.5 | 18.5 dB |
| 3 | 4 | 15.7 | 11 dB |
| 2 | 2 | 7.9 | 6 dB |
| 0, 1, 5, 6 | no video | | |

`VideoRate` chooses between these three and 2 again with each block sent three times, by the blocks that fail, the pieces left out, the quality of the signal and how busy the threads are.

Asked for repeats, a VTX V2 1S did this on 28 December 2026, 7 seconds each, with 22 dB and modulation 2:

| New blocks | In the other frames | Video | Pictures per second | |
| --- | --- | --- | --- | --- |
| every frame | | 8.2 Mbit/s | 60 | |
| every 2nd | request for the same blocks | 4.2 Mbit/s | 30 | The VTX takes the link for a perfect one and goes on making 8 Mbit/s |
| every 3rd | request in the last one | 1.6 Mbit/s | 60 | |

**In the last one, every third frame was far too loud, whatever the gain**: always the frame after one without a beacon. `realtek_pieces.S` resets the baseband in every frame, and after that the receiver has a high gain of its own, until a packet was sent or the index in the gain register changes. While a beacon left in every frame, nobody saw it. The program now changes the index and puts it back after the reset, 5 us later, as antenna A ignored it right after the reset. `full gain` shows it without a VTX. Level of the noise at antenna A and B:

| Gain index | Before | Now |
| --- | --- | --- |
| 0x1c | 15.1 / 15.3 | 11.1 / 9.9 |
| 0x28 | 15.1 / 15.3 | 2.8 / 2.5 |
| 0x34 | 15.1 / 15.3 | 0.9 / 0.8 |
| 0x54 | 15.1 / 15.3 | 0.5 / 0.6 |

With the antennas in foil, 28 December 2026: 8 Mbit/s, 70 to 1427 blocks lost and up to 920 pieces left out in 10 seconds of about 5600, 5 to 7 ms for a piece. Two things were wrong:

- **The gain stopped at 0x28**, and was there on both antennas. The noise from the antenna was smaller than that of the converters then, which costs about 4 dB. It goes to 0x1c now, the highest gain of the adapter. The beacons still leave on time: 3 late and 4 missed of 1603.
- **Every block that could not be read was tried with two other modulations as well.** Now those get a turn only from time to time, unless the VTX was asked for them. With computed pieces of 2 bits and 5 dB, where 123 of 400 cannot be read, a piece takes 1.7 ms of a core of the PC in place of 1.95, and the same blocks come out right.

The same test with both changes, the foil not in exactly the same place, 10 seconds each:

| Signal at antenna A / B | Video | Blocks lost of about 5600 | Pictures per second |
| --- | --- | --- | --- |
| -46 / -49 dBm, no foil | 24.4 Mbit/s | | 60 |
| -71 / -77 dBm | 8.2 Mbit/s | 0 to 10 | 60 |
| -77 / -83 dBm | | 645 | 18 |
| below about -80 / -86 dBm | none | | |

Without a VTX the level of the pieces is that of the noise: with gain 0x1c the strength is 15.2 at antenna A and 14.1 at B, which must be about -92 dBm: -98 dBm in 40 MHz, and about 6 dB that the adapter adds. The dBm in the status line come from that. The recordings at 20 MS/s gave 14.7 and 14.1 for -95 dBm in 20 MHz.

`link` read the size of the packet memory before the recorder had shared it out. On the Go that took all beacons for missed; now it waits for the first piece.

### Beacons that stay in the adapter

28 December 2026, on the Go. After a restart of the VTX there was sometimes no video for minutes. The adapter went on recording and took new beacons, but the first two stayed in its packet memory and none left: every few minutes for some seconds, once for five minutes and once for twelve.

- Bit 0 of register 0x0f58 tells when the OFDM part believes that it receives something. It did in 1.6 to 15 % of all looks, although the packet detection is off (bit 1 of 0x0838) and there was no VTX. Nearly all of these receptions began right where the recorder goes on after a pause (bit 29 of 0x0808): 0.5, 2.1 and 3.4 ms after the start of the frame. **The pause stops the OFDM part in the middle of its work, and what it finds when it goes on looks like a packet.** Usually the next pause ends that. When it does not, the beacons wait.
- It is not the check for a busy channel, not the wait that other packets ask for (0x0650), and not the grant between Bluetooth and Wi-Fi. All of those were as always.
- Resetting the baseband (bit 0 of register 0x0002) from the computer freed the adapter at once in 16 of 17 cases; the last one took several resets. Switching the packet detection on for a moment did only when it took 6 ms.
- Now the program in the adapter does that in every frame after the last piece, still during the pause, and lets the OFDM part go on within the reset. The receptions are down to 0.1 % of the looks, with none at the opening for the beacons.
- The chip's processor has the registers below 0x0100 at 0xb8600000, not at 0xb8640000 like the others. Two versions of the reset that wrote to the wrong place did nothing, and there was no error.
- Reading registers all the time from the computer delays the pieces: 500 to 2000 of 5590 are damaged in 10 seconds then, in place of about 10. Compare versions without it.

For twelve minutes without a VTX, 73794 beacons left on time, 15 a frame late, and 32 were missed, never more than 4 in ten seconds. The ten minutes with the version before had three hold-ups of 100 to 300 beacons, and that one already switched the packet detection for a moment in every frame. The recordings are as good as before: 8 to 21 of 5590 pieces damaged in ten seconds, and the same level of noise.

With a VTX that was just switched on, the video came by itself: 60 pictures per second and up to 24 Mbit/s, and of about 1400 beacons in ten seconds none was missed most of the time. That was one start only.

This may also be what held the beacons back with Bluetooth switched on, see above. That is not tested.

The same evening, on the Raspberry Pi 4 without a VTX, 8 to 27 % of the beacons still stayed in the adapter at 5735 MHz, and none at 5839 MHz: a busy Wi-Fi network was near the first one. The receiver finds the next packet right after the reset. Runs of 8 to 12 seconds, in turns:

| | Beacons held back |
| --- | --- |
| As before | 76 to 355 of 915 to 1334 |
| The check for a busy channel off, bits 14 and 15 of register 0x0520 | as many |
| Another reset, right before the gate opens | as many |
| No receive antennas (lowest byte of 0x0808) from the reset until the gate shuts | 0, in every run |

- The antennas come back when the gate shuts. When they came back only with the next recording, the level was far too low.
- The gain has to be set again at the same time. Without that, the 25 % of the frames without a beacon had 14.4 in place of 18.4 at antenna A and 15.0 in place of 13.0 at B. With it, the levels of all four pieces are the same as before, also in their first microseconds.
- Another adapter on the same channel with the same IDs spoils such a test, and its own as well. Use made-up IDs when no VTX is needed.

## The ground station's receiver

`link replay` with four recordings of `link`, 4000 pieces each, 27 December 2026, on the PC:

| | Blocks | Lost | Pictures per second | Mbit/s |
| --- | --- | --- | --- | --- |
| First test with our own beacons | 3951 | 50 | 58.5 | 23.3 |
| Third | 3989 | 11 | 59.5 | 23.7 |
| Fourth | 3954 | 47 | 59.5 | 23.2 |
| With the RTL8812BU | 4000 | 0 | 59.7 | 23.3 |

None was left out, and a piece takes 0.5 to 0.7 ms. The recording with the weak signal has 3119 blocks and 871 lost.

With the RTL8812BU and beacons, without a VTX, `link usb` for 40 seconds: 5 of 22348 pieces lost, 13 second pieces too late, 4200 beacons sent, 3 late and 2 missed. Another program must not keep the PC busy meanwhile: during a build and unit tests on all cores, up to a third of the beacons were late or missed.

## Blocks lost with a good signal

28 December 2026, in the app on the Oculus Go, 20 to 22 dB: 0 to 48 of 5600 blocks were lost in 10 seconds, also with modulation 2, which needs 8 dB, and the modulation changed every few seconds. There were two reasons.

**Beacons that were uploaded at a bad time.** While the modulation stayed the same, 160 blocks were lost and USB sent 206 pieces too late. With the uploads at random places in the frame, without a VTX:

| Start of the upload after the opening | Second pieces too late |
| --- | --- |
| -1.6 ms to 1.2 ms | 2 of about 1740, with the usual timing |
| 1.4 to 1.9 ms | 2 to 4 % |
| 2.0 ms | 28 % |
| 2.2 ms | 86 % |
| 2.4 to 4.2 ms | all |

`BeaconSchedule` allowed them until 1.9 ms, and more than half of them started after 1.4 ms: as soon as the beacon before had left. Now they wait for the time before the next opening. In 5 minutes without a VTX one piece was too late, before 5 to 18 in 10 seconds. `link` did not show it, as its thread is more punctual.

**Decoders that fell behind.** With the whole video the four cores have 0 to 4 % of their time left. In one burst a thread of Android took half a core for 0.7 s, more than 24 pieces waited, and the others were left out. The threads also handed the video to the codec, which took 20 to 90 % of the time of one of them. Now that has a thread of its own, up to 56 pieces can wait, and `VideoRate` asks for less video when 24 do, before one is lost.

| 10 seconds each, VTX on, without the first ones after the start | Blocks lost | Left out | Mbit/s |
| --- | --- | --- | --- |
| Before, 19 to 22 dB | 0 to 48 | 0 to 28 | 8 to 24, changing |
| Now, 22 to 23 dB, 100 seconds | 0 to 6, together 21 of 55400 | 0 | 24 for 80 seconds, then 16 to 24 |

## Pictures that are never seen

The Oculus Go received 60 pictures per second, but showed 42 to 57 of them at 72 Hz. In recordings, the pictures come from the air evenly, 14 to 20 ms apart. In the headset, the way through the decoders and the codec takes 8 to 16 ms for most pictures and more than 44 ms for some, so two pictures can come within one refresh. The compositor then takes only the newer one.

`PictureSpacer` holds such a picture until a refresh after the one before. Switched on and off every 10 seconds, with the VTX on, 5 periods each:

| | Shown of 60 | Held on average |
| --- | --- | --- |
| At once | 49.8 | 0 |
| Spaced | 57.3 | 2 ms |

What is left depends on heat: in another run, 56 to 59 were shown in the first minute, then 49 to 51. The time for each piece rose from 4.7 to 6.3 ms, although the clock still read 1.59 GHz. After the run the processor was at 97 to 101 °C, and its hardware limiter (`LLM_cp10`, `LLM_cp11`) was active at times. The priority of the piece decoders (-4, 0 or 4; the codec's threads have -2) made no difference.

## Less work for the processor

28 December 2026. As heat is the limit, every cycle counts, also of threads that seem to have time.

**The decoder** takes 3.3 million cycles for a piece of a good recording in place of 4.4 million, with exactly the same video:

- The error correction that fills in unsure bits works on 16 words at once instead of 48. More did not fit into the first cache of 32 KB, and all had to wait for the slowest word. The order of the checks was chosen by trying, and bits up to a strength of 4 instead of 3 count as unsure.
- The Fourier transform of a symbol (`SymbolFft`) is made for the processor's caches: eight parts of 256 samples, four of them side by side. It turns the signal back by its frequency error in its first step, which took a pass of its own before.
- The bits go from the points straight into the memory of the error correction. Before, they were sorted twice.
- The weights of the points are computed for four carriers at once, and the unfolding uses each value that was read more than once.

Reading and writing memory is what costs time on this processor (a load or store of 128 bits takes one cycle, simple logic half of one). Changes that only saved instructions brought nothing.

Weaker signals were compared with noise added to six recordings, 172800 blocks in total: the new decoder reads 0.07 % fewer.

**The other threads.** The USB thread was woken again and again while a piece came in. It rests for 1.4 ms after each piece now, as the next one cannot come earlier: 474 to 273 MHz. The thread that collects the pieces looked for changed settings each time, now every 50 ms: about 120 to 89 MHz.

With the VTX on, 22 to 23 dB, in the app on the Oculus Go:

| 10 seconds each | Before | Now, 150 seconds |
| --- | --- | --- |
| Time for a piece | 4.7 ms, after a minute 6.3 | 2.7 to 3.3 ms, also at the end |
| Shown of 60 pictures | 56 to 59, after a minute 49 to 51 | 59 to 61, once 53 |
| Blocks lost, of about 5600 | 0 to 6 | 0 to 10 |

The hottest sensor of the processor read 72 °C at the end. `VideoRate` left 24 Mbit/s four times for 6 to 13 seconds, although the signal was strong.

## Less video for a hold-up of the processor

The measuring itself caused those four: each command with root rights makes the root tool start a Java program on the headset, and that took all cores for up to 0.1 s. More than 24 pieces waited, and `VideoRate` asked for less video. Without any measuring it happened once in 2.5 minutes, for a reason that Android did not log: the threads stood still for about 0.2 s, and 56 pieces were left out.

Less video does not help with that any more. A piece takes 2.7 ms with modulation 2 and 3.1 ms with 4, and the hold-up is over before the VTX changes anything. Now up to 140 pieces, 250 ms, can wait instead of 56, and `VideoRate` only asks for less when the threads do not catch up for 0.3 s or when the signal is too weak.

With the VTX on for three minutes and nothing else done on the headset: at most 14 pieces waited after the start, none was left out, and 24 Mbit/s stayed for the last two minutes. Twice before that, lost blocks made it 16 Mbit/s for 6 and 12 seconds, while the headset was picked up and put on and the signal changed by 13 dB. A long hold-up did not happen, so that part is only tested on the PC.

For measurements with the VTX on: no `su`, and read the log afterwards.

## The first seconds

When the VTX is switched on, it answers for about 1.5 s before it sends video. In an answer nearly all carriers have the same value, so there is nothing to read, but the decoder tried it as video with every modulation. That took 7.2 ms for a piece on the Oculus Go, as much as four threads have. When the video began, up to 140 pieces waited, about 300 had been left out, and 84 of the first blocks were lost.

The answers are easy to tell apart. The mean of the squares of the points, divided by the mean of their squared sizes, is 0.73 to 0.86 in a real answer and at most 0.05 in video, as its bits are scrambled. The decoder now stops there: 3.0 ms.

Three starts of the VTX with that, in the app:

| | Before | Now |
| --- | --- | --- |
| Most pieces that waited in the period of the start | 140 | 9, 17 and 9 |
| Blocks lost in it | 84 | 12, 0 and 9 |

In the second start 1095 pieces were left out and 25 beacons were late before the video began, as while the signal is searched for only four pieces may wait. Nothing of the picture is lost by that.

## Not known yet

- How `full` does on a Raspberry Pi 4, whose USB is slower.
- Whether Bluetooth also was the reason why about one block in ten failed in the recordings before, also at 20 MS/s.
- Range: a weak signal was only computed.
- How the RTL8812EU does on the Raspberry Pi 4, and with a weak signal.

## RTL8812EU: samples of the converters

28 December 2026, snapshots only. All 64 inputs of the analyzer (register 0x1ce4, bits 0-5) were tried. There is no input 11 as on the RTL8822B, but:

- Input 16 gives antenna A, input 17 antenna B. A word has two samples of this one antenna with 10 bits each: I in bits 0-9, Q in 10-19, and those of the second sample in 32-41 and 42-51.
- The second sample is 6.25 ns after the first: 5.95 to 6.51 ns measured with Wi-Fi signals at 40 MS/s. At 10 MS/s the pair is the same: the noise correlates by 0.966 instead of 0.969, a signal beside the centre has a phase of 9.2 instead of 9.9 degrees.
- The upper 4 bits of the second Q are wrong in 1 to 3 % of the words at 10 MS/s, as if from another moment: the value is then off by 64. The multiple of 64 that is nearest to the first Q repairs it, as long as the two differ by less than 32, so the level must not be too high.
- Only one antenna is recorded at a time. Input 10 has both, 8 bits, but only one sample of each.
- Filtered samples of both antennas at 10 MS/s are no way out: antenna B is 400 to 410 ns ahead there. With 400 ns no computed block was right, as the two frequencies then look alike to both antennas.
- The timing setting of the analyzer (register 0x1ce4, bits 6 and 7) does not change the wrong values.

With a real VTX, 5735 MHz, 6 bits per carrier, VRX on, recordings of 1.6 ms from one antenna, separated as in `fold.py raw`:

| Strength of the signal, of 512 | Complete blocks with 8 to 12 symbols |
| --- | --- |
| 30 to 90 | 135 of 155, without the repair 0 |
| 20 | 5 of 51 |
| 10 | 0 of 48 |
| 116 and more | 0 of 156 |

Pieces of 0.82 ms, which is what fits through USB 2, cut out of 48 recordings with a whole block: only 18 gave the block. The converter's own noise is about 0.8 of 512 for each axis, and undoing the overlap makes it 14 dB stronger. A stronger signal would help, but then the repair takes the wrong multiple of 64.

Computed pieces of 8 symbols with this noise and 2.5 % wrong values, 48 for each case, one antenna:

| Strength of the signal | 4 bits per carrier (16 Mbit/s), 18 to 30 dB at the antenna | 6 bits (24 Mbit/s) |
| --- | --- | --- |
| 35 and 50 | all | none |
| 75, a value is only repaired when that is more likely than not | all | 0 or 1 |
| 100, no wrong values at all | all | all from 24 dB |

So 16 Mbit/s should work and 24 not, unless somebody finds a better repair. The next section confirms that.

## RTL8812EU: all blocks

28 December 2026. `realtek_pieces.S` now is for both chips. `full` and `link` take either adapter. What is different with the RTL8822E:

- The recorder is paused with bit 23 of register 0x1cf4, and goes on at the next word. The receiver stays on.
- No copy of the end of the second piece is needed: USB has sent all of it 3.73 ms after the start of the frame, and the fourth piece writes there from 4.11 ms on.
- The chip's processor does not know `zeh`. A program with it hangs, and the driver cannot start the chip afterwards until it is unplugged.
- **Beacons at a high gain.** With an index below about 0x28 at either antenna, the receiver takes its own noise for a packet, and nothing is ever sent. The bits that switch this check off did not help. So the program sets the lowest gain after the last piece and resets the receiver, and sets the wanted gain and antenna 100 us before the next frame. The ground station writes these to registers 0x1f8 and 0x1fc.
- Bit 3 of register 0x550 must be off, or 1 of 14 beacons leaves late: 261 of 3904 were missed, then 4.
- **The other antenna.** Between the second and the third piece the program records 16 words of the antenna that is not in use, and sends them with the third piece. They are there in 98 % of the frames. `AntennaChoice` changes the antenna when the other one is 2 dB stronger for some time.

Without a VTX, on USB 2 of a PC: `full test`, 60 s, 0 of 33286 pieces lost, 1 too late. `link usb`, 15 s: 1 of 8124 pieces lost, 1675 beacons, none missed.

With the VTX, the VRX off, 5735 MHz, on the desk, beacons with the lowest power:

| | 16 Mbit/s, 35 s | 24 Mbit/s asked for, 30 s |
| --- | --- | --- |
| Pictures per second | 59 to 61 | 24 to 62 |
| Blocks lost | 8 of about 20000, all in one hold-up of USB | about 12 % |
| Signal quality | 17.7 to 18.6 dB | 19.3 to 20.2 dB |
| Video | 15.7 to 16.0 Mbit/s | 1.3 to 5 Mbit/s; why the VTX sent so little is not known |

In a first test 38 blocks were lost 21 s after the video came, the ground station asked for the least video, and for 16 Mbit/s again 9 s later. At that time a second adapter was sending beacons with the same IDs on the same channel, by mistake, which probably was the reason. In all these tests antenna B was 1 to 7 dB stronger and in use nearly all the time.

In the app on the Oculus Go, the same day, 50 seconds after the start of the video:

| | |
| --- | --- |
| Pictures per second | 60 received, 59 to 60 shown |
| Video | 16.0 Mbit/s |
| Blocks | 0 of 27950 lost |
| Beacons | 6987 sent, none late or missed; the VTX hears them at 7.1 to 7.5 dB |
| Pieces too late | 3 |
| Processor | 1.5 to 1.7 ms for a piece; the whole app takes 1.2 cores |

At the start 159 blocks were lost: the VTX begins with 6 bits per carrier, before it does what the beacons ask for. The ground station then asks for the least video for the first 3 seconds.

### On the Raspberry Pi 4

Two recordings of 4000 pieces from a real VTX, replayed at the speed of the reception with four threads at 1500 MHz. Processor time for each:

| Step | 2 bits per carrier | 4 bits per carrier |
|---|---|---|
| As on the Oculus Go | 24.0 s | 27.1 s |
| No clearing of memory that is written anyway | 19.0 s | 22.2 s |
| Unfolding in chunks of 256 words, results in 16 bits | 14.6 s | 16.2 s |
| Each symbol from its samples to its points at once | 12.7 s | 14.8 s |
| One antenna alone where that is enough | 9.6 s | 11.9 s |

The memory was the limit, not the calculations: with one thread a piece took 2.6 ms, with four at the same time 4.6 ms. The four cores share 1 MB of cache, and each thread had 260 KB of spectra and 170 KB of points between the steps.

One antenna alone is tried first, the one that worked last. When a block is not complete with it, both are used, and when both fail together, one alone is tried. Of 7500 pieces in five recordings, all that were complete before still are, and 31 more. Every eighth piece takes both in any case, to measure the quality.

The packets for the beacons took 7.6 ms each, longer than a frame. That does not matter for those that are made before, but a message for the VTX consists of several new ones in a row: all of them were late, and the VTX never got a setting. The filter, the turn and the best fit are one matrix now, and a packet takes 2.8 ms. It is the same to the last bit.
