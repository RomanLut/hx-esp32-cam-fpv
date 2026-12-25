// The measurements behind the spectrum screen: bands of the Wi-Fi band setting, passes over a
// band, signals and their names, the target, analog video and its picture.

#include "test_framework.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdio>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#include "gs_spectrum_dsp.h"
#include "gs_spectrum_model.h"
#include "gs_spectrum_still.h"
#include "gs_spectrum_sweep.h"
#include "wifi_channels.h"

using namespace gs::spectrum;

namespace
{

constexpr float kPi = 3.14159265f;
constexpr float kRate = 20.0f;

//===================================================================================
//===================================================================================
// Timing of a TV standard.
struct Standard
{
    double line_us;
    double field_lines;
    double carrier_mhz;
};

constexpr Standard kNtsc = {63.5556, 262.5, 315.0 / 88.0};
constexpr Standard kPal = {64.0, 312.5, 4.43361875};

//===================================================================================
//===================================================================================
// One pass over a band with noise and flat signals {middle, width, level}.
std::vector<float> pass(Band band, const std::vector<std::vector<float>>& signals)
{
    const BandInfo& info = bandInfo(band);
    std::vector<float> levels(kColumns);
    for (int column = 0; column < kColumns; column++)
    {
        const float mhz = info.from_mhz + (info.to_mhz - info.from_mhz) * (static_cast<float>(column) + 0.5f) / kColumns;
        levels[column] = static_cast<float>(column * 7 % 3);
        for (const std::vector<float>& signal : signals)
        {
            if (std::abs(mhz - signal[0]) < signal[1] * 0.5f)
            {
                levels[column] = signal[2];
            }
        }
    }
    return levels;
}

//===================================================================================
//===================================================================================
// Name of the only signal found after some passes.
std::string channelOf(Band band, float mhz, float width, SignalKind kind)
{
    SpectrumModel model(band);
    for (int n = 0; n < 10; n++)
    {
        model.addSweep(pass(band, {{mhz, width, 25.0f}}), n * 0.5);
    }
    model.identify(mhz, kind, false, std::nullopt, 5.0);
    const std::vector<Signal> signals = model.signals();
    return signals.size() == 1 ? signals[0].channel : "signals: " + std::to_string(signals.size());
}

//===================================================================================
//===================================================================================
// Brightness of a test picture: light on the right in the upper half, on the left in the lower.
float brightness(double line_part, double field_part)
{
    return (line_part < 0.5) == (field_part < 0.5) ? 0.2f : 0.8f;
}

//===================================================================================
//===================================================================================
// Red, green and blue of a color test picture: red and green above, blue and white below.
std::array<float, 3> testColor(double line_part, double field_part)
{
    if (field_part < 0.5)
    {
        return line_part < 0.5 ? std::array<float, 3>{0.8f, 0.2f, 0.2f} : std::array<float, 3>{0.2f, 0.7f, 0.2f};
    }
    return line_part < 0.5 ? std::array<float, 3>{0.2f, 0.2f, 0.8f} : std::array<float, 3>{0.9f, 0.9f, 0.9f};
}

//===================================================================================
//===================================================================================
// Frequency modulated video, 0.8 ms from a time on, as the radio delivers it. "color" is the size of
// the color carrier against the nominal one, 0 for a black and white camera.
std::vector<IqSample> analogCapture(double from_us,
                                    float carrier_mhz,
                                    float noise,
                                    const Standard& standard = kNtsc,
                                    float color = 0.0f)
{
    static std::mt19937 s_random(1);
    std::normal_distribution<float> spread(0.0f, noise);
    std::vector<IqSample> samples(16384);
    double phase = 0.0;
    for (size_t n = 0; n < samples.size(); n++)
    {
        const double line = (from_us + static_cast<double>(n) / kRate) / standard.line_us;
        const double in_field = std::fmod(line, standard.field_lines);
        const double part = line - std::floor(line);
        const double us = part * standard.line_us;
        float video = 0.0f;
        if (in_field < 3.0)
        {
            // Vertical sync: low except for the serrations.
            const double half_us = std::fmod(us, standard.line_us * 0.5);
            video = half_us < 27.1 ? -0.4f : 0.0f;
        }
        else if (us < 4.7)
        {
            video = -0.4f;
        }
        else
        {
            const bool pal = standard.field_lines == kPal.field_lines;
            const double turns = standard.carrier_mhz * line * standard.line_us;
            const double angle = 2.0 * kPi * (turns - std::floor(turns));
            // PAL turns the red part round in every other line, and its burst by 90 degrees with it.
            const double red = pal && std::fmod(std::floor(line), 2.0) != 0.0 ? -1.0 : 1.0;
            if (us > 10.9 && in_field > 20.0)
            {
                const double x = (us - 10.9) / (standard.line_us - 12.4);
                const double y = (in_field - 20.0) / (standard.field_lines - 20.0);
                video = brightness(x, y);
                if (color > 0.0f)
                {
                    const std::array<float, 3> rgb = testColor(x, y);
                    const float gray = 0.299f * rgb[0] + 0.587f * rgb[1] + 0.114f * rgb[2];
                    video = gray + color * static_cast<float>(0.493 * (rgb[2] - gray) * std::sin(angle) +
                                                              0.877 * (rgb[0] - gray) * red * std::cos(angle));
                }
            }
            else if (us > (pal ? 5.6 : 5.3) && us < 7.8)
            {
                video = -0.2f * color *
                        static_cast<float>(pal ? (std::sin(angle) - red * std::cos(angle)) * std::sqrt(0.5) : std::sin(angle));
            }
        }
        phase += 2.0 * kPi * (carrier_mhz + 3.0 * (video - 0.2)) / kRate;
        samples[n].i = static_cast<int16_t>(300.0 * std::cos(phase) + spread(s_random));
        samples[n].q = static_cast<int16_t>(300.0 * std::sin(phase) + spread(s_random));
    }
    return samples;
}

//===================================================================================
//===================================================================================
// OFDM symbols of random data, each with a copy of its end in front, 0.8 ms from a time on.
// Every carrier has its own frequency, so the symbol may be any length in samples.
std::vector<IqSample> ofdmCapture(double from_us, double symbol_us, double prefix_us, float noise, int spacing = 16)
{
    static std::mt19937 s_random(2);
    std::normal_distribution<float> spread(0.0f, noise);
    // About as wide as Avatar, with one of 16 carriers: the similarity needs no more.
    constexpr int kCarriers = 97;
    std::vector<IqSample> samples(16384);
    std::vector<std::complex<double>> value(kCarriers);
    std::vector<std::complex<double>> turn(kCarriers);
    int symbol = -1;
    for (size_t n = 0; n < samples.size(); n++)
    {
        const double us = from_us + static_cast<double>(n) / kRate;
        const int now = static_cast<int>(us / (symbol_us + prefix_us));
        if (now != symbol)
        {
            symbol = now;
            const double in_symbol = us - now * (symbol_us + prefix_us) - prefix_us;
            for (int c = 0; c < kCarriers; c++)
            {
                // An odd offset keeps the carriers from repeating within a symbol.
                const double mhz = ((c - kCarriers / 2) * spacing + static_cast<int>(s_random() % spacing)) / symbol_us;
                const double data = 0.5 * kPi * (s_random() % 4);
                value[c] = std::polar(30.0, data + 2.0 * kPi * mhz * in_symbol);
                turn[c] = std::polar(1.0, 2.0 * kPi * mhz / kRate);
            }
        }
        std::complex<double> sum;
        for (int c = 0; c < kCarriers; c++)
        {
            sum += value[c];
            value[c] *= turn[c];
        }
        samples[n].i = static_cast<int16_t>(sum.real() + spread(s_random));
        samples[n].q = static_cast<int16_t>(sum.imag() + spread(s_random));
    }
    return samples;
}

} // namespace

TEST(Spectrum, BandsFollowTheWifiBandSetting)
{
    CHECK(availableBands(GS_WIFI_BAND_2_4_GHZ) == (std::vector<Band>{Band::Ghz24}));
    CHECK(availableBands(GS_WIFI_BAND_5_8_GHZ) == (std::vector<Band>{Band::Ghz52, Band::Ghz58}));
    CHECK(availableBands(GS_WIFI_BAND_DUAL) == (std::vector<Band>{Band::Ghz24, Band::Ghz52, Band::Ghz58}));
    // 5.8, 5.2, 2.4: the first one there is.
    CHECK(defaultBand(GS_WIFI_BAND_DUAL) == Band::Ghz58);
    CHECK(defaultBand(GS_WIFI_BAND_5_8_GHZ) == Band::Ghz58);
    CHECK(defaultBand(GS_WIFI_BAND_2_4_GHZ) == Band::Ghz24);
}

TEST(Spectrum, KeysStepThroughTheAvailableBands)
{
    resetSpectrumControl(GS_WIFI_BAND_DUAL);
    CHECK(spectrumControl().band == Band::Ghz58);
    stepSpectrumBand(-1);
    CHECK(spectrumControl().band == Band::Ghz52);
    stepSpectrumBand(-1);
    CHECK(spectrumControl().band == Band::Ghz24);
    stepSpectrumBand(-1);
    CHECK(spectrumControl().band == Band::Ghz58);

    // The setting changes to a band without the shown one.
    allowSpectrumBands(GS_WIFI_BAND_2_4_GHZ);
    CHECK(spectrumControl().band == Band::Ghz24);
    stepSpectrumBand(1);
    CHECK(spectrumControl().band == Band::Ghz24);
}

TEST(Spectrum, KeysStepThroughTheSignals)
{
    resetSpectrumControl(GS_WIFI_BAND_DUAL);
    SpectrumSnapshot snapshot;
    snapshot.band = Band::Ghz58;
    snapshot.signals.resize(3);
    snapshot.signals[0].mhz = 5700.0f;
    snapshot.signals[1].mhz = 5800.0f;
    snapshot.signals[2].mhz = 5900.0f;
    snapshot.target = 1;
    publishSpectrum(snapshot);
    stepSpectrumTarget(1);
    CHECK_EQ(currentSpectrum()->target, 2);
    CHECK_EQ(spectrumControl().target_mhz, 5900.0f);
    stepSpectrumTarget(1);
    CHECK_EQ(currentSpectrum()->target, 0);
    // The transport drops a target it lost, but not one chosen meanwhile.
    dropSpectrumTarget(Band::Ghz58, 5900.0f);
    CHECK_EQ(spectrumControl().target_mhz, 5700.0f);
    dropSpectrumTarget(Band::Ghz58, 5700.0f);
    CHECK_EQ(spectrumControl().target_mhz, 0.0f);

    // The signals of the old band are not those of the new one.
    stepSpectrumBand(-1);
    stepSpectrumTarget(1);
    CHECK_EQ(spectrumControl().target_mhz, 0.0f);
}

TEST(Spectrum, StepsCoverEachBandWithoutGaps)
{
    for (const Band band : {Band::Ghz24, Band::Ghz52, Band::Ghz58})
    {
        const std::vector<SweepStep>& steps = sweepSteps(band);
        CHECK_EQ(steps.front().from_mhz, bandInfo(band).from_mhz);
        CHECK_EQ(steps.back().to_mhz, bandInfo(band).to_mhz);
        for (size_t n = 0; n < steps.size(); n++)
        {
            CHECK_EQ(tunedMhz(steps[n].channel) + 10.0f, steps[n].center_mhz);
            CHECK(steps[n].to_mhz - steps[n].center_mhz <= 20.0f);
            if (n > 0)
            {
                CHECK_EQ(steps[n].from_mhz, steps[n - 1].to_mhz);
            }
        }
    }
}

TEST(Spectrum, PacketsAreExpectedOnRealChannels)
{
    const auto channels = [](float mhz, float width)
    {
        Signal signal;
        signal.mhz = mhz;
        signal.width_mhz = width;
        std::vector<int> result = packetChannels(signal);
        std::sort(result.begin(), result.end());
        return result;
    };
    CHECK(channels(5744.0f, 18.0f) == (std::vector<int>{149}));
    CHECK(channels(5210.0f, 76.0f) == (std::vector<int>{36, 40, 44, 48}));
    CHECK(channels(5190.0f, 36.0f) == (std::vector<int>{36, 40}));
    // The upper end of a signal that begins below the band.
    CHECK(channels(5646.0f, 11.0f) == (std::vector<int>{128, 132}));
    CHECK(channels(2437.5f, 18.0f) == (std::vector<int>{6}));
    // Nobody on a Wi-Fi channel causes this one.
    CHECK(channels(5945.0f, 8.0f).empty());
}

TEST(Spectrum, LevelsStayWhenTheReceiverLowersItsGain)
{
    SweepLevels levels(Band::Ghz58);
    const std::vector<SweepStep>& steps = sweepSteps(Band::Ghz58);
    PowerSpectrum quiet;
    quiet.fill(6.0f);
    PowerSpectrum signal = quiet;
    std::fill(signal.begin() + 100, signal.begin() + 156, 30.0f);
    PowerSpectrum burst = signal;
    for (float& value : burst)
    {
        value -= 12.0f;
    }
    std::vector<float> result;
    for (int n = 0; n < 6; n++)
    {
        for (size_t step = 0; step < steps.size(); step++)
        {
            levels.addStep(step, step != 3 ? quiet : n == 5 ? burst : signal);
        }
        result = levels.finish();
        CHECK(std::abs(*std::max_element(result.begin(), result.end()) - 24.0f) < 0.1f);
        CHECK(std::abs(*std::min_element(result.begin(), result.end())) < 0.1f);
    }
}

TEST(Spectrum, NoiseShapeOfTheReceiverIsRemoved)
{
    SweepLevels levels(Band::Ghz58);
    PowerSpectrum noise;
    for (size_t bin = 0; bin < noise.size(); bin++)
    {
        const float offset = (static_cast<float>(bin) - 128.0f) / 128.0f;
        noise[bin] = 6.0f - 12.0f * offset * offset;
    }
    PowerSpectrum signal = noise;
    std::fill(signal.begin() + 100, signal.begin() + 156, 30.0f);
    std::vector<float> result;
    for (int n = 0; n < 10; n++)
    {
        for (size_t step = 0; step < sweepSteps(Band::Ghz58).size(); step++)
        {
            CHECK(!levels.addStep(step, step == 3 ? signal : noise));
        }
        result = levels.finish();
    }
    CHECK(std::abs(*std::min_element(result.begin(), result.end())) < 1.0f);
    CHECK(*std::max_element(result.begin(), result.end()) > 23.0f);
    CHECK(std::count_if(result.begin(), result.end(), [](float level) { return level > 1.0f; }) < 30);
}

// Channels 1, 6 and 11 are at the same place in all three steps of the band.
TEST(Spectrum, BusyWifiChannelsAreNotTakenForTheReceiver)
{
    PowerSpectrum quiet;
    quiet.fill(6.0f);
    PowerSpectrum packets = quiet;
    std::fill(packets.begin() + 10, packets.begin() + 118, 30.0f);
    SweepLevels all(Band::Ghz24);
    SweepLevels two(Band::Ghz24);
    std::vector<float> from_all;
    std::vector<float> from_two;
    for (size_t n = 0; n < 60; n++)
    {
        for (size_t step = 0; step < 3; step++)
        {
            // Half of the time on all three, or all the time on two of them.
            all.addStep(step, n == 59 || (n + step) % 2 == 0 ? packets : quiet);
            two.addStep(step, step != 1 ? packets : quiet);
        }
        from_all = all.finish();
        from_two = two.finish();
    }
    const auto level = [](const std::vector<float>& levels, float mhz)
    {
        const BandInfo& info = bandInfo(Band::Ghz24);
        return levels[static_cast<size_t>((mhz - info.from_mhz) / (info.to_mhz - info.from_mhz) * kColumns)];
    };
    CHECK(std::abs(level(from_all, 2412.0f) - 24.0f) < 1.0f);
    CHECK(std::abs(level(from_all, 2437.0f) - 24.0f) < 1.0f);
    CHECK(std::abs(level(from_all, 2462.0f) - 24.0f) < 1.0f);
    CHECK(std::abs(level(from_two, 2412.0f) - 24.0f) < 1.0f);
    CHECK(std::abs(level(from_two, 2437.0f)) < 1.0f);
    CHECK(std::abs(level(from_two, 2462.0f) - 24.0f) < 1.0f);
}

TEST(Spectrum, OverloadedStepsAreMeasuredAgain)
{
    const size_t steps = sweepSteps(Band::Ghz52).size();
    PowerSpectrum quiet;
    quiet.fill(6.0f);
    PowerSpectrum lifted;
    lifted.fill(26.0f);
    PowerSpectrum low;
    low.fill(-20.0f);

    // A nearby transmitter: every step is hit now and then.
    SweepLevels overloaded(Band::Ghz52);
    int repeated = 0;
    for (size_t n = 0; n < 60; n++)
    {
        for (size_t step = 0; step < steps; step++)
        {
            if (overloaded.addStep(step, n > 5 && (n * 7 + step * 3) % 10 == 0 ? lifted : quiet))
            {
                overloaded.repeatStep(step, low);
                repeated++;
            }
        }
        const std::vector<float> result = overloaded.finish();
        if (n > 20)
        {
            CHECK(*std::max_element(result.begin(), result.end()) < 1.0f);
        }
    }
    CHECK(repeated > 30);

    // The strongest of the repeated measurements counts, wherever it comes.
    PowerSpectrum camera = low;
    std::fill(camera.begin() + 70, camera.begin() + 180, 10.0f);
    for (size_t step = 0; step < steps; step++)
    {
        if (step == 5)
        {
            CHECK(overloaded.addStep(step, lifted));
            overloaded.repeatStep(step, low);
            overloaded.repeatStep(step, camera);
            overloaded.repeatStep(step, low);
        }
        else
        {
            overloaded.addStep(step, quiet);
        }
    }
    const std::vector<float> seen = overloaded.finish();
    CHECK(std::abs(*std::max_element(seen.begin(), seen.end()) - 30.0f) < 1.0f);

    // Traffic on an 80 MHz wide channel fills the same three steps again and again.
    SweepLevels wide(Band::Ghz52);
    std::vector<float> result;
    for (size_t n = 0; n < 60; n++)
    {
        for (size_t step = 0; step < steps; step++)
        {
            CHECK(!wide.addStep(step, n > 5 && n % 4 == 3 && step < 3 ? lifted : quiet));
        }
        result = wide.finish();
    }
    CHECK(std::abs(*std::max_element(result.begin(), result.end()) - 20.0f) < 0.5f);
}

TEST(Spectrum, BusyWifiBandIsNoOverload)
{
    PowerSpectrum quiet;
    quiet.fill(6.0f);
    PowerSpectrum busy;
    busy.fill(30.0f);
    SweepLevels levels(Band::Ghz24);
    std::vector<float> result;
    for (size_t n = 0; n < 60; n++)
    {
        for (size_t step = 0; step < sweepSteps(Band::Ghz24).size(); step++)
        {
            CHECK(!levels.addStep(step, n > 5 && (n + step) % 3 == 0 ? busy : quiet));
        }
        result = levels.finish();
    }
    CHECK(!levels.overloaded());
    CHECK(std::abs(*std::max_element(result.begin(), result.end()) - 24.0f) < 0.5f);
}

TEST(Spectrum, SignalsGetTheirPlacesAndChannels)
{
    CHECK_EQ(channelOf(Band::Ghz58, 5825.0f, 12.0f, SignalKind::Analog), std::string("A3"));
    CHECK_EQ(channelOf(Band::Ghz58, 5745.0f, 18.0f, SignalKind::Wifi), std::string("Wi-Fi 149"));
    CHECK_EQ(channelOf(Band::Ghz52, 5180.0f, 18.0f, SignalKind::Wifi), std::string("Wi-Fi 36"));
    CHECK_EQ(channelOf(Band::Ghz52, 5210.0f, 76.0f, SignalKind::Wifi), std::string("Wi-Fi 36-48"));
    CHECK_EQ(channelOf(Band::Ghz24, 2437.0f, 18.0f, SignalKind::Esp32), std::string("Wi-Fi 6"));
}

TEST(Spectrum, CamerasStayInTheListBetweenTheirBursts)
{
    SpectrumModel model(Band::Ghz58);
    double now = 0.0;
    const auto run = [&](const std::vector<std::vector<float>>& signals, double until)
    {
        for (; now < until; now += 0.5)
        {
            model.addSweep(pass(Band::Ghz58, signals), now);
        }
    };
    run({{5700.0f, 18.0f, 25.0f}, {5805.0f, 18.0f, 25.0f}}, 3.0);
    model.identify(5700.0f, SignalKind::Wifi, false, 5700.0f, now);
    model.identify(5805.0f, SignalKind::OpenIpc, false, 5805.0f, now);
    run({}, 25.0);
    REQUIRE(model.signals().size() == 1);
    CHECK_EQ(static_cast<int>(model.signals()[0].kind), static_cast<int>(SignalKind::OpenIpc));
    // A closer look heard it again; without one it goes.
    model.identify(5805.0f, SignalKind::OpenIpc, false, 5805.0f, now);
    run({}, 50.0);
    CHECK_EQ(model.signals().size(), size_t(1));
    run({}, 60.0);
    CHECK(model.signals().empty());
}

TEST(Spectrum, PresenceTellsVideoFromPackets)
{
    SpectrumModel model(Band::Ghz58);
    for (int n = 0; n < 40; n++)
    {
        std::vector<std::vector<float>> signals = {{5700.0f, 18.0f, 25.0f}};
        if (n % 5 == 0)
        {
            signals.push_back({5800.0f, 18.0f, 25.0f});
        }
        model.addSweep(pass(Band::Ghz58, signals), n * 0.4);
    }
    const std::vector<Signal> signals = model.signals();
    REQUIRE(signals.size() == 2);
    CHECK(signals[0].presence > 0.9f);
    CHECK(signals[1].presence < 0.5f);
}

TEST(Spectrum, AKnownSignalKeepsItsNameThroughAMiss)
{
    SpectrumModel model(Band::Ghz58);
    model.addSweep(pass(Band::Ghz58, {{5825.0f, 12.0f, 25.0f}}), 0.0);
    REQUIRE(model.nextToIdentify(0.0).has_value());
    model.identify(5825.0f, SignalKind::Analog, true, 5824.6f, 0.0);
    CHECK(!model.nextToIdentify(1.0).has_value());
    model.identify(5825.0f, SignalKind::Unknown, false, std::nullopt, 1.0);
    CHECK(model.signals()[0].kind == SignalKind::Analog);
    CHECK(model.signals()[0].pal);
    model.identify(5825.0f, SignalKind::Unknown, false, std::nullopt, 2.0);
    model.identify(5825.0f, SignalKind::Unknown, false, std::nullopt, 3.0);
    CHECK(model.signals()[0].kind == SignalKind::Unknown);
}

TEST(Spectrum, AnalogVideoIsOneSignalAndNarrowOnesAreLeftOut)
{
    SpectrumModel model(Band::Ghz58);
    const std::vector<std::vector<float>> on_air = {{5824.0f, 4.0f, 34.0f}, {5832.0f, 3.5f, 25.0f}, {5700.0f, 4.0f, 30.0f}};
    model.addSweep(pass(Band::Ghz58, on_air), 0.0);
    CHECK(model.signals().empty());
    model.identify(5824.0f, SignalKind::Analog, false, 5824.5f, 0.0);
    for (int n = 1; n < 10; n++)
    {
        model.addSweep(pass(Band::Ghz58, on_air), n * 0.4);
        const std::vector<Signal> signals = model.signals();
        REQUIRE(signals.size() == 1);
        CHECK_EQ(signals[0].channel, std::string("A3"));
    }
}

TEST(Spectrum, PartsOfAWifiSignalAreOne)
{
    SpectrumModel model(Band::Ghz24);
    for (int n = 0; n < 10; n++)
    {
        model.addSweep(pass(Band::Ghz24, {{2406.0f, 6.0f, 30.0f}, {2417.0f, 6.0f, 20.0f}, {2462.0f, 18.0f, 20.0f}}), n * 0.4);
        if (n == 0)
        {
            model.identify(2406.0f, SignalKind::Wifi, false, 2412.0f, 0.0);
        }
    }
    const std::vector<Signal> signals = model.signals();
    REQUIRE(signals.size() == 2);
    CHECK_EQ(signals[0].channel, std::string("Wi-Fi 1"));
    CHECK_EQ(signals[0].mhz, 2412.0f);
    CHECK_EQ(signals[1].channel, std::string("Wi-Fi 11"));
}

// Levels and places as an Avatar one meter away showed them.
TEST(Spectrum, WhatAStrongTransmitterSpreadsIsNoSignal)
{
    SpectrumModel model(Band::Ghz58);
    double now = 0.0;
    const auto run = [&](const std::vector<std::vector<float>>& signals)
    {
        for (int n = 0; n < 10; n++, now += 0.4)
        {
            model.addSweep(pass(Band::Ghz58, signals), now);
        }
    };
    const std::vector<std::vector<float>> on_air = {{5770.0f, 11.0f, 45.0f},
                                                    {5783.0f, 9.0f, 28.0f},
                                                    {5744.0f, 14.0f, 20.0f},
                                                    {5796.0f, 11.0f, 15.0f},
                                                    {5700.0f, 11.0f, 15.0f}};
    run(on_air);
    CHECK_EQ(model.signals().size(), size_t(5));
    model.identify(5770.0f, SignalKind::Avatar, false, std::nullopt, now);
    model.identify(5796.0f, SignalKind::Avatar, false, std::nullopt, now);
    run(on_air);
    std::vector<Signal> signals = model.signals();
    REQUIRE(signals.size() == 2);
    // Too far away to belong to it.
    CHECK(signals[0].kind == SignalKind::Unknown);
    CHECK(signals[1].kind == SignalKind::Avatar);
    CHECK(std::abs(signals[1].mhz - 5770.0f) < 2.0f);

    // Another system in the same place is a signal.
    model.identify(5796.0f, SignalKind::OpenIpc, false, 5795.0f, now);
    model.identify(5744.0f, SignalKind::Analog, false, 5745.0f, now);
    run(on_air);
    signals = model.signals();
    REQUIRE(signals.size() == 4);
    CHECK(signals[1].kind == SignalKind::Analog);
    CHECK(signals[2].kind == SignalKind::Avatar);
    CHECK(signals[3].kind == SignalKind::OpenIpc);
}

// A side line shows the TV lines too. Two transmitters of similar strength are two.
TEST(Spectrum, ASideLineOfAnalogVideoIsNoTransmitter)
{
    for (const float level : {14.0f, 38.0f})
    {
        SpectrumModel model(Band::Ghz58);
        const std::vector<std::vector<float>> on_air = {{5824.5f, 5.0f, 43.0f}, {5835.5f, 6.0f, level}};
        model.addSweep(pass(Band::Ghz58, on_air), 0.0);
        model.identify(5824.5f, SignalKind::Analog, false, 5824.5f, 0.0);
        model.identify(5835.5f, SignalKind::Analog, false, 5835.5f, 0.0);
        model.addSweep(pass(Band::Ghz58, on_air), 0.4);
        CHECK_EQ(model.signals().size(), level < 20.0f ? size_t(1) : size_t(2));
    }
}

// Wide enough for video and on the air all the time: an unknown system, however close.
TEST(Spectrum, UnknownVideoBesideAStrongTransmitterStays)
{
    SpectrumModel model(Band::Ghz58);
    const std::vector<std::vector<float>> on_air = {{5770.0f, 20.0f, 40.0f}, {5797.0f, 20.0f, 25.0f}};
    model.addSweep(pass(Band::Ghz58, on_air), 0.0);
    model.identify(5770.0f, SignalKind::Avatar, false, std::nullopt, 0.0);
    model.identify(5797.0f, SignalKind::Digital, false, std::nullopt, 0.0);
    model.addSweep(pass(Band::Ghz58, on_air), 0.4);
    CHECK_EQ(model.signals().size(), size_t(2));
}

// The driver of the RTL8822E tunes slowly to these middles of 40 MHz wide channels
// (is_spur_combo_8822e).
TEST(Spectrum, StepsAvoidTheSlowChannels)
{
    for (const Band band : {Band::Ghz52, Band::Ghz58})
    {
        const BandInfo& info = bandInfo(band);
        float covered = info.from_mhz;
        for (const SweepStep& step : sweepSteps(band))
        {
            for (const float slow : {5270.0f, 5510.0f, 5590.0f, 5755.0f, 5795.0f, 5835.0f})
            {
                CHECK(std::abs(step.center_mhz - slow) > 1.0f);
            }
            CHECK_EQ(step.from_mhz, covered);
            CHECK(step.center_mhz - step.from_mhz <= 15.0f);
            CHECK(step.to_mhz - step.center_mhz <= 15.0f);
            covered = step.to_mhz;
        }
        CHECK_EQ(covered, info.to_mhz);
    }
}

TEST(Spectrum, WaterfallStartsWithTheNewestRow)
{
    SpectrumModel model(Band::Ghz58);
    model.addSweep(pass(Band::Ghz58, {{5700.0f, 18.0f, 25.0f}}), 0.0);
    model.addSweep(pass(Band::Ghz58, {{5900.0f, 18.0f, 25.0f}}), 1.0);
    const std::vector<uint8_t> rows = model.waterfall();
    const auto column = [](float mhz)
    {
        return static_cast<size_t>((mhz - 5640.0f) / 310.0f * kColumns);
    };
    CHECK_EQ(static_cast<int>(rows[column(5900.0f)]), 125);
    CHECK(rows[column(5700.0f)] < 20);
    CHECK_EQ(static_cast<int>(rows[kColumns + column(5700.0f)]), 125);
}

// The scale of the waterfall says one minute, however long the passes take.
TEST(Spectrum, WaterfallRowsAreEquallyLong)
{
    SpectrumModel model(Band::Ghz58);
    const size_t column = static_cast<size_t>((5700.0f - 5640.0f) / 310.0f * kColumns);
    double now = 0.0;
    model.addSweep(pass(Band::Ghz58, {{5700.0f, 18.0f, 25.0f}}), now);
    for (int n = 0; now < 30.0; n++)
    {
        // Passes alone, and with a look or a picture in between.
        now += n % 5 == 4 ? 2.1 : 0.42;
        model.addSweep(pass(Band::Ghz58, {}), now);
    }
    const std::vector<uint8_t> rows = model.waterfall();
    int row = 0;
    while (row < kRows && rows[static_cast<size_t>(row) * kColumns + column] < 100)
    {
        row++;
    }
    CHECK(std::abs(row * kHistorySeconds / kRows - now) < 1.0);
    // Longer than the whole history.
    model.addSweep(pass(Band::Ghz58, {{5700.0f, 18.0f, 25.0f}}), now + 500.0);
    CHECK_EQ(static_cast<int>(model.waterfall()[static_cast<size_t>(kRows - 1) * kColumns + column]), 125);
}

TEST(Spectrum, PowerShowsAToneAtItsFrequency)
{
    std::vector<IqSample> tone(1024);
    for (size_t n = 0; n < tone.size(); n++)
    {
        const float phase = 2.0f * kPi * 5.0f / 40.0f * static_cast<float>(n);
        tone[n] = {static_cast<int16_t>(500.0f * std::cos(phase)), static_cast<int16_t>(500.0f * std::sin(phase))};
    }
    for (const size_t piece : {size_t(0), size_t(256)})
    {
        const PowerSpectrum power = measurePower(tone, piece);
        CHECK_EQ(std::max_element(power.begin(), power.end()) - power.begin(), 128 + 32);
    }
}

// An RTL8812EU beside a strong transmitter: one sample in twenty is wrong.
TEST(Spectrum, WrongSamplesDoNotLiftTheNoise)
{
    std::mt19937 random(5);
    std::normal_distribution<float> spread(0.0f, 14.0f);
    std::uniform_int_distribution<int> wrong(-380, 380);
    std::vector<IqSample> clean(4096);
    for (IqSample& sample : clean)
    {
        sample = {static_cast<int16_t>(spread(random)), static_cast<int16_t>(spread(random))};
    }
    std::vector<IqSample> spiky = clean;
    for (size_t n = 7; n < spiky.size(); n += 13 + n % 11)
    {
        spiky[n] = {static_cast<int16_t>(wrong(random)), static_cast<int16_t>(wrong(random))};
    }
    const auto mean = [](const PowerSpectrum& power)
    {
        return std::accumulate(power.begin(), power.end(), 0.0f) / static_cast<float>(power.size());
    };
    for (const size_t piece : {size_t(0), size_t(256)})
    {
        CHECK(std::abs(mean(measurePower(spiky, piece)) - mean(measurePower(clean, piece))) < 1.5f);
    }

    // The start of a packet in the noise is no spike.
    std::vector<IqSample> packet = clean;
    for (size_t n = 2000; n < packet.size(); n++)
    {
        packet[n] = {static_cast<int16_t>(clean[n].i * 30), static_cast<int16_t>(clean[n].q * 30)};
    }
    CHECK(mean(measurePower(packet)) > mean(measurePower(clean)) + 25.0f);
}

TEST(Spectrum, AnalogVideoIsFoundAndNoiseIsNot)
{
    const AnalogVideo video = detectAnalogVideo(demodulateFm(analogCapture(5000.0, 1.0f, 30.0f), kRate), kRate);
    CHECK(video.found);
    CHECK(!video.pal);
    CHECK(video.strength <= 1.0f);
    const AnalogVideo pal = detectAnalogVideo(demodulateFm(analogCapture(5000.0, 1.0f, 30.0f, kPal), kRate), kRate);
    CHECK(pal.found);
    CHECK(pal.pal);
    CHECK(!detectAnalogVideo(demodulateFm(std::vector<IqSample>(16384), kRate), kRate).found);
    std::mt19937 random(2);
    std::normal_distribution<float> spread(0.0f, 100.0f);
    std::vector<IqSample> noise(16384);
    for (IqSample& sample : noise)
    {
        sample = {static_cast<int16_t>(spread(random)), static_cast<int16_t>(spread(random))};
    }
    CHECK(!detectAnalogVideo(demodulateFm(noise, kRate), kRate).found);
}

TEST(Spectrum, AvatarIsFoundByItsSymbolLength)
{
    const auto listen = [](const auto& capture, int count)
    {
        AvatarRhythm rhythm;
        for (int n = 0; n < count; n++)
        {
            rhythm.add(capture(n * 1234.5), kRate);
        }
        return rhythm;
    };
    const auto ofdm = [](double symbol_us, double prefix_us)
    {
        return [=](double from_us) { return ofdmCapture(from_us, symbol_us, prefix_us, 50.0f); };
    };
    const AvatarRhythm avatar = listen(ofdm(91.43, 6.9), 4);
    CHECK(avatar.found());
    CHECK(avatar.strength() > 0.05f && avatar.strength() < 0.15f);
    // One capture is not enough to be sure.
    CHECK(!listen(ofdm(91.43, 6.9), 1).found());
    // Other systems with symbols: LTE and DJI, Wi-Fi, and one close to Avatar.
    CHECK(!listen(ofdm(66.67, 4.7), 4).found());
    CHECK(!listen(ofdm(3.2, 0.8), 4).found());
    CHECK(!listen(ofdm(90.0, 6.9), 4).found());
    // Analog video resembles itself at many shifts.
    for (const float carrier : {0.0f, 1.0f})
    {
        CHECK(!listen([=](double from_us) { return analogCapture(from_us, carrier, 30.0f); }, 4).found());
        CHECK(!listen([=](double from_us) { return analogCapture(from_us, carrier, 30.0f, kPal); }, 4).found());
    }
    // Noise, silence and captures that are too short.
    CHECK(!listen([](double) { return analogCapture(0.0, 0.0f, 3000.0f); }, 4).found());
    CHECK(!listen([](double) { return std::vector<IqSample>(16384); }, 4).found());
    CHECK(listen([](double) { return std::vector<IqSample>(1000); }, 4).captureCount() == 0);
    CHECK(!AvatarRhythm().found());
}

TEST(Spectrum, DjiAndHdZeroAreFoundByTheirSymbolLengths)
{
    const auto listen = [](const auto& capture, int count)
    {
        SymbolRhythm rhythm;
        for (int n = 0; n < count; n++)
        {
            rhythm.add(capture(n * 1234.5), kRate);
        }
        return rhythm.system();
    };
    const auto ofdm = [](double symbol_us, double prefix_us)
    {
        // 18 MHz wide, as the receiver would cut it: the symbol length lies between two samples, and
        // carriers far outside would not match at either.
        const int spacing = std::max(1, static_cast<int>(18.0 * symbol_us / 97.0));
        return [=](double from_us) { return ofdmCapture(from_us, symbol_us, prefix_us, 50.0f, spacing); };
    };
    CHECK(listen(ofdm(1000.0 / 15.0, 4.76), 4) == DigitalSystem::Dji);
    CHECK(listen(ofdm(1000.0 / 30.0, 2.38), 4) == DigitalSystem::Dji);
    CHECK(listen(ofdm(1024.0 / 27.0, 32.0 / 27.0), 4) == DigitalSystem::HdZero);
    CHECK(listen(ofdm(1024.0 / 17.0, 32.0 / 17.0), 4) == DigitalSystem::HdZero);
    // Fewer captures are not enough to be sure.
    CHECK(listen(ofdm(1000.0 / 15.0, 4.76), 3) == DigitalSystem::None);
    // Avatar, Wi-Fi 4 and 6, and symbols a little longer or shorter.
    CHECK(listen(ofdm(91.43, 6.9), 4) == DigitalSystem::None);
    CHECK(listen(ofdm(3.2, 0.8), 4) == DigitalSystem::None);
    CHECK(listen(ofdm(12.8, 0.8), 4) == DigitalSystem::None);
    CHECK(listen(ofdm(69.0, 4.76), 4) == DigitalSystem::None);
    CHECK(listen(ofdm(37.0, 1.19), 4) == DigitalSystem::None);
    // Analog video and a carrier without modulation resemble themselves at these shifts too.
    for (const float carrier : {0.0f, 1.0f})
    {
        CHECK(listen([=](double from_us) { return analogCapture(from_us, carrier, 30.0f); }, 4) == DigitalSystem::None);
        CHECK(listen([=](double from_us) { return analogCapture(from_us, carrier, 30.0f, kPal); }, 4) ==
              DigitalSystem::None);
    }
    const auto carrier = [](double)
    {
        std::vector<IqSample> samples(16384);
        for (size_t n = 0; n < samples.size(); n++)
        {
            samples[n].i = static_cast<int16_t>(300.0 * std::cos(0.7 * static_cast<double>(n)));
            samples[n].q = static_cast<int16_t>(300.0 * std::sin(0.7 * static_cast<double>(n)));
        }
        return samples;
    };
    CHECK(listen(carrier, 4) == DigitalSystem::None);
    // Noise, silence and captures that are too short.
    CHECK(listen([](double) { return analogCapture(0.0, 0.0f, 3000.0f); }, 4) == DigitalSystem::None);
    CHECK(listen([](double) { return std::vector<IqSample>(16384); }, 4) == DigitalSystem::None);
    CHECK(listen([](double) { return std::vector<IqSample>(1000); }, 4) == DigitalSystem::None);
}

TEST(Spectrum, HdZeroHasItsOwnChannels)
{
    CHECK(isHdZeroChannel(5658.0f));
    CHECK(isHdZeroChannel(5917.0f));
    CHECK(isHdZeroChannel(5705.0f));
    CHECK(isHdZeroChannel(5362.0f));
    // The measured middle is not exact.
    CHECK(isHdZeroChannel(5663.0f));
    CHECK(!isHdZeroChannel(5677.0f));
    CHECK(!isHdZeroChannel(5860.0f));
    CHECK(!isHdZeroChannel(2437.0f));

    CHECK_EQ(channelOf(Band::Ghz58, 5843.0f, 27.0f, SignalKind::HdZero), std::string("R6"));
    CHECK_EQ(channelOf(Band::Ghz58, 5760.0f, 27.0f, SignalKind::HdZero), std::string("F2"));
    // A7 is closer, but only analog video uses it.
    CHECK_EQ(channelOf(Band::Ghz58, 5744.5f, 27.0f, SignalKind::HdZero), std::string("near F1"));
    CHECK_EQ(channelOf(Band::Ghz52, 5399.0f, 27.0f, SignalKind::HdZero), std::string("L2"));
}

// DJI has channels 20 MHz apart. What is narrower beside a strong one is its spread power.
TEST(Spectrum, TwoDjiSideBySideAreTwo)
{
    for (const float width : {19.0f, 10.0f})
    {
        SpectrumModel model(Band::Ghz58);
        const std::vector<std::vector<float>> on_air = {{5768.5f, 18.0f, 40.0f}, {5794.5f, width, 25.0f}};
        model.addSweep(pass(Band::Ghz58, on_air), 0.0);
        model.identify(5768.5f, SignalKind::Dji, false, std::nullopt, 0.0);
        model.identify(5794.5f, SignalKind::Dji, false, std::nullopt, 0.0);
        model.addSweep(pass(Band::Ghz58, on_air), 0.4);
        CHECK_EQ(model.signals().size(), width > 18.0f ? size_t(2) : size_t(1));
    }
}

TEST(Spectrum, PictureIsPutTogetherFromPieces)
{
    for (const Standard& standard : {kNtsc, kPal})
    {
        AnalogStill still;
        still.reset(standard.field_lines == kPal.field_lines);
        double time_us = 0.0;
        for (int n = 0; n < 110; n++)
        {
            std::vector<float> unsmoothed;
            const std::vector<float> video =
                demodulateFm(analogCapture(12345.0 + time_us, -0.5f, 20.0f, standard), kRate, &unsmoothed);
            CHECK(still.addCapture(video, unsmoothed, kRate, time_us + n % 5 - 2));
            time_us += 71000.0 + (n * 7919) % 5000;
        }
        std::vector<uint8_t> rgb;
        CHECK(still.render(rgb) > 0.85f);
        REQUIRE(rgb.size() == static_cast<size_t>(kStillWidth) * kStillHeight * 3);
        // A black and white camera stays that.
        CHECK_EQ(still.burstMhz(), 0.0f);
        std::vector<uint8_t> pixels;
        for (size_t n = 0; n < rgb.size(); n += 3)
        {
            CHECK(rgb[n] == rgb[n + 1] && rgb[n] == rgb[n + 2]);
            pixels.push_back(rgb[n]);
        }
        // Rows of the upper and the lower half with the light side where it belongs.
        for (const bool upper : {true, false})
        {
            int right = 0;
            int filled = 0;
            for (int row = upper ? 20 : 135; row < (upper ? 105 : 220); row++)
            {
                const int left_side = pixels[static_cast<size_t>(row * kStillWidth + 80)];
                const int right_side = pixels[static_cast<size_t>(row * kStillWidth + 240)];
                filled += left_side != 0 || right_side != 0 ? 1 : 0;
                right += (upper ? right_side - left_side : left_side - right_side) > 60 ? 1 : 0;
            }
            CHECK(filled > 68);
            CHECK(right > filled * 9 / 10);
        }
    }
}

// The hue must be right although the time of a capture says nothing about the phase of the carrier,
// with a camera whose quartz is off and with one that sends the carrier too weak.
TEST(Spectrum, PictureHasTheColorsOfTheCamera)
{
    struct Case
    {
        Standard standard;
        double quartz;
        float color;
    };
    for (const Case& test : {Case{kNtsc, 1.0, 1.0f},
                             Case{kPal, 1.0, 1.0f},
                             Case{kNtsc, 1.0 + 80e-6, 1.0f},
                             Case{kPal, 1.0 - 80e-6, 1.0f},
                             Case{kNtsc, 1.0 + 30e-6, 0.3f},
                             Case{kPal, 1.0 + 30e-6, 0.3f}})
    {
        const bool pal = test.standard.field_lines == kPal.field_lines;
        AnalogStill still;
        still.reset(pal);
        const Standard camera = {test.standard.line_us * test.quartz,
                                 test.standard.field_lines,
                                 test.standard.carrier_mhz / test.quartz};
        double time_us = 0.0;
        for (int n = 0; n < 110; n++)
        {
            std::vector<float> unsmoothed;
            const std::vector<float> video =
                demodulateFm(analogCapture(12345.0 + time_us, 0.7f, 20.0f, camera, test.color), kRate, &unsmoothed);
            CHECK(still.addCapture(video, unsmoothed, kRate, time_us + n % 5 - 2));
            time_us += 71000.0 + (n * 7919) % 5000;
        }
        std::vector<uint8_t> rgb;
        CHECK(still.render(rgb) > 0.85f);
        CHECK(still.colorShare() > 0.9f);
        for (const int row : {60, 180})
        {
            for (const int x : {80, 240})
            {
                const std::array<float, 3> wanted = testColor(x / 320.0, row / 240.0);
                for (size_t k = 0; k < 3; k++)
                {
                    // The mean of a small area.
                    float sum = 0.0f;
                    for (int dy = -10; dy < 10; dy++)
                    {
                        for (int dx = -10; dx < 10; dx++)
                        {
                            sum += rgb[static_cast<size_t>((row + dy) * kStillWidth + x + dx) * 3 + k];
                        }
                    }
                    const float expected = std::min(255.0f, wanted[k] / 0.9f * 235.0f + 16.0f);
                    if (std::abs(sum / 400.0f - expected) > 25.0f)
                    {
                        std::printf("pal %d quartz %.6f color %.1f, row %d x %d part %d: %.0f instead of %.0f\n",
                                    pal, test.quartz, test.color, row, x, static_cast<int>(k), sum / 400.0f, expected);
                    }
                    CHECK(std::abs(sum / 400.0f - expected) <= 25.0f);
                }
            }
        }
    }
}
