#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "android_wifi_scan_transport.h"
#include "gs_analog_decoder.h"
#include "gs_analog_radio.h"
#include "gs_analog_recorder.h"
#include "gs_analog_statistics.h"
#include "gs_interrupt_core.h"
#include "gs_mean_time.h"
#include "gs_top_overlay_shared.h"
#include "realtek_iq_chip.h"

class RealtekIqStream;

//===================================================================================
//===================================================================================
// Analog mode: shows the picture of an analog video camera, received with an RTL8812BU,
// RTL8822BU or RTL8812EU adapter.
//
// The adapter does not know analog video. RealtekIqStream turns it into a plain receiver that
// sends its samples, and AnalogDecoder makes the picture from them. With the high detail and USB 3 it sends twice as many,
// for a picture with twice as many columns. Two threads: the control
// thread of the adapter tunes it and sets its gain, a second one decodes.
//
// There is no esp32 session here. The pictures go to the frame sink and the recorder, not through
// the packets of the base classes.
class AndroidAnalogTransport final : public AndroidWifiScanTransport
{
public:
    // An RGBA picture. No picture (nullptr) means that the last one shall go from the screen, which only happens
    // when the mode is left. Mostly called on the decoding thread, which is joined then: it must not wait for the
    // thread that does that.
    using Pixels = std::shared_ptr<std::vector<uint8_t>>;
    using FrameSink = std::function<void(const Pixels& pixels, int width, int height, uint32_t number)>;
    // The first "rows" rows of the next picture are ready, the others are still being received. The frame sink gets
    // the same pixels when it is complete, or others if it never was. Always on the decoding thread.
    using RowSink = std::function<void(const Pixels& pixels, int width, int height, int rows)>;

    ~AndroidAnalogTransport() override;

    // To be set before the mode is entered.
    void setFrameSink(FrameSink sink) { m_frame_sink = std::move(sink); }
    void setRowSink(RowSink sink) { m_row_sink = std::move(sink); }
    // Whether the display stretches pictures by itself while widePicture() is set. The sinks get them as the decoder makes
    // them then, 4:3, which saves a quarter of the pixels in every later step. Asked for every picture, on the decoding
    // thread. Without it they are always stretched before.
    void setStretchedByDisplay(std::function<bool()> stretched) { m_stretched_by_display = std::move(stretched); }
    // Where the display and the recorder take pictures in planes, see planesPicture() in gs_yuv_picture.h. The two sinks
    // get those instead of the ones above.
    struct PlaneSinks
    {
        // Whether the display takes them now. Asked for every picture, on the decoding thread.
        std::function<bool()> wanted;
        RowSink rows;
        FrameSink frame;
    };
    void setPlaneSinks(PlaneSinks sinks) { m_plane_sinks = std::move(sinks); }
    // Instead of the one that writes AVI files.
    void setRecorder(std::unique_ptr<gs::IPictureRecorder> recorder) { m_recorder = std::move(recorder); }

    void activate() override;
    void deactivate() override;
    void process() override;
    bool receive(void* data, size_t& size, bool& restored_by_fec) override;
    std::string getTransportMessage() const override;

    // Status chips and the combined SNR gauge for the overlay.
    std::vector<gs::imgui::ExternalLinkChip> overlayChips() const;
    float videoQuality() const;
    // Whether the last call of the frame sink had a picture.
    bool isPictureShown() const { return m_picture_shown; }
    // Gives the frame sink the last good picture again. False if there was none since the mode was entered.
    bool showLastPicture();

protected:
    void startSweep() override {}
    void publishState() override {}

    devourer::DeviceConfig deviceConfig() const override;
    bool receivesPackets() const override { return false; }
    bool followsAdapterChoice() const override { return true; }
    void prepareEventThread() override;
    void afterEvents() override;
    void controlLoop() override;

private:
    //===================================================================================
    //===================================================================================
    // What the decoding thread measured over the last half second.
    struct Reception
    {
        bool video = false;
        bool pal = false;
        // Both per second of real time, so what USB loses or delays is missing in them. The second one are the
        // pictures that reached the display.
        float fields_per_second = 0.0f;
        float shown_per_second = 0.0f;
        // Fewer pictures shown than the camera sends, for a second or longer.
        bool shown_low = false;
        // Combined SNR measured in the video sync pulses, unavailable without sync.
        std::optional<int> snr_db;
    };

    void search(IRadio& radio, RealtekIqChip chip, RealtekIqStream& stream);
    // Lets an adapter that can do it change to USB 3 if the high detail is wanted. True if it does: then it is gone.
    bool changeToUsb3(IRadio& radio, RealtekIqChip chip);
    // The way back when the high detail is wanted but nothing works with USB 3. True if the adapter does that.
    bool returnToUsb2(RealtekIqChip chip);
    // Whether to receive 10 MS/s, and what the menu says about it.
    bool chooseRate(RealtekIqChip chip);
    void receiveChannel(RealtekIqStream& stream, int channel);
    void decode(RealtekIqStream& stream, int channel, const std::atomic<bool>& ended);
    // What the decoding thread counts for the Statistics overlay in a second.
    struct SecondCounts;
    void addStatistics(SecondCounts& counts, const RealtekIqStream& stream, const gs::analog::AnalogDecoder& decoder, uint32_t fields, Clock::time_point now);
    void followLevels(RealtekIqStream& stream);
    void followAntennaChoice(RealtekIqStream& stream, float level);
    bool wantsPairs() const;
    // Changes between normal samples and pairs of the converters when the signal says so.
    void followPairs(RealtekIqStream& stream, float seconds);
    void changePairs(RealtekIqStream& stream, bool pairs);
    void setGain(RealtekIqStream& stream, size_t antenna, int index);
    void measureAgain(const RealtekIqStream& stream, size_t antenna);
    // Level of an antenna with its present settings, none before there is a measurement.
    std::optional<float> measuredLevel(size_t antenna) const;
    void beginPicture(const gs::analog::AnalogDecoder::Field& field);
    void showRows(const gs::analog::AnalogDecoder::Field& field, int from, int to);
    // time is that of the field in the sample stream, in seconds, and received when its last sample came.
    void showField(const gs::analog::AnalogDecoder::Field& field, double time, Clock::time_point received);
    void showGoodPicture();
    void hidePicture();
    void setReception(const Reception& reception);
    Reception reception() const;

    FrameSink m_frame_sink;
    RowSink m_row_sink;
    std::vector<Pixels> m_pictures;
    // The picture in work and its width, which is that of the field or wider.
    Pixels m_picture;
    int m_picture_width = 0;
    // It is 16:9 but not stretched.
    bool m_picture_squeezed = false;
    // It is drawn in planes.
    bool m_picture_planes = false;
    PlaneSinks m_plane_sinks;
    std::function<bool()> m_stretched_by_display;
    // The picture as decoded, while it is stretched to 16:9.
    std::vector<uint8_t> m_narrow_picture;
    std::atomic<uint32_t> m_picture_number = {0};
    std::atomic<bool> m_picture_shown = {false};
    // The high detail did not work with this adapter, and is not tried again before it is chosen again.
    bool m_high_detail_failed = false;
    // The adapter that comes next is the same one, on its way back to USB 2.
    bool m_returned_to_usb2 = false;

    // The last good picture stays on the screen without a reception. What the decoder makes while a camera goes
    // away is mostly snow.
    struct Shown
    {
        Pixels pixels;
        int width = 0;
        int height = 0;
        bool planes = false;
    };
    std::mutex m_last_good_mutex;
    Shown m_last_good;
    // Only compared with that of the last good one, which keeps its memory from being used again.
    const std::vector<uint8_t>* m_on_screen = nullptr;
    // Share of good lines that the pictures have lately.
    float m_usual_lines = 0.0f;

    std::unique_ptr<gs::IPictureRecorder> m_recorder = std::make_unique<gs::analog::AnalogRecorder>();
    // The samples are received but not decoded.
    std::atomic<bool> m_video_suspended = {false};
    // Counts pictures as if none was ever missing, by their time.
    uint32_t m_recorded_number = 0;
    double m_last_field_time = -1.0;
    // Counts the starts of the sample stream, for a recording of the samples.
    uint32_t m_stream_run = 0;

    // For the Statistics overlay. The threads that handle the USB events and decode, and those that help with that.
    gs::analog::ThreadLoad m_usb_load;
    gs::analog::ThreadLoad m_decoder_load;
    std::array<gs::analog::ThreadLoad, 2> m_drawing_loads;
#ifndef __ANDROID__
    // Of the thread that handles the USB events.
    gs::InterruptCoreStay m_event_core;
#endif
    // The decoder has a thread for every core but the first one.
    std::atomic<bool> m_decoder_fills_cores = {false};
    // From the last sample of a picture until it is decoded.
    gs::MeanTime m_decoding_time;
    // The channel that the statistics are of, -1 for none.
    int m_statistics_channel = -1;

    // Root mean square of the samples of an antenna, measured from a bank on.
    struct Level
    {
        float level;
        uint32_t from;
    };
    // Set while the gain or the source of an antenna is being changed: no bank counts.
    static constexpr uint32_t kNoBank = 0xffffffff;

    // By the decoding thread.
    std::array<std::atomic<Level>, 2> m_levels = {Level{0.0f, kNoBank}, Level{0.0f, kNoBank}};
    // By the control thread: the first bank recorded with the present settings of each antenna. A level that
    // was measured from another bank on says nothing about them.
    std::array<std::atomic<uint32_t>, 2> m_measure_from = {};
    std::array<std::atomic<int>, 2> m_gain_index = {};
    // Whether the samples come with 10 MS/s. Set by the control thread before the decoding one starts.
    bool m_fine = false;
    // Whether the samples may also be pairs of the converters, see gs_analog_pairs.h: the adapter then changes between the two
    // by itself. Set like m_fine.
    bool m_pairs_possible = false;
    // Whether the adapter and the platform can give them.
    bool m_can_pair = false;
    gs::analog::PairsChoice m_pairs_choice;
    // Whether they are now.
    std::atomic<bool> m_pairs = {false};
    // How well the lines are received now. By the decoding thread, after each bank.
    struct Lines
    {
        float snr_db = 0.0f;
        bool video = false;
        bool of_pairs = false;
    };
    std::atomic<Lines> m_lines = {Lines{}};
    // The receiver's own noise at the highest gain; depends on the chip.
    float m_noise_level = 1.0f;
    // The RTL8822E can deliver antenna A twice; the RTL8822B always gives both antennas.
    bool m_can_choose_antennas = false;
    gs::analog::AntennaChoice m_antenna_choice;
    std::atomic<bool> m_both_antennas = {true};
    // How well antenna A receives the video, 0 without video. By the decoding thread, twice a second.
    std::atomic<float> m_first_snr_db = {0.0f};

    std::atomic<bool> m_unsuitable_adapter = {false};
    mutable std::mutex m_reception_mutex;
    Reception m_reception;
};
