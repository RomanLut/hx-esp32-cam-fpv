#pragma once

#include <array>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "gs_spectrum_dsp.h"

// Search for the next analog camera, started in the menu of the Analog mode. The radio is behind
// SearchReceiver; the menu, the keys and the screen use the functions at the end.
namespace gs::analog
{

// A recording is taken every 10 MHz, and the receiver hears 8 MHz to either side.
constexpr int kSearchStepMhz = 10;
constexpr int kSearchPlaces = 8;
constexpr int kSearchPlaceMhz = 2;
// Weaker cameras are passed over: their picture is full of white dots or breaks up. In dB above the
// noise, for the strongest 2 MHz of the signal. A camera some rooms away has 15 to 25 dB.
constexpr float kStrongDb = 10.0f;

//===================================================================================
//===================================================================================
// What a recording at one frequency gave.
struct SearchLook
{
    // Levels in dB above the noise, from 8 MHz below the tuned frequency on, 2 MHz each.
    std::array<float, kSearchPlaces> levels = {};
    // The noise itself. Its scale has no absolute zero, but is the same for all recordings.
    float noise_db = 0.0f;
    // Video, if any. Its middle counts from the tuned frequency.
    gs::spectrum::AnalogVideo video;
};

//===================================================================================
//===================================================================================
// The radio as the search needs it. All methods may throw when the adapter does not answer.
class SearchReceiver
{
public:
    virtual ~SearchReceiver() = default;
    // Records at a frequency, which is a multiple of 5 MHz. Only a whole recording, which takes about
    // 40 ms longer, says whether there is video.
    virtual SearchLook look(int mhz, bool whole) = 0;
    // False when the adapter is to be stopped.
    virtual bool wanted() const = 0;
};

//===================================================================================
//===================================================================================
// A camera found.
struct FoundCamera
{
    // Middle of its signal.
    float mhz = 0.0f;
    bool pal = false;
    float level_db = 0.0f;
    // The same on the scale of SearchLook::noise_db.
    float power_db = -1000.0f;
};

//===================================================================================
//===================================================================================
// Result of a round over the band.
struct SearchResult
{
    std::optional<FoundCamera> camera;
    // The camera of the start channel was heard.
    bool own_heard = false;
};

// Levels and noise of a recording at 20 MS/s that is made of pieces, as measurePower() takes them.
SearchLook searchLevels(const std::vector<gs::spectrum::IqSample>& samples, size_t piece);

// Frequencies to record at, from the one next to the start upwards and round to it again.
std::vector<int> searchSteps(int start_mhz);

// Looks for the next strong camera above a channel, after the highest frequency from the lowest on.
// The camera of that channel does not count. One that can only be seen from there does: its picture is
// better on its own channel. on_step gets the tuned frequency and the levels there, on_camera every
// strong camera, also those that are not the next one.
SearchResult findNextCamera(SearchReceiver& receiver, int start_mhz,
                            const std::function<void(int mhz, const SearchLook& look)>& on_step,
                            const std::function<void(const FoundCamera& camera)>& on_camera);

// Position in channels() of the channel closest to a frequency.
int closestChannel(float mhz);

//===================================================================================
//===================================================================================
// What the screen shows of a search.
struct SearchView
{
    struct Bar
    {
        int mhz = 0;
        // Negative: not measured yet.
        float level_db = -1.0f;
        // A strong camera is on this channel.
        bool camera = false;
    };

    // While searching and for a moment after it.
    bool visible = false;
    bool running = false;
    // Where the search is, or the channel it ended on: a position in channels().
    int channel = 0;
    // One for each frequency of channels(), the lowest first.
    std::vector<Bar> bars;
    // Set when no camera was found.
    std::string message;
};

// Menu and keys, on the render thread.
void startSearch();
// The user has stopped the search. Back to the channel where it began, also when a camera was found in
// the moment before.
void cancelSearch();
// Ends the search with the mode. The channel stays.
void stopSearch();
bool searchWanted();
SearchView searchView();
// True once after a search has changed the channel, which has to be saved then.
bool takeChannelFound();

// Runs the search that was asked for on the thread of the receiver and chooses the channel found.
void runSearch(SearchReceiver& receiver);

} // namespace gs::analog
