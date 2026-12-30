# Analog video over USB: PC test

Streams the receiver's samples of an RTL8812BU, RTL8822BU or RTL8812EU without gaps at 5 MS/s, which fits into USB 2, and decodes analog video from them. It runs the streaming and the decoder of the ground station's [Analog](/doc/analog.md) mode without the ground station.

## Files

| File | Purpose |
| --- | --- |
| `main.cpp` | Tests the transport, records, decodes live. |
| `decode.py` | Makes pictures from a recording. Needs `numpy` and `pillow`. NTSC only. The reference for the quality of the black and white picture. |
| `decoder_bench.cpp` | Runs the real-time decoder over a recording and measures its processor time. |
| `recording_reader.h` | Reads recordings of `analog_stream` and the `.iq` files of the ground station. |

Shared with the ground station:

| File | Purpose |
| --- | --- |
| `components_gs/android_shared/cpp/realtek_iq_stream.h`, `.cpp` | Loads the program into the adapter and receives the samples. |
| `components_gs/android_shared/cpp/realtek_stream.S` | Program for the adapter's own processor, for both chips. Loaded into its RAM only; unplugging the adapter removes it. |
| `components_gs/android_shared/cpp/realtek_stream_assemble.sh` | Makes `realtek_stream_8822b.inc` and `realtek_stream_8822e.inc` from it. Needs `binutils-mipsel-linux-gnu` and `xxd` (Ubuntu / WSL). |
| `components_gs/shared/gs_analog_decoder.h`, `.cpp` | Real-time decoder, black and white or color: 320x240 for NTSC, 384x288 for PAL. |

## Build

Windows needs [libusb](https://github.com/libusb/libusb/releases) 1.0.30 or newer, unpacked; `include/libusb.h` must also be at `include/libusb-1.0/libusb.h`. In a Visual Studio x64 prompt:

```
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DLIBUSB_ROOT=<libusb folder>
cmake --build build
```

For a rooted Android headset (tested on the Oculus Go), with the NDK:

```
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-24 -DANDROID_STL=c++_static -DCMAKE_TOOLCHAIN_FILE=<ndk>/build/cmake/android.toolchain.cmake
```

Copy `analog_stream` and `components_gs/android_shared/third_party/prebuilt/arm64-v8a/libusb1.0.so` to one folder under `/data/local/tmp` and run it there as root with `LD_LIBRARY_PATH=.`. Close the GS first: it holds the adapter. The recording is kept in memory, 40 MB per second.

## Use

```
analog_stream test
analog_stream record 164 0.6 camera.bin
python decode.py camera.bin camera
```

```
analog_stream live 164 300 field
```

`live` receives and decodes at the same time for 300 seconds, prints a line every 10 seconds and at the end writes one picture of each as `field_<n>.ppm`.

`test` needs no camera. It sends a known pattern as fast as possible, compares every byte and prints the speed: 5 MS/s needs 40.0 MB/s. A Raspberry Pi 4 reaches 40.5.

`record` also prints how long the sending of a bank takes. It has to be over within the bank time of 1638 us, or samples get lost: "banks not sent in time" should be few.

`live` can take two more arguments after the gain index: the source (4 for both antennas) and the rate, 4 for 5 MS/s or 3 for 10 MS/s: `analog_stream live 164 20 field 0x38 4 3`. 10 MS/s need USB 3, see [below](#10-mss-over-usb-3).

`record` takes a Wi-Fi channel number. Tune 5 MHz beside the camera, 164 for A3 (5825 MHz): the receiver is blind at the exact centre, which shows as speckles at one brightness. The fifth argument is the gain index, a higher number is a lower gain. Too much gain shows as a fine ripple.

`decode.py` writes `camera_bw.png` and `camera_colour.png`.

```
decoder_bench camera.bin 20 field color
```

`decoder_bench` decodes the recording 20 times, prints the processor time and writes the fields of the first round as `field_<n>.ppm`, or nothing with `-` in place of `field`. Without `color` the decoder works in black and white. A `2` after that lets the decoder draw on a second thread, as in the ground station on Linux, and a `3` gives it a third one, as with *Detail: High*; it then prints the time of those threads too. It needs no adapter, so on a headset the GS may keep running.

It also takes the `.iq` files of the ground station's test recording and then prints how they were received: lost blocks, the range of the gain, and how long both antennas were used. The format is in `components_gs/shared/gs_analog_sample_file.h`. `decode.py` does not read them.

## How it works

- The chip takes every 16th sample without filtering, so each is still a true phase of the FM signal, but the frequency between two samples is only known modulo 5 MHz. Black to white is about as much.
- The antennas get different receive filters, which delays one by about 175 ns. That splits each 200 ns into two unequal steps, and their difference tells the right multiple of 5 MHz.
- The real-time decoder takes the picture and the sync from the mean of both antennas, weighted line by line by their signal to noise ratio: an antenna that fades drops out by itself. With only one good antenna the time between the two tells nothing, and the multiple of 5 MHz follows from the jumps in the brightness, the line above and the last picture. `decode.py` takes the picture from antenna A only.
- Echoes from walls and people change the time between the antennas, differently for each frequency: with a real camera from 175 to 211 ns within a few fields. Beyond 200 ns black and white change places. So the real-time decoder learns while it receives what the echoes add, as a curve over the frequency (a Kalman filter with three numbers). The sync pulse and the black level teach it in every line, because their frequencies are known; the decoded picture teaches it the brighter levels with little weight, because decisions may be wrong. The filter knows how sure it is at each frequency, and the remaining misfit is measured: the less sure, the less the time between the antennas counts. No limit is set for a certain signal. In a deep fade the phase of an antenna points anywhere and teaches nothing.
- No camera sends anything much darker than black or brighter than white. White of the tested PAL camera is 4.2 MHz above black and looks like 0.8 MHz below it, so a price for such levels tells the two apart with a single antenna. In raw recordings at 25 to 27 dB with one antenna in a fade, whole letters of the OSD had turned dark without it, and none with it. It does not help where white is about 5 MHz above black, as with the tested NTSC camera (sync pulse 2.1 MHz deep instead of 1.8).
- Not used yet: the receive filters and echoes make the strength depend on the frequency. With the PAL camera white is 3 to 7 dB weaker than black at antenna B, with 0.3 dB of scatter in a sample.
- The vertical sync is found by its shape: five half lines in PAL, six in NTSC, that are low for most of their time. The sync level looks like a grey 5 MHz higher, and with echoes a single half line may not tell the two apart, which made the picture jump by a row. So the time between the antennas is only used for all of them together, to exclude a grey area.
- The sync pulse is measured from its inside to its edge and by its own level. The OSD of the tested PAL camera writes a letter into the gap before the pulse, where white looks like a low level too: that moved this row by 3 pixels. And the camera lets its black level drift by about 0.1 MHz within a field, which bent the rows at the top by 1.6 pixels. Now all rows are within 0.13 pixels of an even line rate.
- The camera's second field lies half a row lower, as it should, but the OSD writes the same rows into both. So no fixed shift stops the picture and the letters from nodding, 25 times a second. The mean of the last two fields does, and is shown where nothing moves; where something moves only the new field is shown.
- The color carrier (3.58 MHz in NTSC, 4.43 MHz in PAL) is above half the sample rate, so each antenna alone sees it at 1.42 or 0.57 MHz, mixed with the brightness. The uneven times of the two antennas tell them apart: `decode.py` shifts it back at the true sample times, the real-time decoder uses a filter over the samples of both that passes the carrier and stops the brightness. While one antenna is in a fade the filter leans on the other, as far as it can without coloured edges at the letters.
- The color burst lies on black, so no brightness has to be kept out there and each antenna alone can measure it. With one antenna in a fade this gives a burst about 30 times stronger against the noise than the filter for the picture. So the decoder follows the carrier of a signal whose color is far below the noise in a single line, and averaging brings the color out.
- Echoes make the carrier weaker, stronger or turned at one antenna, and the filter above, which works with the small difference between the two, turns that into much too strong or too weak color. So the decoder measures the burst of each antenna by itself, makes the filter for these carriers and compares the color to what the filter leaves of them. The learned echo curve above must not be used for the color: after somebody has walked by it can stay wrong for half a minute. The brightness does not suffer from that, but all letters got bright pink and green edges, on both receivers. Short pieces of a recording do not show it, because the curve starts anew in each.
- What an echo lets through from the brightness is measured at each place of the picture: real color is alike in neighboring rows, but brightness that got through the filter changes its sign from row to row. The difference of the rows gets the same means over the fields as the color itself, and color that is not clearly stronger than it is held back. Five places in five rows decide together, and none counts as having less noise than the rows around have on average: when one place decided alone, some noise passed by chance, as bright streaks while an antenna was in a deep fade. Nothing in that is set for a certain receiver or signal.
- The bursts of both antennas have to be measured at the same time: with the samples of antenna B that come 175 ns later the end of the burst was in one window only, and equal antennas looked 0.7 to 0.95 times different.
- The real-time decoder takes the carrier out of the brightness again and averages the color with the neighbouring rows and, where nothing moves, over the fields. It computes the noise of the color from the noise of the antennas: with little noise the mean goes over about five fields, with much noise over about 33, and the color gets coarser. A single field whose burst is lost in the noise does not end the color: the mean of the fields before stays, and the color fades out only when the burst stays away. Color that is not stronger than the noise left in the mean is held back, so grey areas stay grey; where something moves the color is pale for a moment.
- Antenna B has a constant offset, about 14 of 2048. On a signal of 120 to 170 it turns the phase by 5 to 7 degrees, more than the whole color carrier of a weak camera (3.5 degrees): evenly bright areas get colored rings. The decoder measures the offset and removes it, which also makes the black and white picture about 2 dB cleaner. It leaves out overloaded samples and never takes an offset as large as the signal: seen from outside the circle of the samples its middle looks right too, and the picture stayed away after an overload.

## Pairs of the converters over USB 2

An RTL8822B can also record its converters in front of the filters (source 11): 5 MS/s, but with two samples of 8 bits 6.25 ns apart in each. `gs_analog_pairs.h` says how the decoder uses them. The ground station changes to them by itself while the signal is strong (`PairsChoice`): on Linux with every adapter, on Android with the RTL8812EU only. What is different with that one is in its own section below.

```
analog_stream record 164 0.6 pairs.bin 0x34 4 11
decoder_bench pairs.bin 1 field color 3 pairs
```

The decoder sees by itself which part of a recording has pairs. Each field has the size of what it was received with: 384x288 with normal samples, 768x576 with pairs.

- The turn within a pair is the momentary frequency. It is noisy, but it shows detail above 2.5 MHz. The step to the next pair is the mean over 200 ns, known modulo 5 MHz.
- The momentary frequencies are only evidence for that multiple of 5 MHz, and the whole line decides. When they decided alone, strong colors got white dots: the carrier swings the frequency by more than 2 MHz between two pairs.
- Pairs come 513 to 520 ns earlier than normal samples of the same moment. The decoder gives them out later by that, so the adapter may change between the two at any sample. In 78 changes in recordings with a weak signal it never locked again.

Good PAL camera, 34 dB, still scene, RTL8812BU: at 2.5 to 3 MHz the normal samples show about a quarter of the detail that pairs show, at 2 to 2.5 MHz 40 %. Root mean square error of the picture in steps of 255, against the mean of a recording with pairs, with noise added:

| Signal | Normal | Pairs |
| --- | --- | --- |
| 26 dB | 7.9 | 4.8 |
| 23 dB | 8.1 | 6.5 |
| 20 dB | 8.4 | 9.0 |
| 17 dB | 9.0 | 11.7 |

`decoder_bench` on the Radxa ZERO 3 at 1.42 GHz, in color, three threads, in percent of one core: 105 with normal samples, 183 with pairs. About 35 of the difference is the larger picture.

## 10 MS/s over USB 3

For *High detail* of the ground station the RTL8812BU sends every 8th sample instead of every 16th, 80 MB/s.

```
analog_stream usb 3
analog_stream record 164 5 fine.bin 0x38 3
decoder_bench fine.bin 1 field color 2 10
```

`usb 3` lets the adapter change to USB 3, `usb 2` back. It leaves the bus and comes back, and stays like that until it loses its power. The last register access while it leaves fails with a pipe error every time. `decoder_bench` needs the `10` for a recording of `analog_stream`; an `.iq` file says it itself.

- The even samples are the 5 MS/s signal, and the decoder works with them as before: sync, color, the learning of the echoes. Only the picture itself is read again from all samples.
- The steps between samples are 100 ns. The frequency is then known modulo 10 MHz, more than any camera uses, so these steps alone tell black from white, without the time between the antennas.
- The finest detail has more noise. It is made stronger with a clean signal and held back with a noisy one.
- The rows between the lines come from the four lines around them.
- The color carrier (3.58 or 4.43 MHz) is below half the sample rate now, so a filter of 9 samples around its frequency finds it in the brightness. The carrier that the color decoder finds is known for every fourth sample only. Subtracting that put stripes of 2.5 and 5 MHz on even areas, and its noise on top.
- Fine detail has the same frequencies as the color. The neighbouring lines tell them apart: the carrier is opposite in the line above and below (in PAL in the second ones), and detail is mostly the same there. So each line waits for the next one, in PAL for two, which takes 0.06 or 0.13 ms. The line above and the one below give two answers. Only as far as they agree, and stand out of the noise, is it detail; the rest is taken out as color. At slanted or horizontal edges, beside a gap and with a weak signal it is a plain filter again.

Measured on a PC with an RTL8812BU: 395 MB/s with the test pattern and no wrong byte. The sending of a bank takes 0.26 to 0.29 ms of the 0.82 ms that there are. The receiver is flat within about 1 dB over the 10 MHz.

USB 3 pauses for 1 to 4 ms now and then, on this PC 7 to 23 times in 100 seconds. With 10 MS/s the chip can only wait for about 1 ms: then the analyzer records over the bank and the headers in it, and one to four banks are lost. The decoder is told how many, so its line clock goes on. Live, three times 100 s with a PAL camera: 11 to 65 of 122 000 banks lost, 20 to 49 bad lines of 1.56 million, 49.98 to 50.01 fields per second, never locked again. The reason for the pauses is not known. It is not the power saving of the USB link (U1 and U2): turned on and off every 2 seconds, there were 26 pauses with it and 20 without. Tests of a few seconds do not show them.

Contrast of fine vertical stripes, computed signals sent with 0.40:

| Stripes | 5 MS/s | 10 MS/s |
| --- | --- | --- |
| 2.5 MHz | 0.22 | 0.37 |
| 3.5 MHz | 0.02 | 0.28 |

With color, how much is left of stripes of grey, computed signals with 32 dB, upright or leaning. "Filter alone" is the version before, with 17 samples and without the other lines:

| Stripes | NTSC, filter alone | NTSC, now | PAL, filter alone | PAL, now |
| --- | --- | --- | --- | --- |
| 3 MHz | 0.46 | 0.91 | 0.96 | 0.92 to 0.93 |
| 3.5 MHz (NTSC), 4 MHz (PAL) | 0.00 | 0.80 to 0.82 | 0.21 | 0.66 to 0.70 |

The edges between two colors have fewer dots than before: 0.030 instead of 0.045 of white in NTSC and 0.049 instead of 0.059 in PAL, root mean square where there are most.

An NTSC camera with a strong signal (38 dB) shows the difference: at the steepest edges the brightness changes by 71 instead of 46 of 255 within 0.12 us. That was measured without any filter for the color carrier. The same recording, root mean square of what the picture has around each frequency, in steps of 255:

| | 2 MHz | 2.5 MHz | 3 MHz | 3.58 MHz | 5 MHz |
| --- | --- | --- | --- | --- | --- |
| White wall, no filter | 0.98 | 1.81 | 0.75 | 1.40 | 0.72 |
| White wall, filter alone | 0.87 | 0.60 | 0.32 | 0.15 | 0.20 |
| White wall, now | 0.79 | 0.44 | 0.27 | 0.19 | 0.15 |
| Box with detail, no filter | 4.07 | 3.17 | 1.92 | 1.56 | 0.62 |
| Box with detail, filter alone | 4.02 | 2.72 | 1.18 | 0.23 | 0.39 |
| Box with detail, now | 3.83 | 2.42 | 1.45 | 0.83 | 0.29 |

What came back at 3.58 MHz is detail: it is the same from line to line, where the carrier would be opposite. In the picture it is a small difference, the edges are a little crisper.

With the PAL camera at hand little of all this is seen: its color carrier arrives 14 dB weaker than the standard asks for, so camera and transmitter hardly send anything above 3 MHz. The decoder takes about twice the processor time, 41 to 56 % of a core of the PC instead of 23 to 29 %. That was before the comparison of the lines, see below for the Raspberry Pi 4.

## RTL8812EU

Its chip, the RTL8822E, has the same processor and logic analyzer as the RTL8822B of the RTL8812BU. What is different, all of it measured:

- The upper half of a sample is the debug port. Port 0xa80 gives antenna B, port 0x880 antenna A a second time: their noise is then 75 % correlated, instead of 2 %, and the gain of antenna B does nothing.
- The ground station uses antenna A twice while it is strong, and both antennas from below 20 dB above the noise, or after a second without video, until antenna A has been above 26 dB for 2 seconds and shows the video itself with more than 14 dB. The tool uses both, or antenna A twice with source 0. With antenna A twice the time between the halves of a sample depends on the filters only. With both antennas the echoes of the room change it, and with antenna B 13 to 20 dB weaker than A a bright flash became black on the screen. With antenna A twice none of 69 flashes did. When the port changes, no line is lost; the color is unsteady for a few fields.
- Antenna B has Q before I and is 375 ns ahead: one sample and the 175 ns that the decoder needs. No different filters are necessary.
- Antenna B has an offset of 60 to 90, which changes with the gain and the channel. The decoder removes it.
- The USB side sees the first 0x6000 bytes of each 64 KB block behind the rest.
- On the Oculus Go smaller packets are not faster: each takes 3 microframes of 125 us, also one of 12 KB. Five packets per block gave 35 MB/s, four give 43.7 MB/s.
- Writes of 256 bytes into the packet memory hung the adapter until it lost its power. Writes of 4 bytes work.
- The driver's own thread for received packets must be off (`tuning.j3_runtime_thread`), or it takes packets of the stream.
- Its noise is 88 at the highest gain, 48 on the RTL8812BU.

On the Oculus Go: 0 wrong bytes in 197 MB, 43.7 MB/s, 20 s without a gap, 59.90 fields per second and no bad line of 314 686. In the ground station 59.93 fields per second, 0 to 5 bad lines in 10 s, no lost block. The search found the camera (NTSC, A3) in 1.4 and 1.7 s.

At high gain the signal sometimes drops by 10 dB and more for 30 to 64 us. Both antennas show it at the same gain, so it is not the way the samples are read; a transmitter nearby is likely, but this is not proven. With one antenna 12 dB weaker than the other it had the higher gain, and 0.1 to 0.3 % of the pixels had a visibly wrong color for one field.

## Measured

| | PC, Windows | Oculus Go |
| --- | --- | --- |
| Highest speed (5 MS/s needs 40.0 MB/s) | 45.6 MB/s | 43.7 MB/s |
| Wrong bytes in the pattern | 0 of 393 MB | 0 of 164 MB |
| 4 s at 5 MS/s | no gaps | no gaps, also with four busy cores |

The Go's USB pauses now and then; blocks started up to 153 us late. The program tolerates more than 1 ms.

The real-time decoder needs 57 % of one of the Go's four cores at 1.13 GHz, in color and with the drawing. The longest 1.64 ms block took 2.9 ms, at the end of a field. The search for a signal needs 27 %. The loops that take most of the time are written for ARM in `gs_analog_neon.h`; in plain C++ they took 85 % in all, and live the decoder then fell behind and lost blocks. Both give the same pictures, at most 4 of 255 apart. (These are older numbers, see "Less processor time" at the end.) The first, black and white decoder matched the pictures of `decode.py` (correlation 0.98 to 0.99 on three recordings). Lost blocks, tested by cutting two gaps into a recording, cost one or two fields each.

Share of wrong pixels with noise added to a recording, the signal to noise ratio of each antenna in dB:

| | Picture from antenna A only, PAL | Both antennas, PAL | Antenna A only, NTSC | Both antennas, NTSC |
| --- | --- | --- | --- | --- |
| A 3, B clean | 25.5 % | 0 % | 14.7 % | 0 % |
| A clean, B 3 | 8.0 % | 0 % | 7.4 % | 0 % |
| Both 7 | 11.3 % | 1.7 % | 6.2 % | 0.1 % |
| 14 with fading, different for each | 13.1 % | 1.3 % | 13.9 % | 0.5 % |

Pixels that jump by more than 70 of 255 for a single field, in raw recordings of a real PAL camera:

| | Antenna A only | Both antennas, fixed trust | Both antennas, echoes learned |
| --- | --- | --- | --- |
| Far, 28 to 30 dB, one antenna fades | 0.028 % | 0.037 % | 0.008 % |
| Near, one antenna fades to nothing | 0.87 % | 0.76 % | 0.01 % |
| Near, both antennas good | 0.33 % | 0.27 % | 0.10 % |

Computed signals with a steady echo at one antenna, 0.7 times as strong as the direct signal: at the phase that moves the antennas 200 ns apart, the fixed trust got 37 to 56 % of the pixels wrong, the learned echoes 0.2 to 1.1 %. When the echo is almost opposite to the direct signal, the picture is still damaged: 4 to 9 % wrong pixels.

Live on the Oculus Go, receiving and decoding together, GS closed, with the first, black and white decoder:

| | 5 minutes | 40 s with four busy cores |
| --- | --- | --- |
| Fields per second | 59.94 | 59.93 |
| Bad lines | 20 of 4 720 377 | 3 of 629 382 |
| Lost, stale or overrun blocks | 0 | 0 |
| Delay from a received block to its decoding, average | 1.0 ms | 0.9 to 2.1 ms |
| The same, longest | 13.4 ms | 56.2 ms |
| Processor, all threads | 72 to 77 % of one core at 1.13 GHz | 47 to 50 % at 1.59 GHz |
| Of that the decoder | 37 % | 23 to 25 % |

Drawing the picture is not included.

Radxa ZERO 3 (four Cortex-A55), adapter on a USB hub:

| | USB network adapter on the same hub in use | Network adapter down |
| --- | --- | --- |
| Highest speed (5 MS/s needs 40.0 MB/s) | 35.9 MB/s | 40.8 and 42.9 MB/s |
| Fields per second in the GS, NTSC, color | 9 to 35, often no video | 59.8 to 60.0 |
| Lost blocks in 10 seconds (of 6100) | more than half | 0 |

A card reader on the hub, which Linux asks for a card every 2 seconds, cost another 200 blocks in 10 seconds. The zeros are without that (`events_poll_msecs`).

One thread is not enough there: the decoder took 103 % of a core in color and lost a quarter of the blocks. So on Linux it draws the lines on a second thread. The pictures are the same to the bit. Load in the GS, in percent of one core: decoding 85 to 88, drawing 44 to 48, USB 56 to 64; about 2.2 of the four cores in all, 70 to 72 degrees C.

Real cameras tested: one NTSC, one PAL (both close by, 0 to 2 bad lines in 10 seconds). PAL color costs the same as NTSC color.

Color, with an NTSC camera whose carrier is four times weaker than the standard asks for:

| | Black and white | Color | Color, both antennas, PAL |
| --- | --- | --- | --- |
| Decoding thread in the GS on the Oculus Go, 1.13 GHz | 43 % of one core | 65 % | 58 % |
| Whole GS | 122 % of one core | 142 % | 134 % |
| Whole headset, all four cores | 61 % | 67 % | 65 % |

The last column had no bad line and no lost block in 80 seconds, and the longest delay was 16 ms.

Color of raw recordings of a PAL camera with an equally weak carrier. "Before" is the decoder that measured the burst with the filter for the picture:

| | Burst against the noise in a line, before | Now | Color shown, before | Now |
| --- | --- | --- | --- | --- |
| 25 to 27 dB, one antenna in a fade, two recordings | 0.0 and 0.1 | 2.0 and 2.5 | 0 % | 100 % |
| 39 dB, one antenna weaker | 1.2 | 2.7 | 10 % | 100 % |
| 31 dB, both antennas alike | 2.0 | 5.7 | 49 % | 100 % |

In the first two some colored noise is left. The measurements above are from before this change. On the same recordings in `decoder_bench` on the Oculus Go it took 45 % of a core instead of 39.5 % at 1.59 GHz. Live in the GS on the Go, with the steady picture as well, the decoding thread takes 69 % of a core at 1.13 GHz and the whole GS 141 %. There the color was complete in every 10 second report over a minute and a half at 22 to 28 dB, with no lost block. A camera with a full carrier was not tested.

Weak signals: until then a single field with a weak burst wiped the mean of the color, which then started again with all its noise. The picture went grey about once a second and got colored dashes. Raw recordings of the PAL camera, some with noise added, before and after the change:

| | Fields in color, before | Now | Times the color went away, before | Now |
| --- | --- | --- | --- | --- |
| RTL8812EU, 22 and 26 dB (antenna A and B) | nearly all | 100 % | 6 | 0 |
| The same with noise added, 18 and 19 dB | 86 % | 100 % | 27 | 0 |
| The same with more noise, 15 and 16 dB | 7 % | 99 % | | |
| RTL8812BU with noise added, 14 and 15 dB | 0 % | 98 % | | |

The noise of the color in the first one fell from 9.7 to 4.5 steps of 255.

Then recordings of a really weak NTSC camera showed that even a burst far below its noise gives right colors after the mean over the fields. So color now starts at a burst of 0.08 times its noise in power instead of 0.3, and is full at 0.2 instead of 0.6:

| | Fields in color, before | Now |
| --- | --- | --- |
| RTL8812EU, 9 and 4 dB | 58 %, hardly visible | 100 % |
| RTL8812EU, 8 and -2 dB | 0 % | 97 % |
| RTL8812BU, 18 and 11 dB | 100 % | 100 % |
| RTL8812BU, PAL, noise added, 11 and 12 dB | 5 %, faint | 100 % |
| The same with more noise, 7 and 8 dB | 0 % | 53 %, faint |

At 8 dB the color has more noise (11 to 12 steps of 255). One early recording with wrong receive filters gets false color in 80 % of its fields.

Color with two antennas and echoes: a PAL recording of the RTL8812EU, two minutes of a still scene, in which the receiver changed between antenna A twice and both antennas. The parts with antenna A twice show the right color. The strength of the color in the others, as a multiple of that, and the mean error in percent of white:

| Part, seconds | Strength, before | Now | Error, before | Now |
| --- | --- | --- | --- | --- |
| 4 to 56, both antennas most of the time | 0.64 to 2.22 | 0.66 to 1.13 | 3.7 | 1.4 |
| 60 to 84, antenna A twice | 0.95 to 1.05 | 0.93 to 1.04 | 1.5 | 1.0 |
| 86 to 96, both antennas | 0.40 to 1.04 | 0.29 to 0.98 | 4.8 | 2.0 |
| 96 to 118, both antennas | -0.47 to 1.21 | 0.36 to 1.09 | 4.3 | 1.6 |

The recording has to be decoded in one go, see above. In deep fades the color gets paler, and with a weak signal it is patchy. An echo changes the carrier differently for each brightness, but the burst only shows it at black, so some false color is left. Computed color bars without an echo are within 0.009 of the right color in PAL and 0.008 in NTSC (before 0.010 and 0.035). With an echo half of the cases are within 0.024 and 0.033 (before 0.044 and 0.050), but when it moves the antennas 195 ns apart the colors are wrong, before and now. On the Raspberry Pi 4 all this makes the decoder about 10 % slower.

In the second of these recordings the black right edge of the picture was white in 23 % of the rows: a single antenna cannot tell white from black there. Now the decoder uses that a line always ends in black, and 0.6 % are left.

## Known limits

- Weak signals are tested with computed ones (`tests/unit/test_analog.cpp`), with noise added to recordings and with recordings of an NTSC camera down to 8 dB, of a still scene. The RTL8812EU is tested with one NTSC and one PAL camera on the Oculus Go only. The change to both antennas has been tried by switching the port during a recording and with computed signals, not with a camera that goes away.
- With one antenna without any signal, a pure white stripe over the whole width gets lost: it is 5 MHz above black, so nothing tells it from black.
- With both antennas, a dark picture that suddenly turns fully white has colored stripes for one or two fields, and a start in the middle of such a white picture shows black and white exchanged for about 8 fields. Recorded with an LED in front of the camera on the RTL8812EU. With antenna A twice neither was seen.
- `decode.py` takes about 10 s for a picture.

### Pairs of the RTL8812EU

Analyzer input 16 (bits 0 to 5 of register 0x1ce4, 0 for normal samples) is the converters of antenna A, 17 those of antenna B, never both. All measured on the Oculus Go with a PAL camera on A3:

- A word has two samples of 10 bits, 6.25 ns apart: bits 0 to 9 are I and 10 to 19 Q of the earlier one, bits 32 to 41 and 42 to 51 those of the later one. Bits 20 to 23 are always 0. `convertPairs8822e` halves them to the 8 bits of the RTL8822B and puts antenna A in the place of B too.
- No wrong bits up to a level of 443 of 512, unlike the 10 MS/s of the Walksnail Avatar mode.
- They stream at 5 MS/s over USB 2 without a gap, and the input can change at any word without a lost sample. Nothing in a word says which kind it is, so `pairStretch8822e` finds the place of the change in the block.
- A pair is 385 ns earlier than a normal sample of antenna A. The decoder gives it out 2 samples later, 15 ns are left.
- At the same gain a normal sample has 7.6 times the level of a pair in 8 bits.
- Where the receiver's own noise is above the steps of the converter, a pair has the same noise as a normal sample, 0.4 dB less to 0.7 dB more. That noise is about 18 MHz wide: two samples of a pair are correlated by 0.98.
- One antenna only, so its limits are others. With the noise of an empty channel added to recordings of a strong camera:

| Noise added, below the carrier | Ratio of normal samples | Ratio of pairs |
| --- | --- | --- |
| 15 dB | 21.3 dB | 13.0 dB |
| 18 dB | 24.2 dB | 15.5 dB |
| 20 dB | 26.1 dB | 17.1 dB |
| 24 dB | 29.7 dB | 22.1 dB |
| 30 dB | 34.2 dB | 27.3 dB |

Detail of the same still scene that two pictures in a row have in common, so without the noise: pairs show 7 dB more than normal samples at 2 to 2.5 MHz. Above 2.5 MHz normal samples show none, pairs do up to 4 MHz.

Live on the Oculus Go, PAL in color, in the ground station, 34 to 35 dB: over 800 s 50.0 pictures per second received and 49.98 shown, 7 bad lines of 12.5 million, no lost block. In another run of 13 minutes, still with the limits for two antennas, something beside the channel ended the pairs three times, for 1 to 4 s.

| | Normal samples | Pairs |
| --- | --- | --- |
| Whole GS, millions of cycles per second, with the kernel | 1560 | 2250 |
| Percent of a core | 130 at 1.13 GHz | 137 at 1.59 GHz |
| Decoder alone, one thread, percent of a core | 38 | 60 |

By the formula of the headset the front panel stayed at 42.6 C after 18 minutes with pairs, on the table and not worn. 8 minutes after a change to normal samples it was at 38.8 C and still falling. It slows down at 48 C.

## Less processor time

The numbers above are from before this change. The decoder now works with numbers of 16 bits, eight at a time, nearly everywhere. The samples of the RTL8812EU are changed to the format of the RTL8812BU straight from the USB packets, without a copy in between. And with the RTL8812EU the thread of the USB events sleeps through the first packets of a block, as only the last one is waited for. Live on the Oculus Go with an RTL8812EU, PAL in color, 30 dB, in millions of processor cycles per second and in percent of one core:

| | Before | Now |
| --- | --- | --- |
| Decoding thread | 824, 67 % | 611, 52 % |
| Thread of the USB events | 515, 42 % | 373, 33 % |
| Whole GS | 147 % | 126 % |

On two recordings in `decoder_bench` the decoder alone takes 37 % fewer cycles. The percentages depend on the clock, which the Go changes all the time, so compare cycles.

The sleep costs no delay on the Go: with it and without it, the last packet of half of the blocks is handled within 0.2 to 0.3 ms of the earliest possible time, and of 99 % within 1.5 to 2.6 ms.

The RTL8812BU does without the sleep. On a Raspberry Pi 4 its USB is only just fast enough, and samples that were sent too late have to be repaired. How many depends on the start of the stream: after some there are none, after others 4000 to 20000 in 10 seconds, also with the old version. Turned on and off every 10 seconds within the same stream, the sleep made it 1.5 to 3 times as many.

Raspberry Pi 4, RTL8812BU, PAL in color, 1 GHz, in percent of one core: the decoding thread takes 44 instead of 74, the drawing thread 33 instead of 40. On the same recording the decoder takes 77 % instead of 118 %, and the longest block 2.3 ms instead of 3.5 ms.

At 10 MS/s most of the new loops ran one number at a time at first. Now they do eight at once too, and so does the search for the lines. `decoder_bench` on the Raspberry Pi 4, in color, in percent of one core:

| | Before | Now |
| --- | --- | --- |
| 10 MS/s, PAL, one thread | 211 | 142 |
| 10 MS/s, NTSC, one thread | 204 | 135 |
| 10 MS/s with two threads, time for 1 s of PAL video | 1.44 s | 0.85 s |
| 5 MS/s, PAL, one thread | 84 | 82 |
| 5 MS/s without a signal | 59 | 26 |

Comparing the lines to tell detail from color came after that. Measured beside a running ground station, before and with it: 164 and 183 % for NTSC, 173 and 196 % for PAL. This is on the thread that draws.

The ground station on the Raspberry Pi 4 keeps up at 10 MS/s with an NTSC camera: 60 fields per second received, 59 shown, no block lost. The thread that draws is the busiest one, with 88 % of a core at 1 GHz, and 78 % without the comparison of the lines.

PAL needs more than that: the thread that draws was at 95 %, only 45 of 50 fields per second came through, and up to 1300 of 12000 blocks were lost in 10 seconds. Since then a third thread makes the shown picture of the drawn rows. All 50 fields arrive, 49 are shown, no block is lost. In percent of one core at 1 GHz: decoding 69, drawing 54, making the shown picture 57, USB 53, copying to the display 19.

The changed loops give the same pictures as plain C++, byte by byte on 32 and 64 bit ARM. The only one that differs is the one for the finest detail, in less than 0.01 % of the values and by 2 of 255 at most.

The pictures of the first change are the same to the eye. Recordings down to 7 dB have the same number of good lines (at most 2 of 33000 different) and the same brightness; weak colors are up to 12 % stronger, because small values are no longer rounded towards grey. The plain C++ version is only used on PCs. There the new decoder is not faster, but slower: 19 % of a core instead of 14 % on one recording.
