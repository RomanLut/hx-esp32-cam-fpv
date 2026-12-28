
# Running Ground Station software on Ubuntu desktop

This instruction describes steps for running Ground Station software on Ubuntu desktop 22.04 (f.e. old x86_64 notebook or Raspberry Pi or Radxa Zero 3W).

## Notebook 

ESP32 RAW Broadcast, OpenIPC and Wi-Fi scan use a [supported USB adapter](/README.md#supported-network-cards) through Devourer. ESP32 APFPV uses a managed Linux network interface.

If you want to run software on the existing system, just skip following steps untill "Install required packages".

* Download Ubuntu Desktop image https://ubuntu.com/download/desktop

* Write image to USB stick. Use at least 12GB flash drive to be able to allocate at least 2GB for persistent storage.
 
   Use Rufus on Windows https://rufus.ie/ 

   Set "Persistent partition size" at least 2Gb to enable persistent storage on Live USB image.

   Detailed description: https://itsfoss.com/ubuntu-persistent-live-usb/

* Boot from USB stick, Select **Try Ubuntu**

* Pass initial Ubuntu configuration, setup wifi connection to internet


## Raspberry Pi

Follow these steps https://ubuntu.com/tutorials/how-to-install-ubuntu-desktop-on-raspberry-pi-4#1-overview to prepare Ubuntu SD card. Then jump to "Install required packages" step.


## Radxa Zero 3W

Tested with Ubuntu Desktop which can be downloaded here https://github.com/Joshua-Riek/ubuntu-rockchip/releases/tag/v2.2.1


# Steps 

* Install required packages: ```sudo apt install --no-install-recommends -y git libdrm-dev libgbm-dev libgles-dev libusb-1.0-0-dev usbutils libturbojpeg0-dev libts-dev libfreetype6-dev build-essential autoconf automake libtool libasound2-dev libudev-dev libdbus-1-dev libxext-dev libsdl2-dev cmake ninja-build libsodium-dev libavcodec-dev libavutil-dev libswscale-dev```

* Download **esp32-cam-fpv** repository:
 
  ```cd ~```
 
  ```git clone -b release --recursive --shallow-submodules https://github.com/RomanLut/esp32-cam-fpv```

* Build ground station software:

  ```cd ~```

  ```cd esp32-cam-fpv```

  ```BUILD_JOBS=4 bash OpenCV/OpenCVWrapper/scripts/build_linux.sh```

  ```cd gs```

  ```make -j4```

* Check the USB radio with `lsusb` and launch GS with `sudo ./gs -fullscreen 1`. Devourer claims the radio and sets its channel. Keep the system's network connection on a different adapter.

* To select a specific radio, use its current USB path or kernel interface name, for example `sudo ./gs -rx /dev/bus/usb/001/002 -fullscreen 1`.

Use ```./gs -help``` to see available command line parameters.
