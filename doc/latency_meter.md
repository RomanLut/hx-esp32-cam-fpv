# Latency Measurement Tool

Measures **glass-to-glass latency** with a white LED in front of the air unit camera and an SFH 5711 light sensor on the ground station screen.

Firmware: [/tools/latency_meter_d1mini](/tools/latency_meter_d1mini)

```
  [white LED] --> (camera) AIR UNIT ~~~ WiFi ~~~ GROUND STATION (screen) --> [SFH 5711]
       ^                                                                          |
       +---- D1 mini: t0 = LED on                t1 = screen bright <-------------+

  latency = t1 - t0
```

Each trial starts after a random delay, so results spread over about one camera frame plus one display refresh period. Use the median of many trials.

## Parts

Part | Notes
---- | -----
WeMos D1 mini (ESP8266) | A0 input range 0..3.2 V
White LED, Vf ~3.1 V | Bright, wide angle
R1: 33 Ω | LED current limit
SFH 5711 | Logarithmic light sensor, current output
RL: 47 kΩ | Sensor load resistor; 100 kΩ for dim screens
C1: 100 nF | Sensor supply decoupling

## Schematic

```
                  R1 33R
  D1 (GPIO5)  o----[===]-------+
                               |  anode
                             -----
                             \   /   white LED
                              \ /    (in front of camera lens)
                             -----
                               |  cathode
  GND         o----------------+
```

The LED current is only a few mA. If calibration fails because the dark and bright levels overlap, reduce R1 to 22 Ω (not lower).

```
      at the D1 mini            3-wire cable          at the sensor (on the screen)

  3V3 o----------------------------------------------+-----------+
                                                     |           |
                                                    ===  C1     VCC
                                                     |  100nF +--------+
  GND o------+---------------------------------------+--------| GND    |
             |                                                |        |  SFH 5711
            [RL] 47k                                          |  IOUT  |
             |                                                +--------+
             |                                                    |
  A0  o------+----------------------------------------------------+
```

- Solder C1 directly at the sensor VCC/GND pins.
- Place RL at the D1 mini A0 pin.
- Do not add a capacitor to the sensor output; it slows the edges.

## Setup

- Put a paper diffuser over the LED close to the lens so it fills most of the camera view.
- Press the sensor against the screen in the middle of the LED image and block ambient light around it.
- Always use the same screen position: display scanout adds up to one refresh period from top to bottom.
- Enable GS statistics and check Wifi Load with the LED on and off. A dark, noisy image can saturate the link (Wifi Load near 100%), and the full WiFi queue then adds latency that depends on how long the LED was on or off.

## Usage

```
cd tools/latency_meter_d1mini
pio run -t upload
pio device monitor
```

The firmware calibrates the dark/bright screen levels, then runs trials continuously and prints one line per trial plus statistics every 25 trials. Type a command and press Enter:

Command | Action
------- | ------
`s`     | Print statistics
`r`     | Reset statistics
`c`     | Recalibrate
`p`     | Pause / resume
`m`     | ADC monitor (for aiming the LED and sensor)
`l`     | Toggle the LED (while paused or in ADC monitor)
`t`     | Print the raw sensor waveform (200 ms, 0.1 ms steps) after one LED on and one LED off

Self-test: hold the sensor directly in front of the LED. The result is the instrument's own latency and should be well below 1 ms.

## Results

- **on->bright** is the glass-to-glass latency.
- **off->dark** is the time of the last bright PWM pulse of the screen. A clearly larger value than on->bright means the WiFi queue was fuller at the LED off moment (see Setup).
