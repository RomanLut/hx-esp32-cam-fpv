#include "openipc_apfpv_transport.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>

#include "Log.h"
#include "StaLink.h"
#include "devourer/src/DeviceConfig.h"
#include "devourer/src/SelectedChannel.h"
#include "gs_openipc_config.h"
#include "gs_runtime_core.h"
#include "gs_shared_runtime.h"
#include "gs_shared_state.h"
#include "openipc_telemetry.h"
#include "settings_storage.h"

namespace gs::openipc
{

namespace
{

// Ports the OpenIPC apfpv camera sends to on the ground station's IP: majestic's video
// (outgoing udp://192.168.0.10:5600) and MAVLink.
constexpr uint16_t kCameraVideoPort = 5600;
constexpr uint16_t kCameraTelemetryPort = 14550;
// Channels the apfpv camera passes through while it boots: hostapd starts on 157,
// "adapter start" switches to 165, then air_man_ap moves to the stored channel (each by
// a channel switch announcement the station follows). Checked after the remembered one.
const std::vector<uint8_t> kCameraBootChannels = {165, 157};
// air_man_ap's control port ("set_ap_channel <ch>", one command per connection).
constexpr uint16_t kAirManPort = OpenIpcCameraControl::kAirManPort;
constexpr auto kAirManTimeout = std::chrono::seconds(15);
constexpr auto kKeyframeTimeout = std::chrono::seconds(3);
// One request to majestic's settings API (the reply is ~7 KB; a pipeline change takes a
// moment).
constexpr auto kCameraApiTimeout = std::chrono::seconds(8);
// The camera's frames to us keep the RSSI fresh; older readings are not shown.
constexpr int64_t kRssiFreshMs = 2000;
// A Search & Connect that has not joined by then reports the camera as not found.
constexpr auto kSearchTimeout = std::chrono::seconds(40);
// Loopback receive buffer: the station forwards without blocking (MSG_DONTWAIT), so
// bursts at the highest video bitrates must fit.
constexpr int kSocketBufferBytes = 4 * 1024 * 1024;
constexpr size_t kMaxDatagram = 65536;

//===================================================================================
//===================================================================================
// Milliseconds of the steady clock.
int64_t steadyMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

//===================================================================================
//===================================================================================
// Opens a UDP socket on 127.0.0.1 with a kernel-chosen port; returns -1 on failure.
int openLoopbackSocket(uint16_t& port)
{
    const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
    {
        return -1;
    }
    const int buffer = kSocketBufferBytes;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer));
    sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    socklen_t length = sizeof(address);
    if (bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
        getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) != 0)
    {
        close(fd);
        return -1;
    }
    port = ntohs(address.sin_port);
    return fd;
}

//===================================================================================
//===================================================================================
// First line of a reply, for logs and the menu.
std::string firstLine(const std::string& text)
{
    const size_t end = text.find_first_of("\r\n");
    return end == std::string::npos ? text : text.substr(0, end);
}

//===================================================================================
//===================================================================================
// Parses a dotted IPv4 address; false when it is not one.
bool parseIpv4(const std::string& text, std::array<uint8_t, 4>& out)
{
    return inet_pton(AF_INET, text.c_str(), out.data()) == 1;
}

//===================================================================================
//===================================================================================
// A random locally administered unicast MAC for the station.
std::string generateStationMac()
{
    std::random_device device;
    std::array<uint8_t, 6> mac = {};
    for (uint8_t& byte : mac)
    {
        byte = static_cast<uint8_t>(device() & 0xFF);
    }
    mac[0] = static_cast<uint8_t>((mac[0] & 0xFC) | 0x02);
    char text[18];
    std::snprintf(text, sizeof(text), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return text;
}

}

//===================================================================================
//===================================================================================
// Binds the transport to the shared raw-broadcast adapters.
OpenIpcApfpvTransport::OpenIpcApfpvTransport(AndroidRawBroadcastTransport& raw)
    : OpenIpcTransportBase(raw)
{
    // The station's TCP client cannot be cancelled; a request ends at its timeout, or at
    // once when the station stops (deactivate, adapter gone).
    m_camera_control = std::make_unique<OpenIpcCameraControl>(
        OpenIpcCameraApi::Apfpv,
        [this](uint16_t port,
               const std::string& request,
               std::string& reply,
               const std::atomic<bool>* /* cancel */,
               std::string& error)
        {
            const std::shared_ptr<StaLink> sta = station();
            std::array<uint8_t, 4> camera_ip = {};
            if (!sta || sta->state() != StaLink::State::Connected)
            {
                error = "Not joined to the camera";
                return false;
            }
            if (!parseIpv4(s_openipcConfig.apfpv_camera_ip, camera_ip))
            {
                error = "Bad camera IP address";
                return false;
            }
            // air_man_ap reads its command up to our FIN. majestic must not see one before
            // it answers: it ends a CGI (the flip page) when the client half-closes.
            const bool air_man = port == kAirManPort;
            if (!sta->tcpRequest(camera_ip, port, request, air_man ? kAirManTimeout : kCameraApiTimeout, air_man, reply))
            {
                error = "No reply from the camera";
                return false;
            }
            return true;
        });
}

//===================================================================================
//===================================================================================
// Stops the station (its RX thread calls into this object) before the base finalizes
// a recording and stops the session.
OpenIpcApfpvTransport::~OpenIpcApfpvTransport()
{
    m_raw.setStationRunner({});
    {
        std::unique_lock<std::mutex> lock(m_rx_mutex);
        if (m_station_device != nullptr)
        {
            m_station_device->StopRxLoop();
            m_station_exit_cv.wait_for(lock, std::chrono::seconds(3), [this]
            {
                return m_station_device == nullptr;
            });
        }
    }
    // The stopped station released a request in flight; the worker ends at once.
    m_camera_control.reset();
    closeSockets();
}

//===================================================================================
//===================================================================================
// Opens the loopback sockets, switches the adapters to station mode and starts the
// session on the camera's datagrams.
void OpenIpcApfpvTransport::activate()
{
    sanitizeOpenIpcConfig(s_openipcConfig);
    if (!openSockets())
    {
        LOGE("OpenIPC APFPV: could not open the loopback sockets");
    }
    {
        std::lock_guard<std::mutex> lock(m_rx_mutex);
        m_requested_slot = s_openipcConfig.apfpvStationSlot();
        m_station_config = buildStationConfig(s_openipcConfig.apfpv_full_scan);
    }
    {
        std::lock_guard<std::mutex> lock(m_bssid_mutex);
        m_bssid_known = false;
    }
    m_rssi_dbm.store(0);
    m_rssi_sum.store(0);
    m_rssi_count.store(0);
    m_rssi_average_dbm.store(0);
    m_station_status.clear();
    m_connected_channel = 0;
    m_last_recoveries = 0;
    m_camera_key.clear();
    m_search_result.clear();
    {
        std::lock_guard<std::mutex> lock(m_command_result_mutex);
        m_command_result.clear();
    }
    {
        std::lock_guard<std::mutex> lock(m_command_mutex);
        m_commands.clear();
        m_command_stop = false;
    }
    m_command_thread = std::thread(&OpenIpcApfpvTransport::commandLoop, this);
    m_raw.setFrameMode(AndroidRawBroadcastTransport::FrameMode::OpenIpcStation);
    m_raw.setStationRunner([this](int slot,
                                  IRadio& device,
                                  devourer::ChipGeneration generation,
                                  const std::atomic<bool>& should_stop)
    {
        return runStation(slot, device, generation, should_stop);
    });
    m_raw.activate();

    OpenIpcSession::Config config;
    config.source = OpenIpcSession::Config::Source::Udp;
    config.request_keyframe = [this]()
    {
        postCommand({CameraCommand::Kind::Keyframe, 0});
    };
    activateSession(config, {});
    LOGI("OpenIPC APFPV mode active: SSID \"{}\" channel {} max width {} MHz, GS {} camera {}",
         s_openipcConfig.apfpv_ssid,
         s_openipcConfig.apfpv_channel,
         s_openipcConfig.apfpv_max_width_mhz,
         s_openipcConfig.apfpv_own_ip,
         s_openipcConfig.apfpv_camera_ip);
}

//===================================================================================
//===================================================================================
// Stops the adapters (sticky: the Kotlin controller reopens them in the next mode), the
// session, the sockets and the command thread.
void OpenIpcApfpvTransport::deactivate()
{
    beginDeactivate();
    m_raw.deactivate();
    m_raw.setStationRunner({});
    {
        std::lock_guard<std::mutex> lock(m_command_mutex);
        m_command_stop = true;
    }
    m_command_cv.notify_all();
    m_camera_control->reset();
    if (const std::shared_ptr<StaLink> sta = station())
    {
        // A camera request blocked in tcpRequest() returns once the station stops.
        sta->stop();
    }
    if (m_command_thread.joinable())
    {
        m_command_thread.join();
    }
    closeSockets();
    endDeactivate();
    m_raw.setFrameMode(AndroidRawBroadcastTransport::FrameMode::Esp32Raw);
    m_raw.setInitialChannelOverride(0);
    m_raw.setChannelWidthMhz(20);
}

//===================================================================================
//===================================================================================
// The station rejoins by itself (deauth, camera restart); nothing to do here.
bool OpenIpcApfpvTransport::requestImmediateReconnect()
{
    return true;
}

//===================================================================================
//===================================================================================
// Runs the station on the adapter's RX thread: bring-up, then the RX loop until the
// adapter stops. Only the selected USB slot may claim the station MAC. Returns false when
// the radio failed, true when it was stopped or stays idle.
bool OpenIpcApfpvTransport::runStation(int slot,
                                       IRadio& device,
                                       devourer::ChipGeneration generation,
                                       const std::atomic<bool>& should_stop)
{
    std::unique_ptr<StaConfig> config;
    {
        std::lock_guard<std::mutex> lock(m_rx_mutex);
        if (slot != m_requested_slot || should_stop.load())
        {
            return true;
        }
        if (m_station_device != nullptr)
        {
            // One association per access point; a second adapter would only fight the
            // first over the same MAC.
            LOGW("OpenIPC APFPV: the station already runs on another adapter; this one stays idle");
            return true;
        }
        if (!m_station_config)
        {
            return true;
        }
        config = std::make_unique<StaConfig>(*m_station_config);
        m_station_slot = slot;
        m_station_device = &device;
        m_station_generation = generation;
    }

    try
    {
        LOGI("OpenIPC APFPV: station on RTL USB Adapter {}", slot);
        // The camera's AP is joined on its primary channel at 20 MHz first; the station
        // widens to the AP's width (up to the configured maximum) once it hears it.
        SelectedChannel channel = {};
        channel.Channel = config->channel;
        channel.ChannelOffset = 0;
        channel.ChannelWidth = CHANNEL_WIDTH_20;
        device.InitWrite(channel);
        device.SetTxPower(static_cast<uint8_t>(s_groundstation_config.txPower.of(slot)));
        // The chip ACKs every unicast frame to our MAC within SIFS, which a userspace
        // stack never could; without it the AP retries each frame to us.
        devourer::MacAddr mac;
        mac.bytes = config->own_mac;
        if (!device.SetAckResponder(mac))
        {
            LOGW("OpenIPC APFPV: adapter has no hardware ACK responder, the camera retries every frame");
        }
        if (!should_stop.load())
        {
            {
                std::lock_guard<std::mutex> restart_lock(m_restart_mutex);
                startStationLocked(*config);
            }
            // Blocks until StopRxLoop().
            device.StartRxLoop([this](const Packet& packet)
            {
                onStationRx(packet);
            });
        }
    }
    catch (const std::exception& e)
    {
        LOGE("OpenIPC APFPV station stopped: {}", e.what());
    }

    std::lock_guard<std::mutex> restart_lock(m_restart_mutex);
    std::shared_ptr<StaLink> station;
    {
        std::lock_guard<std::mutex> lock(m_rx_mutex);
        station = std::move(m_station);
        m_station.reset();
    }
    // Stopped before the device goes: a camera command may still hold a reference, and
    // a stopped StaLink no longer touches the device.
    if (station)
    {
        station->stop();
    }
    {
        std::lock_guard<std::mutex> lock(m_rx_mutex);
        m_station_device = nullptr;
        m_station_slot = 0;
    }
    m_station_exit_cv.notify_all();
    // The loop also ends, without an exception, when no USB transfer can be submitted any more.
    return should_stop.load();
}

//===================================================================================
//===================================================================================
// RX thread: hands the frame to the station and takes the camera's signal and BSSID
// from its data frames to us.
void OpenIpcApfpvTransport::onStationRx(const Packet& packet)
{
    std::array<uint8_t, 6> own_mac = {};
    devourer::ChipGeneration generation = devourer::ChipGeneration::Unknown;
    std::shared_ptr<StaLink> sta;
    {
        std::lock_guard<std::mutex> lock(m_rx_mutex);
        sta = m_station;
        if (m_station_config)
        {
            own_mac = m_station_config->own_mac;
        }
        generation = m_station_generation;
    }
    if (sta)
    {
        sta->onRx(packet);
    }
    const std::span<uint8_t>& frame = packet.Data;
    if (frame.size() < 24)
    {
        return;
    }
    // Data frame (type 2) from the distribution system (FromDS, not ToDS) to our MAC:
    // addr1 is us, addr2 the access point.
    const uint8_t fc0 = frame[0];
    const uint8_t fc1 = frame[1];
    const bool data_frame = (fc0 & 0x0C) == 0x08;
    const bool from_ds = (fc1 & 0x03) == 0x02;
    if (!data_frame || !from_ds || std::memcmp(frame.data() + 4, own_mac.data(), 6) != 0)
    {
        return;
    }
    const int dbm0 = AndroidRawBroadcastTransport::rssiDbm(generation, packet.RxAtrib.rssi[0]);
    const int dbm1 = AndroidRawBroadcastTransport::rssiDbm(generation, packet.RxAtrib.rssi[1]);
    const int dbm = std::max(dbm0, dbm1);
    m_rssi_dbm.store(dbm);
    m_rssi_ms.store(steadyMs());
    m_rssi_sum.fetch_add(dbm);
    m_rssi_count.fetch_add(1);
    std::lock_guard<std::mutex> lock(m_bssid_mutex);
    std::memcpy(m_bssid.data(), frame.data() + 10, 6);
    m_bssid_known = true;
}

//===================================================================================
//===================================================================================
// Station settings from s_openipcConfig: SSID, static addresses, where to look first
// and the loopback ports to forward to. Generates and stores the station MAC once.
std::unique_ptr<StaConfig> OpenIpcApfpvTransport::buildStationConfig(bool full_scan)
{
    OpenIpcConfig& oc = s_openipcConfig;
    std::optional<devourer::MacAddr> mac = devourer::parse_mac(oc.apfpv_own_mac);
    // Must be unicast: the ACK engine cannot match a group address.
    if (!mac.has_value() || (mac->bytes[0] & 0x01) != 0)
    {
        oc.apfpv_own_mac = generateStationMac();
        s_settingsStorage.saveOpenIpcConfig();
        mac = devourer::parse_mac(oc.apfpv_own_mac);
        LOGI("OpenIPC APFPV: station MAC {}", oc.apfpv_own_mac);
    }
    auto config = std::make_unique<StaConfig>();
    config->ssid = oc.apfpv_ssid;
    if (mac.has_value())
    {
        config->own_mac = mac->bytes;
    }
    if (!parseIpv4(oc.apfpv_own_ip, config->own_ip))
    {
        LOGW("OpenIPC APFPV: invalid GS IP \"{}\", using 192.168.0.10", oc.apfpv_own_ip);
        parseIpv4("192.168.0.10", config->own_ip);
    }
    config->channel = static_cast<uint8_t>(oc.apfpv_channel);
    for (uint8_t channel : kCameraBootChannels)
    {
        if (channel != config->channel)
        {
            config->candidate_channels.push_back(channel);
        }
    }
    config->full_scan = full_scan;
    config->max_width_mhz = oc.apfpv_max_width_mhz;
    config->forward_ports = {{kCameraVideoPort, m_video_port}, {kCameraTelemetryPort, m_telemetry_port}};
    return config;
}

//===================================================================================
//===================================================================================
// Replaces the running station (if any) with one using config, on the same radio. The
// old one is stopped first, so only one station worker tunes the device at a time.
void OpenIpcApfpvTransport::startStationLocked(const StaConfig& config)
{
    IRadio* device = nullptr;
    std::shared_ptr<StaLink> old_station;
    {
        std::lock_guard<std::mutex> lock(m_rx_mutex);
        device = m_station_device;
        old_station = std::move(m_station);
        m_station.reset();
    }
    if (old_station)
    {
        old_station->stop();
    }
    if (device == nullptr)
    {
        return;
    }
    // The device stays valid: the runner clears it only under m_restart_mutex.
    auto fresh = std::make_shared<StaLink>(device, config);
    fresh->start();
    {
        std::lock_guard<std::mutex> lock(m_rx_mutex);
        // Together with the hand-over: setTxPower() finds no station before it, and a change would be lost.
        fresh->requestTxPower(s_groundstation_config.txPower.of(m_station_slot));
        m_station = std::move(fresh);
    }
    std::lock_guard<std::mutex> lock(m_bssid_mutex);
    m_bssid_known = false;
}

//===================================================================================
//===================================================================================
// Rebuilds the station settings and restarts a running station when they changed.
void OpenIpcApfpvTransport::restartStationIfChanged(bool full_scan)
{
    std::unique_ptr<StaConfig> config = buildStationConfig(full_scan);
    std::lock_guard<std::mutex> restart_lock(m_restart_mutex);
    {
        std::lock_guard<std::mutex> lock(m_rx_mutex);
        const bool changed = !m_station_config || m_station_config->ssid != config->ssid ||
                             m_station_config->own_mac != config->own_mac ||
                             m_station_config->own_ip != config->own_ip ||
                             m_station_config->channel != config->channel ||
                             m_station_config->full_scan != config->full_scan ||
                             m_station_config->max_width_mhz != config->max_width_mhz;
        if (!changed)
        {
            return;
        }
        m_station_config = std::make_unique<StaConfig>(*config);
    }
    startStationLocked(*config);
}

//===================================================================================
//===================================================================================
// The running station, nullptr while no adapter runs it.
std::shared_ptr<StaLink> OpenIpcApfpvTransport::station() const
{
    std::lock_guard<std::mutex> lock(m_rx_mutex);
    return m_station;
}

//===================================================================================
//===================================================================================
// Opens the video and telemetry loopback sockets and starts their receive thread.
bool OpenIpcApfpvTransport::openSockets()
{
    closeSockets();
    m_video_socket = openLoopbackSocket(m_video_port);
    m_telemetry_socket = openLoopbackSocket(m_telemetry_port);
    if (m_video_socket < 0 || m_telemetry_socket < 0)
    {
        closeSockets();
        return false;
    }
    m_udp_stop.store(false);
    m_udp_thread = std::thread(&OpenIpcApfpvTransport::receiveLoop, this);
    return true;
}

//===================================================================================
//===================================================================================
// Stops the receive thread and closes the loopback sockets.
void OpenIpcApfpvTransport::closeSockets()
{
    m_udp_stop.store(true);
    if (m_udp_thread.joinable())
    {
        m_udp_thread.join();
    }
    if (m_video_socket >= 0)
    {
        close(m_video_socket);
        m_video_socket = -1;
    }
    if (m_telemetry_socket >= 0)
    {
        close(m_telemetry_socket);
        m_telemetry_socket = -1;
    }
    m_video_port = 0;
    m_telemetry_port = 0;
}

//===================================================================================
//===================================================================================
// Receive thread: hands each datagram the station forwarded to the session.
void OpenIpcApfpvTransport::receiveLoop()
{
    std::vector<uint8_t> buffer(kMaxDatagram);
    pollfd fds[2] = {{m_video_socket, POLLIN, 0}, {m_telemetry_socket, POLLIN, 0}};
    while (!m_udp_stop.load())
    {
        if (poll(fds, 2, 100) <= 0)
        {
            continue;
        }
        for (int i = 0; i < 2; i++)
        {
            if ((fds[i].revents & POLLIN) == 0)
            {
                continue;
            }
            for (;;)
            {
                const ssize_t size = recv(fds[i].fd, buffer.data(), buffer.size(), MSG_DONTWAIT);
                if (size <= 0)
                {
                    break;
                }
                m_udp_bytes.fetch_add(static_cast<uint64_t>(size));
                const int64_t rssi_ms = m_rssi_ms.load();
                const int rssi = steadyMs() - rssi_ms < kRssiFreshMs ? m_rssi_dbm.load() : 0;
                m_session.enqueueDatagram(i == 0 ? OpenIpcSession::DatagramKind::VideoRtp
                                                 : OpenIpcSession::DatagramKind::Telemetry,
                                          buffer.data(),
                                          static_cast<size_t>(size),
                                          rssi);
            }
        }
    }
}

//===================================================================================
//===================================================================================
// Queues a camera request (a key frame request is not queued twice).
void OpenIpcApfpvTransport::postCommand(const CameraCommand& command)
{
    {
        std::lock_guard<std::mutex> lock(m_command_mutex);
        if (m_command_stop)
        {
            return;
        }
        if (command.kind == CameraCommand::Kind::Keyframe &&
            std::any_of(m_commands.begin(), m_commands.end(), [](const CameraCommand& queued)
            {
                return queued.kind == CameraCommand::Kind::Keyframe;
            }))
        {
            return;
        }
        m_commands.push_back(command);
    }
    m_command_cv.notify_one();
}

//===================================================================================
//===================================================================================
// Command thread: runs the camera requests one after another (the station carries one
// TCP exchange at a time, and each blocks until the camera answers).
void OpenIpcApfpvTransport::commandLoop()
{
    for (;;)
    {
        CameraCommand command;
        {
            std::unique_lock<std::mutex> lock(m_command_mutex);
            m_command_cv.wait(lock, [this]
            {
                return m_command_stop || !m_commands.empty();
            });
            if (m_command_stop)
            {
                return;
            }
            command = m_commands.front();
            m_commands.pop_front();
        }
        runCameraCommand(command);
    }
}

//===================================================================================
//===================================================================================
// Sends one request to the camera over the station's TCP client.
bool OpenIpcApfpvTransport::runCameraCommand(const CameraCommand& command)
{
    const std::shared_ptr<StaLink> sta = station();
    std::array<uint8_t, 4> camera_ip = {};
    if (!sta || !parseIpv4(s_openipcConfig.apfpv_camera_ip, camera_ip))
    {
        return false;
    }
    std::string reply;
    if (command.kind == CameraCommand::Kind::Keyframe)
    {
        // The password that worked for the camera settings, else the configured login.
        const std::string password = m_camera_control->settings().password;
        const std::string login = password.empty() ? s_openipcConfig.apfpv_web_login : "root:" + password;
        const std::string request = "GET /request/idr HTTP/1.0\r\nHost: " + s_openipcConfig.apfpv_camera_ip +
                                    "\r\nAuthorization: Basic " + OpenIpcCameraControl::base64(login) +
                                    "\r\nConnection: close\r\n\r\n";
        const bool ok = sta->tcpRequest(camera_ip, 80, request, kKeyframeTimeout, false, reply);
        LOGI("OpenIPC APFPV key frame request: {}", ok ? firstLine(reply) : std::string("no answer"));
        return ok;
    }
    const std::string request = "set_ap_channel " + std::to_string(command.channel) + "\n";
    const bool ok = sta->tcpRequest(camera_ip, kAirManPort, request, kAirManTimeout, true, reply);
    const std::string result =
        "Channel " + std::to_string(command.channel) + ": " + (ok ? firstLine(reply) : std::string("no answer"));
    LOGI("OpenIPC APFPV camera: {}", result);
    std::lock_guard<std::mutex> lock(m_command_result_mutex);
    m_command_result = result;
    return ok;
}

//===================================================================================
//===================================================================================
// UI-thread tick: the shared work, then the station's state (status line, joined
// channel, key frames after each recovery, the camera identity for its OSD font).
void OpenIpcApfpvTransport::process()
{
    OpenIpcTransportBase::process();
    if (!m_active)
    {
        return;
    }
    const std::shared_ptr<StaLink> sta = station();
    const Clock::time_point now = Clock::now();
    if (now - m_last_rate_tp >= std::chrono::seconds(1))
    {
        const uint64_t bytes = m_udp_bytes.load();
        const float seconds = std::chrono::duration<float>(now - m_last_rate_tp).count();
        const bool have_interval = m_last_rate_tp != Clock::time_point{} && seconds > 0.0f;
        m_data_rate = have_interval
                          ? static_cast<size_t>(static_cast<float>(bytes - m_last_udp_bytes) / seconds)
                          : 0;
        m_last_udp_bytes = bytes;
        m_last_rate_tp = now;
        // A frame landing between the two exchanges moves one sample to the next second.
        const uint32_t rssi_count = m_rssi_count.exchange(0);
        const int64_t rssi_sum = m_rssi_sum.exchange(0);
        m_rssi_average_dbm.store(rssi_count > 0
                                     ? static_cast<int>(std::lround(static_cast<double>(rssi_sum) / rssi_count))
                                     : 0);
        // The only takeStats() caller here: the counters reset with each call.
        const StaLink::Stats counts = sta ? sta->takeStats() : StaLink::Stats{};
        const auto perSecond = [have_interval, seconds](uint32_t count)
        {
            return have_interval ? static_cast<uint32_t>(static_cast<float>(count) / seconds + 0.5f) : 0u;
        };
        m_station_rates.rx_data = perSecond(counts.rx_data);
        m_station_rates.rx_udp = perSecond(counts.rx_udp);
        m_station_rates.rx_dropped = perSecond(counts.rx_dropped);
        m_station_rates.tx_frames = perSecond(counts.tx_frames);
    }

    if (!sta)
    {
        m_station_status.clear();
        m_station_state = static_cast<int>(StaLink::State::Searching);
        m_station_rates = {};
        m_connected_channel = 0;
        return;
    }
    m_station_status = sta->statusText();
    m_station_state = static_cast<int>(sta->state());
    const int connected_channel = sta->connectedChannel();
    if (connected_channel != 0 && connected_channel != s_openipcConfig.apfpv_channel)
    {
        // Remembered, so the next start looks there first (the camera keeps its channel).
        s_openipcConfig.apfpv_channel = connected_channel;
        s_settingsStorage.saveOpenIpcConfig();
        LOGI("OpenIPC APFPV: camera on channel {}", connected_channel);
    }
    m_connected_channel = connected_channel;
    const uint32_t recoveries = sta->recoveries();
    if (recoveries != m_last_recoveries)
    {
        // Video can flow again (association, end of a dropout): ask for a key frame, so
        // the picture does not wait for the next scheduled one.
        m_last_recoveries = recoveries;
        postCommand({CameraCommand::Kind::Keyframe, 0});
    }
    const std::string camera_key = openIpcCameraKey();
    if (camera_key != m_camera_key)
    {
        if (!m_camera_key.empty())
        {
            // Joined another camera: the settings shown were the previous one's.
            m_camera_control->reset();
        }
        m_camera_key = camera_key;
        if (!camera_key.empty())
        {
            // Another camera, with its own OSD font.
            pendingOsdFontReload();
        }
    }
}

//===================================================================================
//===================================================================================
// Search & Connect: done at once while joined; otherwise restarts the station with a
// sweep of every channel after the remembered and the camera's boot channels.
void OpenIpcApfpvTransport::beginMenuSearchOrConnect()
{
    if (!m_active)
    {
        return;
    }
    m_search_result.clear();
    m_searching = true;
    m_search_started_tp = Clock::now();
    const std::shared_ptr<StaLink> sta = station();
    if (sta && sta->state() == StaLink::State::Connected)
    {
        return;
    }
    restartStationIfChanged(true);
    LOGI("OpenIPC APFPV search started for \"{}\"", s_openipcConfig.apfpv_ssid);
}

//===================================================================================
//===================================================================================
// Returns true once the camera is joined, or the search timed out.
bool OpenIpcApfpvTransport::advanceMenuSearchOrConnect()
{
    if (!m_searching)
    {
        return true;
    }
    char text[96];
    const std::shared_ptr<StaLink> sta = station();
    if (sta && sta->state() == StaLink::State::Connected)
    {
        m_searching = false;
        std::snprintf(text, sizeof(text), "Connected on channel %d", static_cast<int>(sta->connectedChannel()));
        m_search_result = text;
        LOGI("OpenIPC APFPV search: {}", m_search_result);
        return true;
    }
    if (Clock::now() - m_search_started_tp < kSearchTimeout)
    {
        return false;
    }
    m_searching = false;
    if (const std::string missing = missingAdapterMessage(); !missing.empty())
    {
        m_search_result = missing;
    }
    else
    {
        std::snprintf(text, sizeof(text), "No \"%s\" camera found", s_openipcConfig.apfpv_ssid.c_str());
        m_search_result = text;
    }
    // The station keeps looking, as configured.
    restartStationIfChanged(s_openipcConfig.apfpv_full_scan);
    LOGI("OpenIPC APFPV search finished: {}", m_search_result);
    return true;
}

//===================================================================================
//===================================================================================
// Ends the search; the station keeps looking, as configured.
void OpenIpcApfpvTransport::cancelMenuSearchOrConnect()
{
    if (!m_searching)
    {
        return;
    }
    m_searching = false;
    restartStationIfChanged(s_openipcConfig.apfpv_full_scan);
}

//===================================================================================
//===================================================================================
// The channel of the camera's access point (see requestOpenIpcCameraChannel).
void OpenIpcApfpvTransport::setChannel(int ch)
{
    requestOpenIpcCameraChannel(ch);
}

//===================================================================================
//===================================================================================
// Asks the joined camera to move its access point to channel (the station follows the
// announced switch); while not joined, the station starts looking there instead.
bool OpenIpcApfpvTransport::requestOpenIpcCameraChannel(int channel)
{
    const std::shared_ptr<StaLink> sta = station();
    if (sta && sta->state() == StaLink::State::Connected)
    {
        if (channel != static_cast<int>(sta->connectedChannel()))
        {
            {
                std::lock_guard<std::mutex> lock(m_command_result_mutex);
                m_command_result = "Channel " + std::to_string(channel) + ": requested";
            }
            postCommand({CameraCommand::Kind::SetChannel, channel});
        }
        return true;
    }
    s_openipcConfig.apfpv_channel = channel;
    sanitizeOpenIpcConfig(s_openipcConfig);
    s_settingsStorage.saveOpenIpcConfig();
    if (m_active)
    {
        restartStationIfChanged(m_searching || s_openipcConfig.apfpv_full_scan);
    }
    return true;
}

//===================================================================================
//===================================================================================
// TX power of the station's frames (association, ARP, keepalive, camera requests).
void OpenIpcApfpvTransport::setTxPower(const gs::core::TxPowers& powers)
{
    std::shared_ptr<StaLink> sta;
    int slot = 0;
    {
        std::lock_guard<std::mutex> lock(m_rx_mutex);
        sta = m_station;
        slot = m_station_slot;
    }
    if (sta)
    {
        sta->requestTxPower(powers.of(slot));
    }
}

//===================================================================================
//===================================================================================
// Received UDP bytes per second (the camera's video and telemetry).
size_t OpenIpcApfpvTransport::get_data_rate() const
{
    return m_data_rate;
}

//===================================================================================
//===================================================================================
// Average signal of the camera's frames to us over the last second, 0 when none.
int OpenIpcApfpvTransport::get_input_dBm() const
{
    return m_rssi_average_dbm.load();
}

//===================================================================================
//===================================================================================
// A pinned slot stays selected when absent. Never associate through a different radio.
std::string OpenIpcApfpvTransport::missingAdapterMessage() const
{
    const size_t count = m_raw.activeUsbAdapterCount();
    if (count == 0)
    {
        return "Connect a WiFi adapter";
    }
    const int slot = s_openipcConfig.apfpvStationSlot();
    return count < static_cast<size_t>(slot) && !station() ? "Connect " + OpenIpcConfig::apfpvAdapterLabel(slot) : std::string{};
}

//===================================================================================
//===================================================================================
// Banner under the status chips: adapter, join progress or missing video.
std::string OpenIpcApfpvTransport::getTransportMessage() const
{
    if (!m_active)
    {
        return {};
    }
    if (const std::string missing = missingAdapterMessage(); !missing.empty())
    {
        return missing;
    }
    if (m_connected_channel == 0)
    {
        // "APFPV: searching "OpenIPC" ch 165 | 12 frames/s | heard: ..." up to the first part.
        const size_t end = m_station_status.find(" | ");
        return m_station_status.empty() ? std::string("Starting the OpenIPC APFPV station")
                                        : m_station_status.substr(0, end);
    }
    if (videoMissing())
    {
        char text[96];
        std::snprintf(text, sizeof(text), "No OpenIPC video on channel %d", m_connected_channel);
        return text;
    }
    return {};
}

//===================================================================================
//===================================================================================
// Pushes s_openipcConfig into the station.
void OpenIpcApfpvTransport::applyConfig()
{
    sanitizeOpenIpcConfig(s_openipcConfig);
    if (!m_active)
    {
        return;
    }
    m_session.telemetry().setConfig(s_openipcConfig);
    bool switch_adapter = false;
    {
        std::lock_guard<std::mutex> lock(m_rx_mutex);
        const int slot = s_openipcConfig.apfpvStationSlot();
        switch_adapter = slot != m_requested_slot;
        m_requested_slot = slot;
    }
    if (switch_adapter)
    {
        // StopRxLoop is one-shot. The USB controller must release the old MAC and
        // open fresh radios before the new slot starts its own RX loop.
        m_raw.requestUsbAdapterStop();
        return;
    }
    restartStationIfChanged(m_searching || s_openipcConfig.apfpv_full_scan);
}

//===================================================================================
//===================================================================================
// The joined channel, or the one the station starts looking on.
int OpenIpcApfpvTransport::openIpcSearchChannel() const
{
    return m_connected_channel != 0 ? m_connected_channel : s_openipcConfig.apfpv_channel;
}

//===================================================================================
//===================================================================================
// The station's own status line while it searches.
std::string OpenIpcApfpvTransport::openIpcSearchProgress() const
{
    if (m_station_status.empty())
    {
        const std::string missing = missingAdapterMessage();
        return missing.empty() ? "Starting the station..." : missing;
    }
    const size_t end = m_station_status.find(" | ");
    return m_station_status.substr(0, end);
}

//===================================================================================
//===================================================================================
// Short link status lines for the main menu and the Link page: the search progress
// until joined and the camera's reply to the last command. No adapter count (the
// station runs on one adapter only), no RSSI (the top overlay shows it) and no "joined"
// line (the menu already shows the channel).
std::vector<std::string> OpenIpcApfpvTransport::openIpcStatusLines() const
{
    std::vector<std::string> lines;
    if (m_connected_channel == 0)
    {
        lines.push_back(openIpcSearchProgress());
    }
    const std::string command_result = commandResult();
    if (!command_result.empty())
    {
        lines.push_back("Camera: " + command_result);
    }
    return lines;
}

//===================================================================================
//===================================================================================
// Rows of the Statistics overlay: the station (state, channel and width, adapter, its
// per-second 802.11 counters), the video and its decoder, the render path, telemetry and
// the camera's last reply. RSSI, bitrate and fps are graphs (openIpcStatsGraphs).
std::vector<OpenIpcStatsRow> OpenIpcApfpvTransport::openIpcStatsRows() const
{
    std::vector<OpenIpcStatsRow> rows;
    char text[96];
    if (m_station_status.empty())
    {
        rows.push_back({"Station", "-"});
    }
    else if (static_cast<StaLink::State>(m_station_state) == StaLink::State::Searching)
    {
        rows.push_back({"Station", openIpcSearchProgress()});
    }
    else
    {
        // statusText(): "APFPV: <state> "<ssid>" ch <n>/<w>MHz <bssid> rssi <n>"; the last
        // " ch " is ours (an SSID cannot follow it).
        const StaLink::State station_state = static_cast<StaLink::State>(m_station_state);
        const char* state = station_state == StaLink::State::Authenticating ? "Authenticating"
                            : station_state == StaLink::State::Associating  ? "Associating"
                                                                            : "Joined";
        int channel = 0;
        int width = 0;
        const size_t ch = m_station_status.rfind(" ch ");
        if (ch != std::string::npos &&
            std::sscanf(m_station_status.c_str() + ch, " ch %d/%dMHz", &channel, &width) == 2)
        {
            std::snprintf(text, sizeof(text), "%s ch%d %d MHz", state, channel, width);
        }
        else
        {
            std::snprintf(text, sizeof(text), "%s", state);
        }
        rows.push_back({"Station", text});
    }
    {
        std::lock_guard<std::mutex> lock(m_rx_mutex);
        rows.push_back({"Adapter", m_station ? OpenIpcConfig::apfpvAdapterLabel(m_station_slot) : std::string("-")});
    }
    rows.push_back({"802.11 data", std::to_string(m_station_rates.rx_data) + "/s"});
    rows.push_back({"UDP forwarded", std::to_string(m_station_rates.rx_udp) + "/s"});
    // Data frames the station could not use: IP/802.11 fragments, protected, non-IPv4.
    rows.push_back({"Unusable frames", std::to_string(m_station_rates.rx_dropped) + "/s"});
    rows.push_back({"TX frames", std::to_string(m_station_rates.tx_frames) + "/s"});
    if (m_status.video_width > 0 && m_status.video_height > 0)
    {
        std::snprintf(text,
                      sizeof(text),
                      "%s %dx%d",
                      m_status.video_h265 ? "H265" : "H264",
                      m_status.video_width,
                      m_status.video_height);
        rows.push_back({"Video", text});
    }
    else
    {
        rows.push_back({"Video", "-"});
    }
    rows.push_back({"Decoder", m_status.video_decoder.empty() ? std::string("-") : m_status.video_decoder});
    if (!m_pipeline.gpu_path.empty())
    {
        rows.push_back({"Video path", m_pipeline.gpu_path});
    }
    rows.push_back({"Stabilization", s_imageStabilizationState.enabled ? "On" : "Off"});
    appendCameraTemperatureRow(rows);
    rows.push_back({"Lost packets", std::to_string(m_status.link.video_lost)});
    // Frames the worker queue had no room for (the receive side is too slow).
    rows.push_back({"RX drops", std::to_string(m_status.dropped_frames)});
    appendTelemetryStatsRows(rows);
    const std::string command_result = commandResult();
    rows.push_back({"Camera reply", command_result.empty() ? std::string("-") : command_result});
    return rows;
}

//===================================================================================
//===================================================================================
// APFPV graphs: bitrate, decoded/shown fps, RSSI, lost packets and the longest render
// frame interval (no FEC: the camera sends plain RTP).
std::vector<OpenIpcStatsGraph> OpenIpcApfpvTransport::openIpcStatsGraphs() const
{
    std::vector<OpenIpcStatsGraph> graphs;
    char overlay[64];
    std::snprintf(overlay, sizeof(overlay), "%.1f Mbit/s", lastValue(m_history.bitrate_quarter_mbit) / 4.0f);
    graphs.push_back({"Bitrate", m_history.bitrate_quarter_mbit, overlay, 8.0f});
    if (m_pipeline.shown_fps >= 0)
    {
        std::snprintf(overlay,
                      sizeof(overlay),
                      "%d decoded / %d shown",
                      lastValue(m_history.fps),
                      lastValue(m_history.shown_fps));
    }
    else
    {
        std::snprintf(overlay, sizeof(overlay), "%d fps", lastValue(m_history.fps));
    }
    graphs.push_back({"FPS", m_history.fps, overlay, 10.0f});
    const int rssi = lastValue(m_history.rssi_plus_100);
    if (rssi > 0)
    {
        std::snprintf(overlay, sizeof(overlay), "%d dBm", rssi - 100);
    }
    else
    {
        std::snprintf(overlay, sizeof(overlay), "no signal");
    }
    // Fixed scale: -100..0 dBm.
    graphs.push_back({"RSSI", m_history.rssi_plus_100, overlay, 100.0f});
    std::snprintf(overlay, sizeof(overlay), "%d/s", lastValue(m_history.lost));
    graphs.push_back({"Lost", m_history.lost, overlay, 5.0f});
    if (m_pipeline.max_frame_interval_ms > 0.0f)
    {
        std::snprintf(overlay, sizeof(overlay), "max %d ms", lastValue(m_history.max_frame_interval_ms));
        graphs.push_back({"Frame time", m_history.max_frame_interval_ms, overlay, 34.0f});
    }
    return graphs;
}

//===================================================================================
//===================================================================================
// The camera's reply to the last command ("Channel 161: OK", ...), empty before one.
std::string OpenIpcApfpvTransport::commandResult() const
{
    std::lock_guard<std::mutex> lock(m_command_result_mutex);
    return m_command_result;
}

//===================================================================================
//===================================================================================
// "ap_<bssid>" of the joined access point, empty before the first frame from it.
std::string OpenIpcApfpvTransport::openIpcCameraKey() const
{
    std::lock_guard<std::mutex> lock(m_bssid_mutex);
    if (!m_bssid_known)
    {
        return {};
    }
    char text[24];
    std::snprintf(text,
                  sizeof(text),
                  "ap_%02x%02x%02x%02x%02x%02x",
                  m_bssid[0],
                  m_bssid[1],
                  m_bssid[2],
                  m_bssid[3],
                  m_bssid[4],
                  m_bssid[5]);
    return text;
}

//===================================================================================
//===================================================================================
// Reads the camera's video settings, trying the passwords in order.
void OpenIpcApfpvTransport::loadOpenIpcCameraSettings(const std::vector<std::string>& passwords)
{
    m_camera_control->load(passwords);
}

//===================================================================================
//===================================================================================
// Reads the camera's video settings with a password the user entered.
void OpenIpcApfpvTransport::tryOpenIpcCameraPassword(const std::string& password)
{
    m_camera_control->tryPassword(password);
}

//===================================================================================
//===================================================================================
// Changes one of the camera's video settings.
void OpenIpcApfpvTransport::applyOpenIpcCameraSetting(OpenIpcCameraSetting setting, const std::string& value)
{
    m_camera_control->apply(setting, value);
}

//===================================================================================
//===================================================================================
// State and values of the camera settings.
OpenIpcCameraSettings OpenIpcApfpvTransport::openIpcCameraSettings() const
{
    return m_camera_control->settings();
}

//===================================================================================
//===================================================================================
// Status chips for the top overlay: channel, RSSI, video and losses (no mode label).
std::vector<gs::imgui::ExternalLinkChip> OpenIpcApfpvTransport::overlayChips() const
{
    std::vector<gs::imgui::ExternalLinkChip> chips;
    char text[64];
    std::snprintf(text, sizeof(text), "CH%d", openIpcSearchChannel());
    chips.push_back({text, m_connected_channel == 0});
    const int rssi = get_input_dBm();
    if (rssi != 0)
    {
        std::snprintf(text, sizeof(text), "%ddBm", rssi);
        chips.push_back({text, rssi < -80});
    }
    appendVideoChips(chips);
    if (m_status.link.video_lost > 0)
    {
        std::snprintf(text, sizeof(text), "Lost %llu", static_cast<unsigned long long>(m_status.link.video_lost));
        chips.push_back({text, false});
    }
    appendCameraTemperatureChips(chips);
    return chips;
}

}
