#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "core/transport.h"
#include "core/transport_kind.h"
#include "gs_shared_state.h"

void initializeGroundStationConfigDefaults(uint16_t gs_device_id);
void loadSharedSettings(uint16_t gs_device_id);
void commitGround2AirConfig(const Ground2Air_Config_Packet& config);
void applyWifiChannelToSession(Ground2Air_Config_Packet& config);
void applyWifiChannelInstantToSession(Ground2Air_Config_Packet& config, gs::core::ITransport& transport);
void applyGSTxPowerToTransport(gs::core::ITransport& transport);
void performAirUnpair(uint16_t gs_device_id,
                      gs::core::ITransport& transport,
                      uint16_t ignored_air_device_id = 0);
void resetAirPairing(uint16_t gs_device_id, gs::core::ITransport& transport);
gs::core::TransportKind currentTransportKind();
bool switchActiveTransport(gs::core::TransportKind kind);
bool requestSelectedTransportReconnect();
void queueSelectedTransportReconnect();
bool processPendingSelectedTransportReconnect();
void requestTransportReconnectPause();
void releaseTransportReconnectPause();
bool isTransportReconnectPauseRequested();
void setTransportReconnectPauseObserved(bool observed);
bool isTransportReconnectPauseObserved();
// No reception while the user looks at recordings: the processor is free for the playback. The platform code closes the
// radios as if they were unplugged and opens them again afterwards. ESP32 APFPV keeps its Wi-Fi connection and only stops
// the video. The mode, the session and the settings stay.
void setReceptionPaused(bool paused);
bool isReceptionPaused();
// The refresh rate that the headset display is to run at now, 0 without a headset. With Auto / Even motion it fits the
// pictures per second of the camera (cameraRate). With both Autos it fits recordings while the reception is paused: the
// switch then comes when the Playback menu opens and closes, not between the files.
float headsetRefreshRateHz();
// The end of the last pause. The radios start again from then on.
Clock::time_point receptionResumedAt();
void beginSelectedTransportSearchOrConnect(Ground2Air_Config_Packet& config, Clock::time_point& search_tp);
void advanceSelectedTransportSearchOrConnect(Ground2Air_Config_Packet& config,
                                             Clock::time_point& search_tp,
                                             bool& search_done);
void cancelSelectedTransportSearchOrConnect();
bool isSelectedTransportConnected();
std::vector<std::string> copyCurrentTransportInterfaces();
// Name of a USB adapter in the settings file, by its number from 1, and the number of such a name: 0 for "auto" and others.
std::string adapterName(int number);
int adapterNumber(const std::string& interface);
std::string adapterDisplayName(const std::string& interface);
// The line of a connected adapter below the Wi-Fi settings.
std::string adapterStatusLine(const std::string& display_name, bool transmits);
void applySelectedTxInterfaceToTransport();

// Returns the list of UART identifiers currently visible to the platform.
// Linux: paths under /dev (/dev/ttyUSB*, /dev/ttyACM*, /dev/ttyS*, /dev/serial*).
// Android: "<productName> (VID:PID)" entries published by SerialTelemetryUsbController.
std::vector<std::string> listAvailableTelemetryUarts();

// Returns a human-readable label for a telemetry UART identifier (Linux enriches
// /dev/tty paths with the sysfs product name when available).
std::string getTelemetryUartDisplayLabel(const std::string& identifier);

// Notifies the platform layer that the telemetry UART selection changed so it
// can close any open port that no longer matches and probe for the new one.
void applySelectedTelemetryUart();

// Publishes telemetryUart, hxrcBleKey and bleTelemetryShare of s_groundstation_config to
// the platform layer after they are loaded or changed. Android: copied, under a mutex of
// its own, into the snapshot the Kotlin controller reads every sync from the main thread,
// because s_groundstation_config is written by the render thread under the menu mutex,
// which the controller cannot take. Linux reads the config on its own threads: no-op.
void publishTelemetryLinkConfig();

// BLE telemetry share (s_groundstation_config.bleTelemetryShare): the GS advertises as
// "HXGS" and serves a phone app the air-to-GS telemetry; in On mode MAVLink packets the
// phone writes are merged into the uplink. Only Android implements it; Linux reports it
// unsupported.
bool isBleTelemetryShareSupported();

// Forwards air-to-GS telemetry bytes to the phone connected to the share, if it subscribed.
// Called for every outbound telemetry payload, also when no telemetry UART is open.
void shareOutboundTelemetry(const uint8_t* data, size_t size);

// Test hook (MCP gs_inject_telemetry): queues bytes as if the telemetry UART received
// them, so the uplink can be tested without a UART or transmitter. Returns false where
// it is not supported (Linux).
bool injectTelemetryInputForTest(const uint8_t* data, size_t size);
