
# Preparing SD Card image for GS from prebuilt image

* Download prebuilt image from release https://github.com/RomanLut/hx-esp32-cam-fpv/releases  (choose correct image - for RPI or Radxa Zero 3W)

* Write image to SD Card using **Raspberry Pi Imager** https://www.raspberrypi.com/software/
 
   *Choose "Custom OS"...*

* RubyFPV supports fewer Wi-Fi cards than the GS software: use **RTL8812AU** or, better, two **RTL8812EU** cards. **RTL8812BU / RTL8822BU** cards do not work in RubyFPV. See [supported network cards](/README.md#supported-network-cards).

* If dualboot image is unable to load correct drivers for wifi cards, boot into **RubyFPV** (by holding **REC GS** button on boot) and select **Factory Reset** in **RubyFPV** menu.

* *Note for dualboot image*: Let it boot once into GS software or user prompt. Sometimes it can boot into user prompt on very first boot because wlan0 and wlan1 get allocated in incorrect order. If it happends - just reboot, it should correctly boot into GS software.


