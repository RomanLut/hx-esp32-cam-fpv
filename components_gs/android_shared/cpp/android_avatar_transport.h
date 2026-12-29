#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "android_wifi_scan_transport.h"
#include "avatar_beacon_reader.h"
#include "avatar_link.h"
#include "avatar_receiver.h"
#include "gs_avatar_settings.h"
#include "gs_avatar_statistics.h"
#include "gs_picture_rate.h"
#include "gs_recordings_storage.h"
#include "gs_top_overlay_shared.h"
#include "openipc_access_unit.h"
#include "openipc_h265_repair.h"
#include "openipc_mp4_recorder.h"
#include "openipc_recording_files.h"
#include "openipc_telemetry.h"
#include "realtek_iq_chip.h"
#if defined(__ANDROID__)
#include "openipc_video_decoder.h"
#else
#include "linux_openipc_video_decoder.h"
#endif

class RealtekIqStream;

//===================================================================================
//===================================================================================
// Walksnail Avatar mode: shows the picture of an Avatar VTX, received with an RTL8812BU, RTL8822BU or
// RTL8812EU adapter instead of the goggles.
//
// The adapter knows neither the signal of the VTX nor that of the goggles. RealtekIqStream records parts of the first
// one at set times, gs::avatar::Receiver decodes them, and in between the adapter sends WiFi packets that look like the
// beacons of the goggles to the VTX. Without those it sends no picture. The H.265 stream, its recording and the OSD
// then go the same way as those of an OpenIPC camera.
//
// The adapter records all blocks that the VTX sends. The RTL8822E takes them from one antenna at a time, see
// gs::avatar::AntennaChoice, and its samples are too coarse for the highest one of gs::avatar::kVideoSteps.
//
// The VTX takes the adapter for the goggles that it was bound with, so their ID has to be known, and they have to be off.
// It is read from their own beacons once: that is the pairing.
//
// Threads: the control thread of the adapter tunes it and collects the recordings, one more sends the beacons, three
// or four decode, and one hands the video to the codec and the recorder.
class AndroidAvatarTransport final : public AndroidWifiScanTransport, public IExternalRecorder, private gs::openipc::IRecordedStream
{
public:
    ~AndroidAvatarTransport() override;

    void activate() override;
    void deactivate() override;
    // OSD, recording files and the hand-over of the screen to a playback, on the thread of the user interface.
    void process() override;
    bool receive(void* data, size_t& size, bool& restored_by_fec) override;
    std::string getTransportMessage() const override;
    void setTxPower(const gs::core::TxPowers& powers) override;
    bool init(const gs::core::RXDescriptor& rx_descriptor, const gs::core::TXDescriptor& tx_descriptor) override;
    // The TX Adapter of the menu. It also receives.
    void setTxInterface(const std::string& interface) override;
    int chosenAdapter() const override { return m_chosen_adapter; }
    bool supportsNetworkInterfaceStatus() const override { return false; }
    std::vector<std::string> copyInterfaceStatusLines() const override;

    // Status chips and the 0..1 signal quality gauge for the top overlay.
    std::vector<gs::imgui::ExternalLinkChip> overlayChips() const;
    float videoQuality() const;

    const char* recordingExtension() const override { return "mp4"; }
    bool startExternalRecording(const std::string& path) override;
    void stopExternalRecording() override;
    bool isExternalRecording() const override;

protected:
    void startSweep() override {}
    void publishState() override {}

    devourer::DeviceConfig deviceConfig() const override;
    bool receivesPackets() const override { return false; }
    void prepareEventThread() override;
    void afterEvents() override;
    void controlLoop() override;

private:
    // What the mode is at.
    enum class State
    {
        Starting,
        // No VTX is known, and the user has not begun to pair or bind one.
        NotPaired,
        // Listens for the goggles.
        Pairing,
        Binding,
        // Makes the beacons and listens whether the goggles are off.
        Preparing,
        GogglesOn,
        Receiving,
    };
    // Rates of the last second.
    struct Rates
    {
        gs::ShownPictures pictures;
        float megabits = 0.0f;
        // Share of the blocks.
        float lost = 0.0f;
        // At each antenna, when it is known what the levels of the adapter mean.
        std::optional<std::array<float, 2>> dbm;
    };
    // What the thread that sends and the one that collects share.
    struct Sending;
    // Gets what was heard at one place in the frame, or nullptr; false ends the listening.
    using Heard = std::function<bool(const gs::avatar::BeaconReader::Found* found)>;

    gs::avatar::VideoMode videoMode() const;
    gs::avatar::PieceFormat pieceFormat() const;
    void tune(IRadio& radio, const gs::avatar::Channel& channel);
    void pair(IRadio& radio, RealtekIqStream& stream);
    void listen(RealtekIqStream& stream, const gs::avatar::Channel& channel, const Heard& heard);
    void receiveVtx(IRadio& radio, RealtekIqStream& stream, const gs::avatar::Channel& channel, const gs::avatar::Settings& settings, uint32_t binding_id);
    void collect(IRadio& radio, RealtekIqStream& stream, gs::avatar::Receiver& receiver, Sending& sending, gs::avatar::Settings settings, uint32_t binding_id, int power);
    void send(IRadio& radio, RealtekIqStream& stream, gs::avatar::Receiver& receiver, gs::avatar::BeaconPackets& packets, Sending& sending);
    // That of the adapter in use.
    int wantedPower() const { return m_tx_powers.load().of(adapterSlot()); }
    void applyPower(IRadio& radio, int power);
    static gs::avatar::Receiver::VtxSettings vtxSettingsOf(const gs::avatar::Settings& settings, const gs::avatar::VtxRequests& requests);
    // Whether the settings still ask for the same link.
    bool isWanted(const gs::avatar::Settings& settings, uint32_t binding_id) const;
    void setState(State state);

    void onNal(const uint8_t* data, size_t size);
    void onPictureEnd();
    void assemble(const uint8_t* nal, size_t size);
    void onAccessUnit(gs::openipc::AccessUnit&& unit);

    bool startRecording(int fd, const std::string& path) override;
    bool recordingNeedsNextFile() const override;
    bool continueRecording(int fd, const std::string& path) override;
    bool stopRecording() override;
    bool isRecording() const override;

    // By the thread that hands on the video.
    gs::openipc::AccessUnitAssembler m_assembler;
    std::vector<uint8_t> m_nal;
    gs::openipc::H265PictureRepair m_repair;
    gs::avatar::PictureClock m_picture_clock;
    std::atomic<uint32_t> m_pictures = {0};
    std::atomic<int64_t> m_last_picture_ms = {0};

    gs::openipc::OpenIpcVideoDecoder m_decoder;
    gs::openipc::OpenIpcMp4Recorder m_recorder;
    gs::openipc::OpenIpcTelemetry m_telemetry;
    gs::openipc::RecordingFiles m_recording_files{*this};
    std::atomic<bool> m_screen_lent = {false};

    // Those of the menu.
    std::atomic<int> m_chosen_adapter = {0};
    std::atomic<gs::core::TxPowers> m_tx_powers = {gs::core::TxPowers{}};

    // By the control thread.
    // Where the last VTX heard the calls, see gs::avatar::kCallShiftsHz.
    size_t m_call_shift = 0;
    RealtekIqChip m_chip = RealtekIqChip::Rtl8822E;
    int m_tuned_mhz = 0;

    std::atomic<bool> m_unsuitable_adapter = {false};
    mutable std::mutex m_status_mutex;
    State m_state = State::Starting;
    gs::avatar::Receiver::Status m_status;
    Rates m_rates;
};
