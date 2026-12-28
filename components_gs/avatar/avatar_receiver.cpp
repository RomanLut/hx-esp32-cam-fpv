#include "avatar_receiver.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <utility>

namespace gs::avatar
{

namespace
{

// A thread that is late catches up with so many recordings, 65 ms, or pieces, 43 ms. More would only delay the video.
constexpr size_t kMostWaiting = 12;
constexpr size_t kMostPiecesWaiting = 24;

//===================================================================================
//===================================================================================
// Bits for each carrier with a value of BeaconContent::modulation.
constexpr int bitsOf(int modulation)
{
    return 2 * (modulation - 1);
}

} // namespace

//===================================================================================
//===================================================================================
Receiver::Receiver(const LinkSettings& settings, int threads, Output output)
    : m_video_offset_mhz(findChannel(settings.channel_mhz) != nullptr ? findChannel(settings.channel_mhz)->videoOffsetMhz() : 0),
      m_thread_count(threads),
      m_pieces(settings.video == VideoMode::AllBlocks),
      m_output(std::move(output)),
      m_link(settings)
{
    m_joiner.on_nal = [this](const uint8_t* data, size_t size)
    {
        if (m_output.nal)
        {
            m_output.nal(data, size);
        }
    };
    m_joiner.on_messages = [this](const std::vector<uint8_t>& messages)
    {
        m_messages.read(messages);
    };
    m_messages.on_flight_controller = [this](const uint8_t* data, size_t size)
    {
        if (m_output.flight_controller)
        {
            m_output.flight_controller(data, size);
        }
    };
    m_joiner.on_lost = m_messages.on_empty = [this]
    {
        if (m_output.flight_controller_gap)
        {
            m_output.flight_controller_gap();
        }
    };
    m_messages.on_status = [this](const VtxStatus& status)
    {
        const std::lock_guard<std::mutex> lock(m_link_mutex);
        m_status.vtx = status;
    };
    m_messages.on_picture_size = [this](int width, int height, const std::vector<uint8_t>& answer)
    {
        const std::lock_guard<std::mutex> lock(m_link_mutex);
        m_status.width = width;
        m_status.height = height;
        // Without this answer there is no video, so it must not get lost behind a rotation.
        if (m_link.isSending() && m_sending_rotation)
        {
            m_size_answer = answer;
        }
        else
        {
            m_link.send(answer);
            m_sending_rotation = false;
        }
    };
    m_messages.on_rotation = [this](uint32_t degrees)
    {
        const std::lock_guard<std::mutex> lock(m_link_mutex);
        if (degrees == m_rotation)
        {
            m_status.rotation = degrees;
            m_status.rotation_failed = false;
        }
    };
    for (int n = 0; n < threads; n++)
    {
        m_threads.emplace_back(&Receiver::work, this);
    }
}

//===================================================================================
//===================================================================================
Receiver::~Receiver()
{
    {
        const std::lock_guard<std::mutex> lock(m_jobs_mutex);
        m_stop = true;
    }
    m_more.notify_all();
    for (std::thread& thread : m_threads)
    {
        thread.join();
    }
}

//===================================================================================
//===================================================================================
void Receiver::add(const Link::Recording& recording, const uint64_t* first_half, const uint64_t* second_half, size_t half_size, size_t count)
{
    if (JobPointer job = takeUnused(); job != nullptr)
    {
        job->recording = recording;
        job->samples.resize(2 * half_size);
        job->count = std::min(count, job->samples.size());
        std::copy_n(first_half, half_size, job->samples.begin());
        std::copy_n(second_half, half_size, job->samples.begin() + static_cast<ptrdiff_t>(half_size));
        queue(std::move(job));
    }
}

//===================================================================================
//===================================================================================
void Receiver::addPiece(const Link::Recording& recording, const uint64_t* words)
{
    if (JobPointer job = takeUnused(); job != nullptr)
    {
        job->recording = recording;
        job->samples.assign(words, words + Unfolder::kWords);
        queue(std::move(job));
    }
}

//===================================================================================
//===================================================================================
// For the next recording, or nothing when it is left out. While the signal is searched, a recording takes three times as
// long. Then only as many are looked at as there are threads, so that the results are not from long ago.
Receiver::JobPointer Receiver::takeUnused()
{
    bool searching = false;
    {
        const std::lock_guard<std::mutex> lock(m_link_mutex);
        searching = !m_link.offset().has_value();
        m_status.recordings++;
    }
    const size_t most_waiting = searching ? static_cast<size_t>(m_thread_count) : m_pieces ? kMostPiecesWaiting : kMostWaiting;
    {
        const std::lock_guard<std::mutex> lock(m_jobs_mutex);
        if (m_waiting.size() < most_waiting)
        {
            if (m_unused.empty())
            {
                return std::make_unique<Job>();
            }
            JobPointer job = std::move(m_unused.back());
            m_unused.pop_back();
            return job;
        }
    }
    const std::lock_guard<std::mutex> lock(m_link_mutex);
    m_status.left_out++;
    return nullptr;
}

//===================================================================================
//===================================================================================
void Receiver::queue(JobPointer job)
{
    {
        const std::lock_guard<std::mutex> lock(m_jobs_mutex);
        job->number = m_next_number++;
        m_waiting.push_back(std::move(job));
    }
    m_more.notify_one();
}

//===================================================================================
//===================================================================================
void Receiver::work()
{
    if (m_output.prepare_thread)
    {
        m_output.prepare_thread();
    }
    RecordingDecoder decoder(m_video_offset_mhz);
    // Where the burst began in the last one of each of the four pieces of a frame. The next one is much like it.
    std::array<std::optional<double>, 4> starts;
    for (;;)
    {
        JobPointer job;
        {
            std::unique_lock<std::mutex> lock(m_jobs_mutex);
            m_more.wait(lock, [this] { return m_stop || !m_waiting.empty(); });
            if (m_stop)
            {
                return;
            }
            job = std::move(m_waiting.front());
            m_waiting.pop_front();
        }
        std::optional<double> offset;
        int modulation = 0;
        {
            const std::lock_guard<std::mutex> lock(m_link_mutex);
            offset = m_link.offset();
            modulation = m_status.modulation;
        }
        const auto start = std::chrono::steady_clock::now();
        if (m_pieces)
        {
            decoder.expectBits(bitsOf(modulation));
            std::optional<double>& expected = starts[job->recording.number % starts.size()];
            job->reception = decoder.decodePiece(job->samples.data(), offset, expected);
            expected = job->reception.synced ? std::optional(job->reception.burst_start) : std::nullopt;
        }
        else
        {
            job->reception = decoder.decode(job->samples.data(), job->count, offset);
        }
        job->decoding_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        finish(std::move(job));
    }
}

//===================================================================================
//===================================================================================
void Receiver::finish(JobPointer job)
{
    std::unique_lock<std::mutex> lock(m_results_mutex);
    const uint64_t number = job->number;
    m_results.emplace(number, std::move(job));
    if (m_delivering)
    {
        return;
    }
    m_delivering = true;
    for (auto first = m_results.begin(); first != m_results.end() && first->first == m_next_result; first = m_results.begin())
    {
        JobPointer ready = std::move(first->second);
        m_results.erase(first);
        m_next_result++;
        lock.unlock();
        deliver(*ready);
        {
            const std::lock_guard<std::mutex> jobs_lock(m_jobs_mutex);
            m_unused.push_back(std::move(ready));
        }
        lock.lock();
    }
    m_delivering = false;
}

//===================================================================================
//===================================================================================
void Receiver::deliver(const Job& job)
{
    const Reception& reception = job.reception;
    int64_t call_frame = 0;
    {
        const std::lock_guard<std::mutex> lock(m_link_mutex);
        m_link.received(job.recording, reception);
        call_frame = m_link.callFrame();
        if (!m_pieces)
        {
            if (const std::optional<int> gain = m_gain.add(std::max(reception.levels[0], reception.levels[1])))
            {
                m_new_gain = gain;
            }
        }
        m_status.decoding_ms += job.decoding_ms;
        m_status.with_signal += reception.synced ? 1 : 0;
        if (!m_pieces && !reception.blocks.empty())
        {
            for (size_t antenna = 0; antenna < reception.levels.size(); antenna++)
            {
                constexpr float kSmoothing = 0.05f;
                float& smooth = m_status.strength_db[antenna];
                const float strength = m_gain.strengthOf(reception.levels[antenna]);
                smooth += (m_status.quality_db == 0.0f ? 1.0f : kSmoothing) * (strength - smooth);
            }
        }
        for (const Block& block : reception.blocks)
        {
            constexpr float kSmoothing = 0.05f;
            const float quality = -block.error_db;
            m_status.quality_db += (m_status.quality_db == 0.0f ? 1.0f : kSmoothing) * (quality - m_status.quality_db);
            m_status.bits_per_carrier = block.complete ? block.bits_per_carrier : m_status.bits_per_carrier;
            m_status.video_bytes += block.complete ? block.video.size() : 0;
        }
        if (!m_link.isReceiving())
        {
            m_status.quality_db = 0.0f;
            m_rate.pause();
        }
        else if (m_pieces && !m_rate_fixed)
        {
            m_totals.pieces = m_status.recordings;
            m_totals.left_out = m_status.left_out;
            m_totals.decoded++;
            m_totals.complete += std::any_of(reception.blocks.begin(), reception.blocks.end(), [](const Block& block) { return block.complete; }) ? 1 : 0;
            m_totals.decoding_ms = m_status.decoding_ms;
            if (const std::optional<int> modulation = m_rate.add(m_totals, m_status.quality_db, m_thread_count))
            {
                m_link.askFor(*modulation);
                m_status.modulation = *modulation;
            }
        }
    }
    if (call_frame != m_call_frame)
    {
        m_call_frame = call_frame;
        m_joiner.reset();
    }
    for (const Block& block : reception.blocks)
    {
        if (block.complete)
        {
            m_joiner.add(block);
        }
    }
    const std::lock_guard<std::mutex> lock(m_link_mutex);
    m_status.blocks = m_joiner.received();
    m_status.blocks_lost = m_joiner.lost();
    sendMessages(call_frame);
}

//===================================================================================
//===================================================================================
// The next message for the VTX when the one before is out. It hears the beacons worse than it is heard, so a rotation is
// sent until it is confirmed.
void Receiver::sendMessages(int64_t call_frame)
{
    // Each of them is sent twice by the link.
    constexpr int kTries = 10;
    if (call_frame != m_told_call)
    {
        m_told_call = call_frame;
        m_rotation_tries = 0;
        m_status.rotation.reset();
        m_status.rotation_failed = false;
        m_size_answer.reset();
    }
    if (m_link.isSending() || !m_link.isReceiving())
    {
        return;
    }
    if (m_size_answer)
    {
        m_link.send(*m_size_answer);
        m_sending_rotation = false;
        m_size_answer.reset();
    }
    else if (m_rotation && !m_status.rotation && !m_status.rotation_failed)
    {
        if (m_rotation_tries == kTries)
        {
            m_status.rotation_failed = true;
            return;
        }
        m_rotation_tries++;
        m_link.send(rotationCommand(*m_rotation, ++m_rotation_number));
        m_sending_rotation = true;
    }
}

//===================================================================================
//===================================================================================
void Receiver::setRotation(std::optional<uint32_t> degrees)
{
    const std::lock_guard<std::mutex> lock(m_link_mutex);
    if (degrees != m_rotation)
    {
        m_rotation = degrees;
        m_rotation_tries = 0;
        m_status.rotation.reset();
        m_status.rotation_failed = false;
    }
}

//===================================================================================
//===================================================================================
std::optional<Link::Steering> Receiver::steering()
{
    const std::lock_guard<std::mutex> lock(m_link_mutex);
    return m_link.steering();
}

//===================================================================================
//===================================================================================
std::optional<int> Receiver::newGain()
{
    const std::lock_guard<std::mutex> lock(m_link_mutex);
    return std::exchange(m_new_gain, std::nullopt);
}

//===================================================================================
//===================================================================================
std::optional<BeaconMessage> Receiver::beaconFor(int64_t frame)
{
    const std::lock_guard<std::mutex> lock(m_link_mutex);
    return m_link.beaconFor(frame);
}

//===================================================================================
//===================================================================================
void Receiver::askFor(int modulation)
{
    const std::lock_guard<std::mutex> lock(m_link_mutex);
    m_link.askFor(modulation);
    m_status.modulation = modulation;
    m_rate_fixed = true;
}

//===================================================================================
//===================================================================================
std::vector<BeaconMessage> Receiver::beacons() const
{
    const std::lock_guard<std::mutex> lock(m_link_mutex);
    return m_link.beacons();
}

//===================================================================================
//===================================================================================
Receiver::Status Receiver::status() const
{
    const std::lock_guard<std::mutex> lock(m_link_mutex);
    Status status = m_status;
    status.receiving = m_link.isReceiving();
    status.in_step = m_link.isInStep();
    status.calls = m_link.calls();
    status.offset = m_link.offset();
    return status;
}

//===================================================================================
//===================================================================================
BeaconPackets::BeaconPackets(double offset_hz, std::vector<uint8_t> header) : m_maker(offset_hz), m_header(std::move(header))
{
}

//===================================================================================
//===================================================================================
void BeaconPackets::prepare(const std::vector<BeaconMessage>& messages, int threads, const std::function<bool()>& wanted)
{
    std::atomic<size_t> next = {0};
    std::vector<std::thread> workers;
    for (int n = 0; n < threads; n++)
    {
        workers.emplace_back([&]
                             {
                                 for (size_t at = next++; at < messages.size() && wanted(); at = next++)
                                 {
                                     if (find(messages[at]) == nullptr)
                                     {
                                         const Packet packet = make(messages[at]);
                                         const std::lock_guard<std::mutex> lock(m_mutex);
                                         m_packets.emplace(messages[at], packet);
                                     }
                                 }
                             });
    }
    for (std::thread& worker : workers)
    {
        worker.join();
    }
}

//===================================================================================
//===================================================================================
BeaconPackets::Packet BeaconPackets::packet(const BeaconMessage& message)
{
    const Packet found = find(message);
    return found != nullptr ? found : make(message);
}

//===================================================================================
//===================================================================================
BeaconPackets::Packet BeaconPackets::find(const BeaconMessage& message) const
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    const auto found = m_packets.find(message);
    return found != m_packets.end() ? found->second : nullptr;
}

//===================================================================================
//===================================================================================
BeaconPackets::Packet BeaconPackets::make(const BeaconMessage& message) const
{
    std::vector<uint8_t> packet = m_header;
    const std::vector<uint8_t> content = m_maker.make(message);
    packet.insert(packet.end(), content.begin(), content.end());
    return std::make_shared<const std::vector<uint8_t>>(std::move(packet));
}

//===================================================================================
//===================================================================================
// The message that was the least late tells the difference of the clocks best. So the largest one counts, and it falls
// slowly in between, because one of the clocks may be a little faster. A much larger one must not come from a single
// damaged message.
int64_t AdapterClock::add(uint32_t first_start, uint32_t sent, int64_t now)
{
    if (!m_started)
    {
        m_last = first_start;
    }
    m_ticks += static_cast<int32_t>(sent - m_last);
    m_last = sent;
    const int64_t offset = m_ticks - now;
    constexpr int64_t kDrift = 10;
    constexpr int64_t kJump = 5000;
    constexpr int kSure = 3;
    m_ahead = m_started && offset - m_offset > kJump ? m_ahead + 1 : 0;
    if (!m_started || (offset > m_offset && (m_ahead == 0 || m_ahead >= kSure)))
    {
        m_offset = offset;
        m_ahead = 0;
    }
    else if (offset <= m_offset)
    {
        m_offset -= kDrift;
    }
    m_started = true;
    return m_ticks;
}

//===================================================================================
//===================================================================================
std::optional<int64_t> AdapterClock::at(int64_t now) const
{
    return m_started ? std::optional(now + m_offset) : std::nullopt;
}

} // namespace gs::avatar
