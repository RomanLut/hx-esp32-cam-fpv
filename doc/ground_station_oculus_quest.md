# Oculus Quest Ground Station

[Native OpenXR Oculus Quest 2/3 GS application](https://romanlut.github.io/hx-esp32-cam-fpv/#downloads) supports both **RAW Broadcast mode** with a USB Wi-Fi adapter (tested: **RTL8812AU/RTL8821AU/RTL8822BU/RTL8812BU/RTL8812EU**; see [supported USB adapters](/README.md#androidoculus-questoculus-go-supported-network-cards)), and **APFPV mode** using the built-in **Oculus Quest** Wi-Fi.

Dual adapters are supported.

The lens and screen quality of the Oculus Quest is significantly better than that of most FPV goggles.

The main downside of the **Oculus Quest** is the need to carry VR controller, since there is currently no other practical way to navigate the Oculus system menus. Hand tracking can be used instead, but its performance is poor under direct sunlight.

**USB Serial** in **OTG USB port** can be used to transfer Mavlink stream.

> [!NOTE]
> **Raw Broadcast** mode works only with one of the [supported USB adapters](/README.md#androidoculus-questoculus-go-supported-network-cards).

![oculus gs](/doc/images/oculus_gs.jpg "oculus gs")

# Building Oculus Quest GS 

Dual rtl8812AU adapters GS with hx-esp32-now-rc mavlink receiver and GPIO joystick and buttons.

![oculus gs](/doc/images/oculus_gs1.jpg "oculus gs1")
![oculus gs](/doc/images/oculus_gs2.jpg "oculus gs2")
![oculus gs](/doc/images/oculus_gs3.jpg "oculus gs3")
![oculus gs](/doc/images/oculus_gs4.jpg "oculus gs4")
![oculus gs](/doc/images/oculus_gs5.jpg "oculus gs5")

