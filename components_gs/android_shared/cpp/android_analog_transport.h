#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "android_wifi_scan_transport.h"
#include "gs_analog_decoder.h"
#include "gs_analog_recorder.h"
#include "gs_top_overlay_shared.h"

class RealtekIqStream;

//===================================================================================
//===================================================================================
// Analog mode: shows the picture of an analog video camera, received with an RTL8812BU or
// RTL8822BU adapter.
//
// The adapter does not know analog video. RealtekIqStream turns it into a plain receiver that
// sends its samples, and AnalogDecoder makes the picture from them. Two threads: the control
// thread of the adapter tunes it and sets its gain, a second one decodes.
//
// There is no esp32 session here. The pictures go to the frame sink and the recorder, not through
// the packets of the base classes.
class AndroidAnalogTransport final : public AndroidWifiScanTransport
{
public:
    // An RGBA picture. No picture (nullptr) means that the last one shall go from the screen.
    // Called on the decoding thread and the control thread, which are joined when the mode is left:
    // it must not wait for the thread that does that.
    using Pixels = std::shared_ptr<std::vector<uint8_t>>;
    using FrameSink = std::function<void(const Pixels& pixels, int width, int height, uint32_t number)>;

    ~AndroidAnalogTransport() override;

    // To be set before the mode is entered.
    void setFrameSink(FrameSink sink) { m_frame_sink = std::move(sink); }

    void activate() override;
    void deactivate() override;
    void process() override {}
    bool receive(void* data, size_t& size, bool& restored_by_fec) override;
    std::string getTransportMessage() const override;

    // Status chips and the 0..1 signal strength gauge for the top overlay.
    std::vector<gs::imgui::ExternalLinkChip> overlayChips() const;
    float videoQuality() const;
    // Whether the last call of the frame sink had a picture.
    bool isPictureShown() const { return m_picture_shown; }

protected:
    void startSweep() override {}
    void publishState() override {}

    devourer::DeviceConfig deviceConfig() const override;
    bool receivesPackets() const override { return false; }
    void prepareEventThread() override;
    void controlLoop() override;

private:
    // What the decoding thread found out in the last half second.
    struct Reception
    {
        bool video = false;
        bool pal = false;
        float fields_per_second = 0.0f;
        // Strength of the signal at the better antenna, 0 to 1. Zero without a video, because a Wi-Fi
        // network can be strong too.
        float strength = 0.0f;
    };

    void search(IRadio& radio, RealtekIqStream& stream);
    void receiveChannel(RealtekIqStream& stream, int channel);
    void decode(RealtekIqStream& stream, const std::atomic<bool>& ended);
    void followLevels(RealtekIqStream& stream);
    // time is that of the field in the sample stream, in seconds.
    void showField(const gs::analog::AnalogDecoder::Field& field, double time);
    void hidePicture();
    void setReception(const Reception& reception);
    Reception reception() const;

    FrameSink m_frame_sink;
    std::vector<Pixels> m_pictures;
    uint32_t m_picture_number = 0;
    std::atomic<bool> m_picture_shown = {false};

    gs::analog::AnalogRecorder m_recorder;
    // Counts pictures as if none was ever missing, by their time.
    uint32_t m_recorded_number = 0;
    double m_last_field_time = -1.0;

    // Root mean square of the samples of both antennas, by the decoding thread.
    std::array<std::atomic<float>, 2> m_levels = {};
    std::array<std::atomic<int>, 2> m_gain_index = {};

    std::atomic<bool> m_unsuitable_adapter = {false};
    mutable std::mutex m_reception_mutex;
    Reception m_reception;
};
