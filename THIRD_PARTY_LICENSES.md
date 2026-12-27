# Third-party components and licenses

The project itself is licensed under GPL-3.0-or-later ([LICENSE](/LICENSE)). Code inherited from
v0.6.5 and earlier also carries the original MIT notice ([LICENSE-MIT](/LICENSE-MIT)).

The components below are distributed with the sources or linked into the binaries. Each keeps its
own license; where the component ships a license file, it is the authoritative text.

## Air firmware (ESP32)

| Component | Location | License |
|---|---|---|
| ESP-IDF (build framework, via PlatformIO) | not in the repository | Apache-2.0 |
| esp32-camera | [components/esp32-camera](/components/esp32-camera) | Apache-2.0 ([LICENSE](/components/esp32-camera/LICENSE)) |
| esp_tinyusb | [components2/esp_tinyusb](/components2/esp_tinyusb) | Apache-2.0 ([LICENSE](/components2/esp_tinyusb/LICENSE)) |
| zfec (FEC), derived from Luigi Rizzo's fec | [components/common/fec.cpp](/components/common/fec.cpp), [fec.h](/components/common/fec.h) | zfec: GPL-2.0-or-later or TGPPL (Zooko Wilcox-O'Hearn, Allmydata, Inc.); Rizzo's BSD-style notice is kept in fec.cpp |

## Ground station (all platforms)

| Component | Location | License |
|---|---|---|
| Dear ImGui (and its bundled fonts) | [components_gs/imgui](/components_gs/imgui) | MIT ([LICENSE.txt](/components_gs/imgui/LICENSE.txt)); the GLFW example library is zlib ([COPYING.txt](/components_gs/imgui/examples/libs/glfw/COPYING.txt)); the fonts in misc/fonts carry their own licenses (see imgui/docs/FONTS.md) |
| Roboto Medium (menu font) | [components_gs/shared/core/roboto_medium_font.h](/components_gs/shared/core/roboto_medium_font.h), generated from [Roboto-Medium.ttf](/components_gs/imgui/misc/fonts/Roboto-Medium.ttf) | Apache-2.0, Copyright Google |
| {fmt} | [components_gs/fmt](/components_gs/fmt) | MIT, Copyright (c) 2012 - present, Victor Zverovich (text in format.h) |
| OpenCV 4.13.0 | [OpenCV/OpenCV](/OpenCV/OpenCV) (submodule), prebuilt libOpenCVWrapper.so in [OpenCV/OpenCVWrapper](/OpenCV/OpenCVWrapper) | Apache-2.0 |
| libjpeg-turbo (built from OpenCV's 3rdparty) | [components_gs/libjpeg_turbo](/components_gs/libjpeg_turbo) | IJG License, BSD-3-Clause, zlib (OpenCV/OpenCV/3rdparty/libjpeg-turbo/LICENSE.md) |
| LodePNG | [components_gs/utils/lodepng.cpp](/components_gs/utils/lodepng.cpp) | zlib, Copyright (c) 2005-2022 Lode Vandevenne |
| mINI | [components_gs/utils/ini.h](/components_gs/utils/ini.h) | MIT, Copyright (c) 2018 Danijel Durakovic |
| Radiotap parser | [components_gs/utils/radiotap/radiotap.cpp](/components_gs/utils/radiotap/radiotap.cpp) | Copyright 2007 Andy Green; upstream is dual GPL-2.0 / BSD (the file carries no license text) |
| ieee80211_radiotap.h | [components_gs/utils/radiotap/ieee80211_radiotap.h](/components_gs/utils/radiotap/ieee80211_radiotap.h) | BSD-3-Clause, Copyright (c) 2003, 2004 David Young |
| Snapdragon Game Super Resolution 1 (adapted shader, and the same for the processor) | [components_gs/shared/gs_video_shader_renderer.cpp](/components_gs/shared/gs_video_shader_renderer.cpp), [gs_analog_enlarger.cpp](/components_gs/shared/gs_analog_enlarger.cpp), [gs_analog_neon.h](/components_gs/shared/gs_analog_neon.h) | BSD-3-Clause, Copyright (c) 2023, 2025 Qualcomm Innovation Center, Inc. ([text below](#snapdragon-game-super-resolution)) |

## Android, Oculus Go and Quest ground stations

| Component | Location | License |
|---|---|---|
| devourer (userspace RTL88xx / MT7612U Wi-Fi driver) | [components_gs/android_shared/devourer](/components_gs/android_shared/devourer) | GPL-2.0 ([LICENSE](/components_gs/android_shared/devourer/LICENSE)); see the note below |
| MediaTek MT7612U firmware | [components_gs/android_shared/assets/mt7612u_firmware](/components_gs/android_shared/assets/mt7612u_firmware) | Redistributable binary ([LICENCE.ralink-a-mediatek-company-firmware](/components_gs/android_shared/assets/mt7612u_firmware/LICENCE.ralink-a-mediatek-company-firmware)) |
| libusb 1.0 (prebuilt) | [components_gs/android_shared/third_party](/components_gs/android_shared/third_party) | LGPL-2.1-or-later |
| libpcap headers | [android_gs/app/src/main/cpp/third_party/include](/android_gs/app/src/main/cpp/third_party/include) | BSD-3-Clause |
| libsodium headers | [android_gs/app/src/main/cpp/third_party/include](/android_gs/app/src/main/cpp/third_party/include) | ISC |
| Oculus VrApi (headers and loader, Oculus Go) | [oculus_go_gs/app/src/main/cpp/third_party/vrapi](/oculus_go_gs/app/src/main/cpp/third_party/vrapi) | Oculus SDK License, proprietary ([LICENSE.txt](/oculus_go_gs/app/src/main/cpp/third_party/vrapi/LICENSE.txt)) |
| OpenXR headers (Quest) | [oculus_quest_gs/app/src/main/cpp/third_party/openxr](/oculus_quest_gs/app/src/main/cpp/third_party/openxr) | Apache-2.0 OR MIT |
| OpenXR loader for Android 1.1.59 (Quest, Maven dependency) | not in the repository | Apache-2.0 |

## Linux ground station (system libraries, not in the repository)

| Component | License |
|---|---|
| SDL2 | zlib |
| FreeType | FreeType License (FTL) or GPL-2.0 |
| libpcap | BSD-3-Clause |
| zlib | zlib |

## Web flasher

| Component | Location | License |
|---|---|---|
| espwebtool | [web/espwebtool](/web/espwebtool) | Apache-2.0 ([LICENSE](/web/espwebtool/LICENSE)) |

## OSD fonts

The font images in [assets_gs/osd_fonts](/assets_gs/osd_fonts) (INAV_default_24, the WS_* fonts in
Walksnail format, font_btfl, user_ardu_24) are flight-controller OSD fonts. Their sources and
licenses are not recorded in the repository yet.

## License compatibility notes

- devourer's Realtek-derived files are licensed under GPL version 2 without the "or later" clause,
  and the MT7612U files carry `SPDX-License-Identifier: GPL-2.0-only`. GPL-2.0-only code cannot be
  combined with Apache-2.0 code (OpenCV, the OpenXR loader) or with GPL-3.0 code in one binary.
  The Android, Oculus Go and Quest ground station binaries that link devourer together with
  OpenCV therefore have an open license conflict. It is not resolved by this project's license
  change.
- The Oculus VrApi loader is proprietary. The committed libvrapi.so is the Oculus Go's own
  /system/lib64/libvrapi.so, used only to link against the copy in the device's OS image, which
  falls under the GPL-3.0 System Library exception.
- Apache-2.0 components (ESP-IDF, esp32-camera, esp_tinyusb, OpenCV) are compatible with
  GPL-3.0-or-later.

## Walksnail Avatar

How the radio link of the Walksnail Avatar works was learned from
[AVATAR-OPENRF](https://github.com/Fire18Parrot/AVATAR-OPENRF) by Fire18Parrot (GPL version 2, without the "or later"
clause): its documentation, and the numbers and rules of the protocol in its sources. The code in
[components_gs/avatar](/components_gs/avatar) was written for this project.

For some numbers of the protocol no rule is known, so they could not be computed. These tables have the values that
AVATAR-OPENRF found out:

- [avatar_tables.inc](/components_gs/avatar/avatar_tables.inc): the order of the bits inside a code word.
- [avatar_beacon_tables.inc](/components_gs/avatar/avatar_beacon_tables.inc): which bit each carrier of the beacon
  has, the check equations of its code, and its reference signs and first samples.

"Walksnail" and "Avatar" are names of their owner. This project has no connection to the manufacturer.

## Snapdragon Game Super Resolution

```
Copyright (c) 2023, Qualcomm Innovation Center, Inc. All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice,
   this list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

3. Neither the name of the copyright holder nor the names of its contributors
   may be used to endorse or promote products derived from this software
   without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.
```
