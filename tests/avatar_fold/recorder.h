#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "IRadio.h"
#include "SelectedChannel.h"
#include "pieces.h"
#include "realtek_iq_stream.h"

// Records the four pieces of each frame as the ground station does.

using Clock = std::chrono::steady_clock;

constexpr uint32_t kFrame = gs::avatar::kFrameTicks;
// The chip counts whole ticks, so one frame in four is longer.
constexpr double kMeanFrame = kFrame + 0.25;
static_assert(RealtekIqStream::kBankSamples == kPieceWords);

//===================================================================================
//===================================================================================
inline double secondsSince(Clock::time_point start)
{
    return std::chrono::duration<double>(Clock::now() - start).count();
}

// The transmitter stays closed for longer than any test runs, and the frames are as long as those of the VTX on average.
RealtekIqStream::Pieces makePieces();
// For sending beacons: all frames have the same length, as the VTX follows the beacons, and in each one the transmitter opens
// once.
RealtekIqStream::Pieces makeSendingPieces();
// Runs the program in the chip and hands over each piece, until `take` returns false.
void run(RealtekIqStream& stream, const RealtekIqStream::Pieces& pieces, const std::function<bool(const RealtekIqStream::ScheduleReport&, const uint64_t*)>& take);

// Tunes the adapter as the ground station does, so all recordings of a channel have the signal at the same place.
SelectedChannel selected(const gs::avatar::Channel& channel);

void savePieces(const std::string& file, const std::vector<Piece>& pieces);

//===================================================================================
//===================================================================================
// What came of one of the four pieces of a frame.
struct Count
{
    uint32_t count = 0;
    double sent_sum = 0;
    int sent_latest = 0;
    // Those that were still being sent when the recording over them began.
    uint32_t late = 0;
    // Words that are still those of the recording before.
    uint64_t old_words = 0;
};

//===================================================================================
//===================================================================================
// Counts what gets lost.
class Losses
{
public:
    void add(const RealtekIqStream::ScheduleReport& report, const uint64_t* words)
    {
        const uint32_t number = report.half & 0xffffff;
        Count& piece = m_pieces[number % 4];
        const int sent = static_cast<int>(report.sent - report.start) / 5;
        m_lost += m_seen > 0 ? number - m_last - 1 : 0;
        m_last = number;
        m_seen++;
        piece.count++;
        piece.sent_sum += sent;
        piece.sent_latest = std::max(piece.sent_latest, sent);
        piece.late += gs::avatar::isPieceDamaged(number, report.start, report.sent) ? 1 : 0;
        std::vector<uint64_t>& old = m_before[number % 2];
        for (size_t n = 0; n < old.size(); n++)
        {
            piece.old_words += old[n] == words[n] ? 1 : 0;
        }
        old.assign(words, words + kPieceWords);
    }

    void print() const
    {
        printf("%u pieces, %u lost\n", m_seen, m_lost);
        for (int n = 0; n < 4; n++)
        {
            const Count& piece = m_pieces[n];
            const double count = std::max(piece.count, 1u);
            printf("piece %d: sent %.0f us after the start of the frame, at most %d, %u too late; %.2f of %u words are old\n", n, piece.sent_sum / count, piece.sent_latest, piece.late,
                   static_cast<double>(piece.old_words) / count, static_cast<uint32_t>(kPieceWords));
        }
    }

private:
    Count m_pieces[4];
    std::vector<uint64_t> m_before[2];
    uint32_t m_seen = 0;
    uint32_t m_last = 0;
    uint32_t m_lost = 0;
};

// Lets a thread run before the others.
void putFirst(std::thread& thread);

//===================================================================================
//===================================================================================
// An RTL8812BU, RTL8822BU or RTL8812EU, tuned and ready for RealtekIqStream, with a thread for its USB events. Throws when there is none.
class Adapter
{
public:
    explicit Adapter(SelectedChannel channel);
    ~Adapter();
    Adapter(const Adapter&) = delete;
    Adapter& operator=(const Adapter&) = delete;

    IRadio& radio() { return *m_radio; }
    RealtekIqStream& stream() { return *m_stream; }
    // What the pieces hold. An RTL8812EU records one antenna at a time.
    gs::avatar::PieceFormat format() const { return m_format; }

private:
    void release();

    libusb_context* m_context = nullptr;
    libusb_device_handle* m_handle = nullptr;
    int m_interface = -1;
    gs::avatar::PieceFormat m_format = gs::avatar::PieceFormat::BothAntennas;
    std::shared_ptr<void> m_lock;
    std::unique_ptr<IRadio> m_radio;
    std::atomic<bool> m_stopping = {false};
    std::thread m_events;
    std::unique_ptr<RealtekIqStream> m_stream;
};
