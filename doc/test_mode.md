# Test mode

Choose **Search > Mode > Test** to benchmark the ground station without an air unit or USB adapter. The menu closes by itself. On Linux, start the GS with `-test`. The WSL launcher accepts the same option and skips USB binding and attachment.

The GS generates 60 JPEGs once and loops them through the FEC decoder, frame assembler, JPEG decoder and renderer. The white sector advances clockwise by 6 degrees per frame and fills the gray circle every two seconds.

| Source setting | Value |
|---|---|
| Video | 1280 x 720 at 30 FPS |
| MJPEG payload | 9 Mbps (37,500 bytes per frame) |
| FEC | 6 data packets and 2 parity packets per block |

The bitrate indicator counts received JPEG bytes. The number beside the resolution counts complete received frames, including frames restored by FEC. Compare it with the decode, upload and drop counts in the debug statistics to locate slow stages. Radio readings are simulated. Test mode sends no radio traffic.

![Test mode showing the sweep and measured throughput](/doc/images/test_mode.jpg "test_mode.jpg")
