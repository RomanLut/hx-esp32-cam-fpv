# OpenIPC mode in the Android ground station apps

Status: phases 1-7 implemented on `development` and tested on an Oculus Go with an
RTL8812BU adapter and an OpenIPC camera (RunCam WiFiLink, wfb-ng firmware for phases 1-6,
apfpv firmware greg10.2 for phase 7). The plan
was revised after an independent review (Codex gpt-6.3-astra, 21 findings; the decisions
below answer them). This document describes the code as built.

## Goal

One app per Android platform (phone `android_gs`, `oculus_go_gs`, `oculus_quest_gs`)
receives both esp32-cam-fpv air units and OpenIPC cameras (wfb-ng and APFPV links).
The Linux GS is out of scope. No audio.

- OpenIPC code is separate and optional: `components_gs/openipc`, built only when CMake
  option `GS_ENABLE_OPENIPC` is on (default on for Android apps).
- PixelPilot (OpenIPC's Android GS) is a pinned, unmodified submodule at
  `external/PixelPilot`. Updates are taken by bumping it (see "Updating PixelPilot").
- Exactly one devourer: the vendored `components_gs/android_shared/devourer`. PixelPilot's
  own devourer submodule is never checked out or built.
- Activities, USB permission and attach handling, the adapter allowlist and the keep-alive
  service are shared (`gscommon`). No PixelPilot Java code is used.
- GS postprocessing and lens correction apply to OpenIPC video, so the video goes through
  the shared renderer, not a direct compositor surface layer.

## User-visible behaviour

- "Search & Connect..." stays the first main-menu row. Its Mode row lists ESP32 RAW
  Broadcast, ESP32 APFPV, OpenIPC WFB-ng and OpenIPC APFPV (plus the existing Wifi
  Channel Scan and, last, Test modes). Search in OpenIPC WFB-ng mode hops the channels and stays on the first one
  where at least 5 frames of the configured link id authenticate (session key and data
  decrypt). Each channel is listened to for 450 ms from the moment an adapter has applied
  it with the configured width and is past its 1 s bring-up after a USB start (a retune
  that does not finish in 3 s gives the channel up); any frame of the link
  id extends that to 1.6 s, the session key interval. wfb-ng traffic of other links is
  noted in the result. The found channel is saved and becomes the adapters' start
  channel, like a menu choice. The link counts as alive only on authenticated frames.
  Search in OpenIPC APFPV mode is done at once while the GS is joined to the camera;
  otherwise the station restarts with a sweep of every channel after the remembered one
  and the camera's boot channels (165, 157), for up to 40 s ("Connected on channel N").
- In OpenIPC mode the main menu is the OpenIPC menu: Search & Connect..., Wifi Channel,
  Camera Settings... (Picture...: the camera's video settings, see below, and Lens
  Correction...; Link... in WFB-ng mode: the camera's STBC and LDPC, see below; OSD...:
  font, Mavlink OSD on/off (it hides the MSP OSD too), Mavlink Elements... for the MAVLink
  element positions, detected protocol; Record on Camera), Ground Station Settings.... (The esp32 menu names its pages Camera Settings... and Ground Station
  Settings... too.) In OpenIPC APFPV mode Wifi Channel moves the
  camera's access point while joined (`set_ap_channel` to the camera's air_man on TCP
  12355; the station follows the channel switch) and only sets the channel to look on
  while not joined. Ground Station Settings is the shared esp32 page (display,
  postprocessing, recordings and playback, Exit); rows that only apply to JPEG video are
  hidden, and air-unit keys (air recording, resolution cycling) do nothing. Its Wifi and
  UART Settings... (esp32 band, TX power and interfaces) is replaced in the OpenIPC modes
  by Link and Wifi Settings... and Telemetry.... Link and Wifi Settings holds the GS
  side of the camera link: in WFB-ng mode TX Adapter (the one adapter that
  transmits, all adapters receive; the same GS setting as in the esp32 RAW mode, "auto"
  is the first adapter, and a failed send is retried on another adapter),
  GS Bandwidth (20/40 MHz; must match the width set on the camera), FEC Adaptation, the
  TX power of each adapter (the same two values in all modes), MCS and GS TX STBC/LDPC of the uplink, the link id and a short
  status (key error, adapters and RSSI); in APFPV mode APFPV Adapter, TX Power of each adapter, Max Width
  (20/40/80 MHz, the widest the station accepts), Full Scan on Loss
  (sweep all channels when the camera is not where it was), the SSID and the join
  state. The main menu shows the same short status. Telemetry... has Telemetry UART,
  HXRC BLE Key, BLE Telemetry Share and the telemetry counters (detected protocol,
  bytes camera -> GS and GS -> camera).
- With two USB receivers, the WFB-ng upper OSD shows `GS:-42/-48` in adapter
  order. Each value is the latest RSSI in dBm for the configured link on the
  displayed channel during the last one-second interval. A missing reading shows
  as `?`. With one receiver the OSD keeps the single dBm value.
- Statistics: in the OpenIPC modes Debugging has only Toggle Statistics (the packet
  map items show esp32 FEC blocks). The Statistics overlay shows per-second graphs
  (bitrate, frame rate, packets, FEC-restored and lost packets, last minute) and the
  link rows: WFB-ng channel and width, link id, key, adapters, TX adapter, RSSI, video
  format, frame rate, bitrate, decoded frames, RX drops (worker queue full), packets,
  FEC ("10/15, 3 fixed": data / all packets of a block, as the camera announces them, and
  the repaired packets), lost, decrypt errors, uplink sent/failed, adaptive-link reports and the
  telemetry protocol and bytes; APFPV the SSID, GS and camera addresses, joined camera
  and channel, the counters it has and the camera's reply to the last command. The same
  rows are in the MCP snapshot (`openipc_stats`).
- Camera video settings (both OpenIPC modes): Camera Settings reads the camera's Resolution,
  FPS, Codec (H264/H265), Flip and
  Mirror from majestic's web API (`GET /api/v1/config.json`, Basic auth as root) and
  writes a change with `POST /api/v1/config` (`{"video0":{"fps":90}}`), then reads the
  settings back; a size, fps or codec change makes majestic rebuild its streams. A value
  that reads back unchanged shows "Not saved: camera ignored it" (the bitrate excepted:
  alink changes it on the fly). The APFPV firmware (greg10.2) takes that POST with 200
  and does nothing, and its `/api/v1/set` lasts only until majestic restarts, so an
  APFPV camera shows its own controls instead, as its web UI and PixelPilot do: Video
  Mode, one of the modes air_man_ap lists (`get_all_video_modes` on TCP 12355, e.g.
  "16:9 1080p 60 50HzAC": size, fps, exposure and crop together), set with
  `set_simple_video_mode '<mode>'` (air_man_ap writes the values, reloads majestic,
  restarts aalink and msposd and keeps the mode across reboots; about 6 s); Flip Image,
  flip and mirror together through `/cgi-bin/aalinkFPV-cli-maj.cgi?action=set&value=`
  (majestic ends a CGI when the client half-closes, so that request is sent without a
  FIN); Bitrate "(aalink)" and Codec as read-only lines. Record on Camera (both
  firmwares) switches majestic's recorder (`records.enabled`: MP4 files to
  `records.path`, by default the SD card `/mnt/mmcblk0p1/%F`, split every `split`
  minutes, up to `maxUsage` % of the card; majestic will not record to internal flash).
  There is no start/stop command, so the setting is the switch: on wfb-ng firmware the
  POST saves it (recording also starts at the next boot until switched off), on APFPV
  firmware `/api/v1/set?records.enabled=` lasts until majestic restarts (a reboot or a
  video mode change ends recording). Not yet tried with a card: the RunCam has none, so
  it is not known whether majestic starts recording at once or after a restart. In
  WFB-ng mode the HTTP goes over the wfb-ng tunnel itself (TCP from 10.5.0.3 to
  10.5.0.10:80, see WFB-ng receive and transmit), with no VPN or Android network
  involved; in APFPV mode over the station's TCP client to the camera's address (port
  80, as the key frame requests). Nothing changes on the camera. Opening Camera Settings tries the passwords in order: the one that
  last worked for the camera (`[openipc_camera_<key>] camera_password`), then
  `[openipc] camera_passwords` (default `12345,12345678`); the one that works is stored
  for the camera. When none works, the Oculus Go asks "Enter it on the keyboard?" first
  (Yes / No, so a user without a controller is not left in a text field) and then opens
  an on-screen keyboard (`GS_MENU_KEYBOARD`, Go only: VrApi apps have no system
  keyboard) that works with the volume buttons alone: Vol+ / Vol- next / previous key,
  walking the grid column by column (past the end of a column to the next one), Vol+
  held: type the key, Vol- held: cancel, Vol+ held 3 s: OK, Vol- held 3 s: delete the
  last character. Other apps show "Set camera_passwords in gs.ini". APFPV key frame
  requests use the password that worked here, else `apfpv_web_login`. The
  camera's alink sets bitrate, FEC and radio rate together from the GS reports
  (`/etc/txprofiles.conf`), so the menu has no bitrate setting. The GS has no switch for the reports: without them alink goes to its
  fallback profile (1 Mbit/s, MCS 0, FEC 2/3) after a second. A fixed bitrate needs alink
  stopped on the camera (`alink_drone &` in `/etc/rc.local`).
- Camera radio settings (WFB-ng): Camera Settings -> Link shows STBC and LDPC of the
  camera's `/etc/wfb.yaml`, read from the web UI's page (`GET /cgi-bin/wfb.cgi?tab=broadcast`,
  the checkboxes `stbc` and `ldpc`) and saved with its form (`POST /cgi-bin/wfb.cgi`,
  `action=update&ldpc=1`, answered with a 303). alink has no column for them: it reads them
  at its start and repeats them in every `set_radio`, so a saved value is in effect after a
  camera restart. "Restart Camera to Apply" appears while the saved values differ from those
  in use (`POST /cgi-bin/restart.cgi`); the GS sees the restart by the uptime in `/metrics` (an empty page while the image sensor gives no picture: then by the camera going away and answering again),
  not by a missing reply, and waits up to two minutes. STBC needs two TX antennas on the
  camera. MCS, FEC and channel width of the camera are not offered: alink overrides them from
  `/etc/txprofiles.conf`. Firmware without that page shows "Not available on this camera".
- Telemetry forwarding: every telemetry datagram from the camera (wfb-ng radio port
  0x10, APFPV UDP 14550) is also written to the GS telemetry UART and the BLE telemetry
  share, as in the esp32 modes. In WFB-ng mode the GS telemetry input (USB UART, HXRC
  BLE, the share client's MAVLink) goes to the camera on radio port 0x90 (k=1 n=2, as
  wfb-ng's ground mavlink stream), where `wfb_rx -p 144` hands it to UDP 14550. It
  reaches the flight controller only with the camera's telemetry router `mavfwd`
  (`wifibroadcast cli -s .telemetry.router mavfwd`); the default `msposd` only sends
  telemetry down and leaves 14550 unread. OpenIPC APFPV has no uplink yet: the bytes
  are drained and counted as not sent.
- Lens correction: OpenIPC cameras have no air config, so their lens profile (Enabled,
  coefficients, Calibrate) is kept in the GS settings per camera, like the OSD settings
  below. A camera without its own profile uses the one in `[openipc]` (also where a
  change goes while the camera is not known yet). esp32 cameras keep theirs in the air
  config as before.
- Settings live in the `[openipc]` section of the GS settings file, the per-camera ones
  in `[openipc_camera_<key>]` (see below). The code is shared
  (`gs_openipc_config.h`), so the menu and the file work with `GS_ENABLE_OPENIPC` off.
- OSD settings per camera: an esp32 air unit keeps its font in its own config, as
  before. An OpenIPC camera has no air config, so its OSD settings (OSD on/off, font,
  MAVLink element positions) and its lens profile are stored in the GS settings per camera: per link id in
  WFB-ng mode (`[openipc_camera_link_<id>]`; wfb-ng frames carry no MAC address), per
  access point BSSID in APFPV mode (`[openipc_camera_ap_<bssid>]`). Cameras that should
  keep different settings over wfb-ng need different link ids (with the default link
  id every camera is the same camera to the GS). A camera without its own settings
  uses the layout in `[openipc]` and the GS font (`[gs] osd_font`); its section is
  written when one of them is changed for it. While an APFPV camera is not joined yet
  (not known), OSD changes go to the `[openipc]` layout. Camera Settings shows the
  current camera key.
- OSD: msposd (MSP DisplayPort) is drawn with the existing fonts; MAVLink telemetry is
  drawn into a GS-side virtual DisplayPort grid with per-element Show/X/Y menus. The
  values are drawn the way INAV's own OSD draws them, with INAV's symbol glyphs
  (`osd_symbols.h`: satellites, battery icon, V/A/mAh, altitude and distance units,
  km/h, m/s, heading, throttle, roll/pitch, RSSI, home), so the camera needs an INAV
  font (INAV_*, WS_INAV_*, WS_IN_*); Betaflight and ArduPilot fonts have other symbols
  at those codes.
- Recording writes MP4 (no re-encoding); the Recordings list shows AVI and MP4 together;
  playback of both goes through the same renderer (postprocessing applies). Starting a
  recording asks the camera for a keyframe in an adaptive-link report, so it does not
  wait for the next GOP. An APFPV camera is asked over HTTP (majestic
  `GET /request/idr`).

## Architecture

### Build layout

```
external/PixelPilot/                 submodule, pinned, untouched (nested: wfb-ng only)
components_gs/openipc/
  cmake/openipc.cmake                source lists, copies of PixelPilot sources, prebuilts
  compat/                            devourer API shims (IRtlDevice -> IRadio, CreateRadio)
  cpp/                               GS glue (see below)
components_gs/shared/gs_openipc_config.*  settings + IOpenIpcControl (menu <-> transport)
```

PixelPilot sources compiled: wfb-ng `rx.cpp`, `wifibroadcast.cpp`, `zfex.c` (FEC,
decryption, aggregation), `TxFrame.cpp` (the `Transmitter` FEC/encryption base only),
`SignalQualityCalculator.cpp`, videonative `parser/` and `NALU/` (RTP depacketizer, H.26x
NAL parsing), `BufferedPacketQueue.h`, `helper/AndroidMediaFormatHelper.h`, `minimp4.h`.
`StaLink.cpp` (APFPV station: scan, open-system authentication, association, ARP/ICMP,
UDP forwarding to loopback ports, TCP requests to the camera). Not compiled:
`WfbngLink.cpp`, `VideoPlayer.cpp`, `VideoDecoder.cpp`,
`AudioDecoder`, `RxFrame.cpp`, wfb-ng `radiotap.c` (devourer's `Radiotap.c` defines the
same iterator symbols), PixelPilot's mavlink module and libpcap (`rx.cpp` references a few
pcap functions in code we never run; `pcap_stubs.c` satisfies them, so the API-24
`getifaddrs` import of the prebuilt libpcap never enters the app). libsodium is
PixelPilot's prebuilt shared library; libusb is the GS's own.

PixelPilot's sources include devourer by relative path. As in the hxPixelPilotVR
prototype, they are copied into the build tree at configure time so those includes
resolve through `compat/` instead of PixelPilot's pinned devourer.

### Radio sharing (review findings 2, 5, 14)

The RTL adapter stays owned by `AndroidRawBroadcastTransport`. It gets a frame mode:
`Esp32` (current behaviour) or `OpenIpcWfb` (deliver every 802.11 data frame whose
addresses carry the wfb-ng `'W','B'` + channel-id signature, after length and
`fcs_present` checks, to an OpenIPC frame sink), or `OpenIpcStation` (the adapter is
handed to the APFPV station, see "OpenIPC APFPV"). Devourer's patched `StopRxLoop()` is
sticky, so a mode switch between ESP32 RAW and the OpenIPC modes stops the adapters; Kotlin's
`RawBroadcastUsbController` treats all of them as USB-radio kinds and reopens them on its
next pass (the same path as today's RAW/APFPV switch). The libusb RX callback never takes
the bridge mutex: the OpenIPC sink copies into a bounded queue drained by the OpenIPC
worker thread. Channel and TX power go through the transport's existing channel worker.
Bandwidth 40 MHz is added to the channel request.

### Protocol dispatch (finding 4)

The bridge's runtime thread runs the esp32 session only for esp32 kinds. For OpenIPC kinds
it skips esp32 control TX, frame assembly and esp32 statistics; `OpenIpcSession` owns
its worker thread, statistics and link state, and is polled for overlay data.

### WFB-ng receive and transmit (findings 1, 6, 15)

- `gs.key`: the default key from the PixelPilot submodule
  (`app/src/main/assets/gs.key`) is packaged as an asset and copied to the app files dir
  on first start; a user key can replace it. `sodium_init()` runs before the first
  aggregator. A missing/invalid key is reported in the OSD instead of throwing.
- Aggregators: a local `Aggregator` subclass overrides `send_to_socket` and hands each
  payload to a callback: radio port 0 video, 0x10 telemetry (msposd/MAVLink), 0x20 tunnel.
  Channel id `(link_id << 8) | port`, link id 7669206 by default.
- Video RTP goes through PixelPilot's `BufferedPacketQueue` (bounded reorder) and
  `H26XParser` (`onAccessUnitEnd` on the RTP marker) into the GS decoder.
- TX: a `Transmitter` subclass whose `injectPacket` prepends radiotap + 802.11 headers and
  sends through the raw transport's failover TX path, one per radio port: telemetry
  (radio port 0x90, k=1 n=2, GS telemetry input to the camera) and the tunnel (radio port 160,
  k=1 n=5): adaptive-link reports (port of the prototype's `hxvr_link_glue.cpp`: IPv4/UDP
  10.5.0.3:9998 -> 10.5.0.10:9999, 2-byte length framing). A changed 4-letter IDR code
  in the report makes the camera send a keyframe (used when a recording starts).
- Tunnel TCP (`openipc_tunnel_tcp.cpp`): a minimal TCP client in the IP packets of the
  tunnel, for the camera's web API (`openipc_camera_control.cpp`, on its own worker
  thread). One connection per HTTP/1.0 request, MSS 1200 (the camera's wfb_tun MTU is
  1443), a new ephemeral port each time; our segments are retransmitted go-back-N after
  a timeout (1 s, doubling to 4 s), the camera's are taken in order and every one is
  ACKed (a gap gives duplicate ACKs, so the camera resends). The reply ends with the
  camera's FIN or at its Content-Length. Received tunnel payloads (2-byte length + IP
  packet records) reach the client on the session worker; its packets go out through
  the session queue (`OpenIpcSession::sendTunnelIp`), so the link stays on one thread.
- `SignalQualityCalculator` is fed per received frame (RSSI/SNR) and with FEC counter
  deltas from the aggregators once per report.

### Video decode and display (findings 3, 7, 8)

- GS-owned `OpenIpcVideoDecoder` (NDK `AMediaCodec`, API 21): access-unit input, CSD from
  VPS/SPS/PPS, low-latency format keys, output thread joined before the codec is stopped
  and deleted, codec errors checked.
- Output: a Java `SurfaceTexture` on an OES texture created on the renderer's GL thread
  (API 24/25 has no NDK `ASurfaceTexture`). `onFrameAvailable` (on a handler thread)
  wakes the renderer through a generation-checked native call. The renderer latches the
  image (`updateTexImage`, transform matrix), converts OES to the renderer's 2D video
  texture with one blit pass (`gs_oes_blit`), and then runs the unchanged
  `VideoShaderRenderer` (lens correction, stabilization transform, dithering, brightness,
  VR). When the GL context is recreated the decoder is released first, then the
  SurfaceTexture.

### Session / runtime boundary

`OpenIpcWfbTransport` and `OpenIpcApfpvTransport` are the transport kinds. Both derive
from `OpenIpcTransportBase` (session start/stop, recording, playback suspension, OSD,
status lines and overlay chips) and own an `OpenIpcSession` (queue + worker thread,
WFB link for wfb-ng, video pipeline, telemetry/OSD parser, MP4 writer, statistics).
Shared code (menu, MCP) reaches it through `IOpenIpcControl` (`s_openipcControl`,
`gs_openipc_config.h`), which stays null when `GS_ENABLE_OPENIPC` is off and then
hides the OpenIPC mode.

### OpenIPC APFPV (phase 7)

The apfpv camera firmware runs a Wi-Fi access point ("OpenIPC", camera 192.168.0.1) and
majestic pushes RTP to 192.168.0.10:5600. The GS does not use Android Wi-Fi: the USB
adapter joins the access point as a station through PixelPilot's `StaLink`, on the same
devourer device the raw transport owns.

- Ground Station Settings > Link and Wifi Settings > APFPV Adapter selects the USB
  slot for both TX and RX. `apfpv_adapter` saves Auto (0, slot 1), 1 or 2
  independently of TX Adapter. The GS assigns slots by USB vendor and product
  ID, then by device name for identical radios. It keeps slots across USB resets
  during a switch. Unplugging or replacing radios can change their numbering.
  A missing selected slot waits for an adapter. Changing
  slots releases the old station and rejoins the camera on the new radio.
- The raw transport's frame mode `OpenIpcStation` hands the selected adapter to a station
  runner (`setStationRunner`) instead of the monitor-mode bring-up: `InitWrite` at 20
  MHz, TX power, `SetAckResponder(own MAC)`, `StaLink::start()`, then devourer's RX loop
  feeding `StaLink::onRx`. Other adapters stay idle. The channel worker never retunes
  in this mode (StaLink owns the channel).
- StaLink forwards camera UDP ports 5600 (video) and 14550 (telemetry) to two loopback
  sockets of the transport; a receive thread passes the datagrams to
  `OpenIpcSession::enqueueDatagram` (session source `Udp`: no WFB link; RTP gaps are
  counted as lost packets).
- Camera requests run on a command thread: keyframe (`GET /request/idr`, Basic auth
  from `apfpv_web_login`), channel change (`set_ap_channel N` to air_man, TCP 12355).
  A recovered link (StaLink recoveries) also asks for a keyframe.
- The joined channel is saved as `apfpv_channel`, so the next start looks there first.
  The station MAC is generated once and saved (`apfpv_own_mac`).
- Camera preparation: the stock firmware runs WPA2 with DHCP; PixelPilot's
  `tools/apfpv-open-static-cam.sh` (run once over ssh) makes the access point open with
  static addresses, which StaLink needs.
- The camera draws its OSD into the video (msposd `-z`), so no telemetry stream
  reaches the GS. Its adaptive link (aalink) works from the camera's own RSSI; it also
  lowers the bitrate (to 100 kbps) and the frame rate when the camera passes its
  HIGH_TEMP limit, which a camera without airflow reaches on the bench.

### OSD (findings 12, 13)

- The MSP parser was extracted from the air firmware into `components/common`
  (`msp_stream_parser`, `msp_displayport`) with the jumbo-frame overflow and the v2 flag
  CRC bugs fixed; air firmware and GS share it.
- Telemetry auto-detect keeps per-protocol parser state: a stream that produces valid MSP
  frames is MSP, valid MAVLink frames is MAVLink. MSP takes precedence while its frames
  keep coming; MAVLink takes over after 3 s without MSP, so a stray MSP frame (the camera
  sends a stale FEC block when new input arrives) does not pin the detection.
- MSP: DisplayPort writes go into a GS-side work grid of the `FlightOSD` size (53x20;
  cells outside are dropped), published atomically on DRAW_SCREEN and drawn by
  `FlightOSD` with the selected font.
- MAVLink: values from HEARTBEAT, SYS_STATUS, BATTERY_STATUS, GPS_RAW_INT,
  GLOBAL_POSITION_INT, VFR_HUD, ATTITUDE, RC_CHANNELS, RADIO_STATUS, HOME_POSITION,
  STATUSTEXT are
  written as font glyph strings into the same canvas (virtual DisplayPort). Menu
  Camera Settings... > OSD... > Mavlink Elements...: per element Show, X, Y;
  "Reset Layout". Stored per camera in the GS settings.
  Layout preview: while Mavlink Elements... or one of its element pages is open, every
  shown MAVLink element is drawn, with the received values where there are any and
  sample values otherwise, also with Mavlink OSD Off or without telemetry. An MSP screen
  is hidden meanwhile and comes back when the pages are left. Hidden elements stay
  hidden.
  A current the flight controller does not measure (-1) is not drawn as 0.0A. RSSI shows
  RC_CHANNELS while it is fresh (3 s), otherwise RADIO_STATUS; a stale RC value alone is
  not shown. Time alone redraws the OSD too: an expiring RC value or status text is
  removed also when no telemetry arrives any more. SYS_STATUS voltage UINT16_MAX is
  "no battery monitor", not 65.5 V.

### Recordings and playback (findings 9, 10, 11)

- Recording: OpenIPC writes fragmented MP4 with minimp4 (compiled in exactly one
  translation unit), complete access units, started at a keyframe with parameter sets,
  through the same MediaStore file descriptor path as AVI. Sample durations come from
  the RTP timestamps (90 kHz, the MP4 timescale), so bursty packet loss does not stretch
  the recording; the movie header duration is patched when the file is closed (each
  mvhd/tkhd/mdhd is checked to be long enough for its version's fields; otherwise the
  header is left as minimp4 wrote it). Each recording measures its own frame interval
  (the fallback duration does not carry over from the previous file). When the camera
  changes the parameter sets (a new resolution), the recorder closes the file and holds
  the pictures from the next keyframe on in memory; the next transport poll opens
  `<name>_2.mp4` (`_3`, ...) for them. The track size is read from the SPS. A file
  cut off by a crash stays playable up to its last complete fragment. Start, stop,
  mode switches and transport teardown finish a recording under one recording mutex;
  a recording that closes itself (write error, storage full) is finalized on the next
  transport poll.
- Listing shows `.avi` and `.mp4`. Playback is dispatched by file extension:
  AVI keeps the existing JPEG path; MP4 is read by `FragmentedMp4Reader` for fragmented
  files (the GS's own) and `AMediaExtractor` otherwise (no API-28 `getSampleSize`;
  buffer-sized reads), into a decoder on the same SurfaceTexture, with pause, speed and
  step forward. At the end of an MP4 the last picture stays paused and the speed stays
  0x (the player has returned); a file without samples or without a decoded picture is
  reported as broken. Mode switches finalize recordings; playback is independent of the radio
  mode and keeps running. The playback decoder takes the external video surface from the
  live decoder, and the surface returns to the live decoder when playback detaches (the
  consumer registry remembers the displaced consumer, so this does not depend on the
  transport noticing a short playback).

### Postprocessing in OpenIPC mode (finding 20)

| Feature | OpenIPC |
|---|---|
| Lens correction, brightness, VR, flip | as-is |
| Adaptive dithering | strength from level only (no JPEG quality), no deblocking |
| Stabilization | 640-wide RGBA readback of the latched frame, transform scaled to full size |
| Lens calibration | full-resolution RGBA readback of the frame after each capture key |
| JPEG deblocking, RGB565 pipeline, CPU postprocessing | hidden (JPEG-specific) |

## Phases

Phases 1-7 are done.

1. Build: submodule, `openipc.cmake`, compat, pcap stubs; API-level symbol check on the
   linked libraries (Go 24/25, phone 23, Quest 24).
2. First video: OpenIPC WFB RX -> decoder -> SurfaceTexture -> renderer; mode selector;
   OpenIPC main menu; key provisioning.
3. Link: channel/bandwidth, channel search (WFB traffic detection vs. successful
   decryption), TX tunnel, adaptive link, TX power.
4. OSD: MSP via the shared parser; MAVLink virtual DisplayPort with element menus.
5. Recording and MP4 playback.
6. Stabilization and calibration readbacks.
7. OpenIPC APFPV: the USB adapter joins the camera's access point as a station
   (PixelPilot `StaLink`), RTP on UDP 5600, keyframe and channel requests to the camera.

## Tests

See [tests/README.md](/tests/README.md).

- Host unit tests (`tests/unit`, run with `tests/unit/run_host_tests.sh` under WSL or
  Linux, ASan/UBSan): MSP parser and DisplayPort, WFB frame matcher, access-unit
  assembly, OpenIPC settings, telemetry (MSP grid, MAVLink decoding, virtual OSD layout),
  MP4 recorder/reader round trip (RTP timing, truncated files, header patch), playback
  pacing, transport kind ids, tunnel TCP against a scripted camera (lost SYN, request
  and reply segments, refusal, timeout), majestic config parsing and requests, the
  camera password order, and the on-screen keyboard.
- On-device tests (`tests/device`, Node over adb + the GS MCP server; `--firmware
  wfb|apfpv` selects the camera's firmware): OpenIPC live video, link status, MSP OSD,
  MAVLink OSD and layout menus (wfb-ng), per-camera OSD font, lens correction and
  calibration capture, channel search (wfb-ng; APFPV: wrong remembered channel and
  Search), APFPV camera channel change, camera video settings (read; Mirror, on APFPV
  firmware Flip Image, changed and restored), Record on Camera switched and restored and the password prompt and keyboard (Go),
  recording and playback, esp32 RAW video, mode switching. Video tests require the snapshot's `video.openipc_decoded_frames`
  (decoder output) and `video.external_frames_shown` (pictures latched and drawn) to
  advance, not only the status line's frame rate.

## Updating PixelPilot

1. `git -C external/PixelPilot fetch && git -C external/PixelPilot checkout <commit>`,
   then `git -C external/PixelPilot submodule update --init app/wfbngrtl8812/src/main/cpp/wfb-ng`.
2. `git -C external/PixelPilot diff --stat <old> <new>`: files listed in
   `components_gs/openipc/cmake/openipc.cmake` are compiled as they are; changes to the
   replaced files (`WfbngLink.cpp`, `VideoPlayer.cpp`, `VideoDecoder.cpp`, ...) must be
   reviewed and ported to the GS glue in `components_gs/openipc/cpp` by hand.
3. Build all three Android apps (a clean configure refreshes the copied sources), run the
   host tests, run the API-level symbol check, test on a camera.
4. If PixelPilot needs a newer devourer API, update the vendored devourer first.

## Licensing

The project is GPL-3.0-or-later; PixelPilot is GPL-3.0; see `THIRD_PARTY_LICENSES.md`.
