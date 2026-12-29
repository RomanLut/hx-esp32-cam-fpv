# Running Ground Station software on WSL

Linux GS uses Devourer to drive supported Realtek USB radios directly through libusb. The TP-Link Archer T3U Plus (RTL8812BU, 2357:0138) was tested with ESP32 RAW Broadcast and OpenIPC APFPV in Ubuntu on WSL2. These modes, OpenIPC WFB-ng and Wi-Fi scan work without a Linux Wi-Fi interface. ESP32 APFPV still uses a managed Linux network interface.

## 1. Install WSL2 Ubuntu

Run in Windows PowerShell as Administrator:

```powershell
wsl.exe --install Ubuntu --no-launch --web-download
```

Reboot Windows if requested, then verify:

```powershell
wsl.exe -l -v
```

You should see `Ubuntu` with version `2`.

## 2. Install usbipd-win on Windows

`usbipd-win` is required to attach USB devices to WSL.

```powershell
winget install --id dorssel.usbipd-win -e
```

Verify:

```powershell
& 'C:\Program Files\usbipd-win\usbipd.exe' list
```

## 3. Install build dependencies in Ubuntu

Open Ubuntu once, then install dependencies:

```bash
sudo apt update
sudo apt install --no-install-recommends -y \
  build-essential autoconf automake libtool git pkg-config \
  libdrm-dev libgbm-dev libgles-dev libusb-1.0-0-dev usbutils \
  libturbojpeg0-dev libts-dev libfreetype-dev \
  libasound2-dev libudev-dev libdbus-1-dev libxext-dev \
  libsdl2-dev cmake ninja-build libsodium-dev libavcodec-dev libavutil-dev libswscale-dev
```

## 4. Build OpenCV wrapper and Ground Station

Use a C++20 compiler and initialize the PixelPilot sources from the repository root. The bundled default WFB-ng key comes from that checkout.

```bash
git submodule update --init external/PixelPilot
git -C external/PixelPilot submodule update --init app/wfbngrtl8812/src/main/cpp/wfb-ng
```

Build the OpenCV wrapper first if the Linux prebuilt is missing or its API changed.

From Windows PowerShell:

```powershell
OpenCV\OpenCVWrapper\rebuild_wsl.bat
```

The script runs `OpenCV/OpenCVWrapper/scripts/build_linux.sh` inside WSL Ubuntu and refreshes Linux prebuilt wrapper artifacts used by `gs`.

If repository is already cloned on Windows drive `D:`, build directly from WSL:

```bash
cd /mnt/d/Github/esp32-cam-fpv/esp32-cam-fpv/gs
make -j4
```

Built binary will be:

```text
/mnt/d/Github/esp32-cam-fpv/esp32-cam-fpv/gs/gs
```

## 5. Prepare Wifi adapter in WSL

### 5.1. Attach USB adapter

Find your adapter:

```powershell
& 'C:\Program Files\usbipd-win\usbipd.exe' list
```

Share it:

```powershell
& 'C:\Program Files\usbipd-win\usbipd.exe' bind --busid <BUSID>
```

Attach it to WSL:

```powershell
& 'C:\Program Files\usbipd-win\usbipd.exe' attach --wsl Ubuntu --busid <BUSID>
```

If `usbipd` says that selected distribution is not running, start Ubuntu first and keep it alive:

```powershell
Start-Process wsl.exe -ArgumentList '-d Ubuntu -u root -- bash -lc "sleep 300"'
```

Then run `attach` again.

### 5.2. Verify USB passthrough

Run `lsusb` in Ubuntu. A supported adapter such as `2357:0138` should appear. Devourer claims its USB interface when GS opens it.

## 6. Launch Ground Station

From PowerShell in the repository root, run `.\gs\launch_gs_wsl.bat`. The launcher attaches up to two supported radios to Ubuntu, builds GS and opens its WSLg window. Use `-mcp` to enable menu automation and `-mcp-stop` to stop that instance.

For manual launch in Ubuntu after attaching the adapter, run

```bash
cd /mnt/d/Github/esp32-cam-fpv/esp32-cam-fpv/gs
make -j16
sudo ./gs -fullscreen 0
```

Automatic selection uses up to two detected adapters. To select a particular radio, pass its current USB path, for example `-rx /dev/bus/usb/001/002`. USB device numbers may change after reattachment.

In **Search & Connect → Mode**, choose **ESP32 RAW Broadcast**, **OpenIPC APFPV** or **OpenIPC WFB-ng** to match the camera. Use **Search** if the saved channel differs. For a custom WFB-ng key, place `gs.key` in the GS working directory before launch or [import it](openipc_integration.md#install-a-custom-wfb-ng-key) from a USB drive attached to WSL. Otherwise GS uses the PixelPilot default copied at build time.
