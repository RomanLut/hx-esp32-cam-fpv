# Latency

## What contributes to latency

Stage | Adds
----- | ----
Camera exposure | Up to the exposure time; longer in dark scenes
Sensor readout and JPEG encoding | About one camera frame period. The air unit starts sending before the frame is complete
WiFi transmission and FEC | A few ms. FEC waits for a full block of packets
JPEG decoding on the GS | A few ms, depends on the platform and resolution
Waiting for display refresh | 0 to 1 refresh period (16.7 ms at 60 Hz)
OS compositor buffering | 0 to 2 refresh periods (Android, desktop compositors)
Display scanout | 0 to 1 refresh period, top to bottom of the screen
Pixel response | <1 ms OLED, a few ms LCD

Camera frames and display refreshes are not synchronized, so the latency varies by about one camera frame plus one refresh period.

## Measurements

### Android phone GS

Measured with the [Latency Measurement Tool](/doc/latency_meter.md), LED on -> screen bright, 100 trials:

min 44.8 ms, **median 66.9 ms**, mean 68.3 ms, max 115.3 ms

```mermaid
xychart-beta
    title "Glass-to-glass latency, 100 trials"
    x-axis "ms" ["40", "45", "50", "55", "60", "65", "70", "75", "80", "85", "90", "95", "100", "105", "110", "115"]
    y-axis "Trials" 0 --> 25
    bar [1, 2, 6, 17, 15, 20, 13, 12, 4, 4, 4, 1, 0, 0, 0, 1]
```

### Raspberry Pi Zero 2W GS

Older measurement with a 60 Hz TV: 90–110 ms across all resolutions at 30 and 50 fps.

![alt text](/doc/images/latency.jpg "latency")
