# Analog video over USB 2: PC test

Streams the receiver's samples of an RTL8812BU / RTL8822BU without gaps at 5 MS/s, which fits into USB 2, and decodes analog video from them. It runs the streaming and the decoder of the ground station's [Analog](/doc/analog.md) mode without the ground station.

## Files

| File | Purpose |
| --- | --- |
| `main.cpp` | Tests the transport, records, decodes live. |
| `decode.py` | Makes pictures from a recording. Needs `numpy` and `pillow`. NTSC only. The reference for the quality of the black and white picture. |
| `decoder_bench.cpp` | Runs the real-time decoder over a recording and measures its processor time. |

Shared with the ground station:

| File | Purpose |
| --- | --- |
| `components_gs/android_shared/cpp/realtek_iq_stream.h`, `.cpp` | Loads the program into the adapter and receives the samples. |
| `components_gs/android_shared/cpp/realtek_stream_8822b.S` | Program for the adapter's own processor. Loaded into its RAM only; unplugging the adapter removes it. |
| `components_gs/android_shared/cpp/realtek_stream_assemble.sh` | Makes `realtek_stream_8822b.inc` from it. Needs `binutils-mipsel-linux-gnu` and `xxd` (Ubuntu / WSL). |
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

`live` receives and decodes at the same time for 300 seconds, prints a line every 10 seconds and at the end writes one picture of each as `field_<n>.pgm`.

`test` needs no camera. It sends a known pattern as fast as possible, compares every byte and prints the speed: 5 MS/s needs 40.0 MB/s.

`record` takes a Wi-Fi channel number. Tune 5 MHz beside the camera, 164 for A3 (5825 MHz): the receiver is blind at the exact centre, which shows as speckles at one brightness. The fifth argument is the gain index, a higher number is a lower gain. Too much gain shows as a fine ripple.

`decode.py` writes `camera_bw.png` and `camera_colour.png`.

```
decoder_bench camera.bin 20 field color
```

`decoder_bench` decodes the recording 20 times, prints the processor time and writes the fields of the first round as `field_<n>.ppm`, or nothing with `-` in place of `field`. Without `color` the decoder works in black and white. It needs no adapter, so on a headset the GS may keep running.

## How it works

- The chip takes every 16th sample without filtering, so each is still a true phase of the FM signal, but the frequency between two samples is only known modulo 5 MHz. Black to white is about as much.
- The antennas get different receive filters, which delays one by about 175 ns. That splits each 200 ns into two unequal steps, and their difference tells the right multiple of 5 MHz.
- The color carrier (3.58 MHz in NTSC, 4.43 MHz in PAL) is above half the sample rate, so each antenna alone sees it at 1.42 or 0.57 MHz, mixed with the brightness. The uneven times of the two antennas tell them apart: `decode.py` shifts it back at the true sample times, the real-time decoder uses a filter over the samples of both that passes the carrier and stops the brightness.
- The real-time decoder takes the carrier out of the brightness again and averages the color with the neighbouring rows and, where nothing moves, over about five fields.
- Antenna B has a constant offset, about 14 of 2048. On a signal of 120 to 170 it turns the phase by 5 to 7 degrees, more than the whole color carrier of a weak camera (3.5 degrees): evenly bright areas get colored rings. The decoder measures the offset and removes it, which also makes the black and white picture about 2 dB cleaner.

## Measured

| | PC, Windows | Oculus Go |
| --- | --- | --- |
| Highest speed (5 MS/s needs 40.0 MB/s) | 45.6 MB/s | 43.7 MB/s |
| Wrong bytes in the pattern | 0 of 393 MB | 0 of 164 MB |
| 4 s at 5 MS/s | no gaps | no gaps, also with four busy cores |

The Go's USB pauses now and then; blocks started up to 153 us late. The program tolerates more than 1 ms.

The real-time decoder needs 29 to 31 % of one of the Go's four cores at 1.13 GHz, the clock during the test, with the GS running. The longest 1.64 ms block took 1.4 ms. This is decoding only, from a recording. Noise does not change it. Its pictures match those of `decode.py` (correlation 0.98 to 0.99 on three recordings). With noise added to a recording the picture stays clean down to 14 dB; at 10 dB it is locked but has white dots. Lost blocks, tested by cutting two gaps into a recording, cost one or two fields each.

Live on the Oculus Go, receiving and decoding together, GS closed:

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

Real cameras tested: one NTSC, one PAL (both close by, 0 to 2 bad lines in 10 seconds). PAL color costs the same as NTSC color.

Color, with an NTSC camera whose carrier is four times weaker than the standard asks for:

| | Black and white | Color |
| --- | --- | --- |
| Decoding thread in the GS on the Oculus Go, 1.13 GHz | 43 % of one core | 65 % |
| Whole GS | 122 % of one core | 142 % |
| Whole headset, all four cores | 61 % | 67 % |

With noise added to a recording, the color of this camera is complete above 25 dB, half at 23 dB and gone at 19 dB. A camera with a full carrier should keep it down to weaker signals, but none was tested.

## Known limits

- A weak signal is tested only with computed signals (`tests/unit/test_analog.cpp`), the RTL8812EU not at all.
- `decode.py` takes about 10 s for a picture.
