#include "avatar_receiver.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <stdexcept>
#include <utility>

#ifdef GS_HAVE_ROCKCHIP_MPP
#include "utils/utils.h"
#endif

namespace gs::avatar
{

namespace
{

// A thread that is late catches up with so many recordings, 65 ms, or pieces, 250 ms. More would only delay the video.
// The pieces have more room because each one that is left out damages the picture for up to 0.3 s: on the Oculus Go Android
// sometimes takes all cores for up to 0.2 s. The threads then catch up in about the same time.
constexpr size_t kMostWaiting = 12;
constexpr size_t kMostPiecesWaiting = 140;
// The best of kVideoSteps with 4 bits on each carrier.
constexpr int kFourBitStep = 2;
static_assert(kVideoSteps[kFourBitStep].modulation == 3 && kVideoSteps[kFourBitStep + 1].modulation == 4);

//===================================================================================
//===================================================================================
// Bits for each carrier with a value of BeaconContent::modulation.
constexpr int bitsOf(int modulation)
{
    return 2 * (modulation - 1);
}

//===================================================================================
//===================================================================================
// The VTX does something for these, and does not only remember a value.
constexpr bool isAction(uint8_t setting)
{
    return setting == kPictureSizeSetting || setting == kStartRecordingSetting || setting == kStopRecordingSetting ||
           setting == kFormatStorageSetting;
}

//===================================================================================
//===================================================================================
// Selects the sustained load limit once, before the decoder threads start.
double videoLoadLimit()
{
#ifdef GS_HAVE_ROCKCHIP_MPP
    if (isRadxaZero3())
    {
        return VideoRate::kRadxaZero3Load;
    }
#endif
    return VideoRate::kMostLoad;
}

} // namespace

//===================================================================================
//===================================================================================
// Configures the video rate and connects decoded pictures and messages to their consumers.
Receiver::Receiver(const LinkSettings& settings, int threads, Output output)
    : m_video_offset_mhz(findChannel(settings.channel_mhz) != nullptr ? findChannel(settings.channel_mhz)->videoOffsetMhz() : 0),
      m_thread_count(threads),
      m_pieces(settings.video == VideoMode::AllBlocks),
      m_format(settings.pieces),
      m_output(std::move(output)),
      m_link(settings),
      m_rate(videoLoadLimit())
{
    if (m_format == PieceFormat::OneAntenna)
    {
        // The converters of the RTL8822E leave at most 18 to 20 dB. With 6 bits on each carrier 12 % of the blocks of a VTX
        // beside the adapter were lost, with 4 bits none.
        m_rate.limitTo(kFourBitStep);
    }
    m_joiner.on_nal = [this](const uint8_t* data, size_t size)
    {
        if (m_output.nal)
        {
            m_output.nal(data, size);
        }
    };
    m_joiner.on_picture_end = [this]
    {
        if (m_output.picture_end)
        {
            m_output.picture_end();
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
    m_messages.on_storage = [this](const VtxStorage& storage)
    {
        const std::lock_guard<std::mutex> lock(m_link_mutex);
        m_status.recording = storage.recording;
        m_status.storage = storage;
    };
    m_messages.on_picture_size = [this](const PictureSize& size, const std::vector<uint8_t>& answer)
    {
        const std::lock_guard<std::mutex> lock(m_link_mutex);
        m_status.picture_size = size;
        // Its confirmation may have got lost when the video stopped.
        const auto wanted = m_vtx_settings.find(kPictureSizeSetting);
        if (wanted != m_vtx_settings.end() && wanted->second == settingValue(size))
        {
            confirm(kPictureSizeSetting);
        }
        // Without this answer there is no video, so it must not get lost behind a setting.
        if (m_link.isSending() && m_sending_setting.has_value())
        {
            m_size_answer = answer;
        }
        else
        {
            m_link.send(answer);
            m_sending_setting.reset();
        }
    };
    m_messages.on_setting = [this](uint8_t setting, const std::vector<uint8_t>& value)
    {
        const std::lock_guard<std::mutex> lock(m_link_mutex);
        const auto wanted = m_vtx_settings.find(setting);
        if (wanted == m_vtx_settings.end())
        {
            return;
        }
        // Without a value it could be the answer to the one before, which was sent until just now.
        const bool in_time = m_setting_tries.count(setting) != 0 && m_setting_tries[setting] > 0 && (m_sending_setting != setting || m_link.wasSent());
        if ((setting & kSystemSetting) != 0 ? in_time : wanted->second == value)
        {
            confirm(setting);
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
// Exchange a complete piece for the buffer of a free job. The USB ring must never reuse samples
// while a decoder is reading them, even when a worker falls a full ring behind.
void Receiver::exchangePiece(const Link::Recording& recording, std::vector<uint64_t>& words)
{
    if (words.size() != Unfolder::kWords)
    {
        throw std::invalid_argument("Avatar piece has the wrong number of samples");
    }
    if (JobPointer job = takeUnused(); job != nullptr)
    {
        job->recording = recording;
        job->samples.swap(words);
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
        m_waiting_count = m_waiting.size();
        m_most_waiting = std::max(m_most_waiting, m_waiting.size());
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
            m_waiting_count = m_waiting.size();
        }
        std::optional<double> offset;
        int modulation = 0;
        {
            const std::lock_guard<std::mutex> lock(m_link_mutex);
            offset = m_link.offset();
            modulation = m_status.step.modulation;
            decoder.readReplies(m_link.isBinding());
        }
        const auto start = std::chrono::steady_clock::now();
        if (m_pieces)
        {
            decoder.expectBits(bitsOf(modulation));
            std::optional<double>& expected = starts[job->recording.number % starts.size()];
            job->reception = decoder.decodePiece(job->samples.data(), offset, expected, m_format);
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
    bool repeated = true;
    {
        const std::lock_guard<std::mutex> lock(m_link_mutex);
        repeated = !m_pieces || m_status.step.frames > 1;
        m_link.received(job.recording, reception);
        m_status.decoding_ms += job.decoding_ms;
        m_status.with_signal += reception.synced ? 1 : 0;
        // A bind verifies video locally. Do not display it, record it or send the previous
        // VTX's camera settings while the new identity is still provisional.
        if (m_link.isBinding())
        {
            return;
        }
        call_frame = m_link.callFrame();
        if (!m_pieces)
        {
            if (const std::optional<int> gain = m_gain.add(std::max(reception.levels[0], reception.levels[1])))
            {
                m_new_gain = gain;
            }
        }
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
        m_status.one_antenna += reception.one_antenna ? 1 : 0;
        for (const Block& block : reception.blocks)
        {
            constexpr float kSmoothing = 0.05f;
            const float quality = -block.error_db;
            if (reception.one_antenna)
            {
                m_one_antenna_db = m_one_antenna_db.value_or(quality) + kSmoothing * (quality - m_one_antenna_db.value_or(quality));
                m_one_ms += (m_one_ms == 0.0f ? 1.0f : kSmoothing) * (static_cast<float>(job.decoding_ms) - m_one_ms);
            }
            // The quality is that of both antennas, of pieces that were not chosen because they are bad.
            if (reception.one_antenna || reception.second_try)
            {
                m_without_quality++;
            }
            else
            {
                constexpr float kMostAtOnce = 0.4f;
                const float weight = std::min(kSmoothing * static_cast<float>(1 + std::exchange(m_without_quality, 0)), kMostAtOnce);
                m_status.quality_db += (m_status.quality_db == 0.0f ? 1.0f : weight) * (quality - m_status.quality_db);
                m_both_ms += (m_both_ms == 0.0f ? 1.0f : weight) * (static_cast<float>(job.decoding_ms) - m_both_ms);
            }
            m_status.bits_per_carrier = block.complete ? block.bits_per_carrier : m_status.bits_per_carrier;
        }
        const bool complete = std::any_of(reception.blocks.begin(), reception.blocks.end(), [](const Block& block) { return block.complete; });
        if (m_link.isReceiving())
        {
            m_status.failed += complete ? 0 : 1;
            m_worst_quality = std::min(m_worst_quality.value_or(m_status.quality_db), m_status.quality_db);
        }
        if (!m_link.isReceiving())
        {
            m_status.quality_db = 0.0f;
            m_one_ms = 0.0f;
            m_both_ms = 0.0f;
            m_one_antenna_db.reset();
            if (m_pieces && !m_rate_fixed)
            {
                m_rate.pause();
                askTheVtxFor(kVideoSteps[static_cast<size_t>(m_rate.step())]);
            }
        }
        else if (m_pieces && !m_rate_fixed)
        {
            m_totals.pieces = m_status.recordings;
            m_totals.decoded++;
            m_totals.complete += complete ? 1 : 0;
            // Of the pieces before this one, which is soon enough.
            m_totals.blocks_lost = m_status.blocks_lost;
            m_totals.decoding_ms = m_status.decoding_ms;
            m_totals.waiting = m_waiting_count;
            m_totals.one_antenna_db = m_one_antenna_db;
            m_totals.both_take = m_one_ms > 0.0f ? std::max(m_both_ms / m_one_ms, 1.0f) : 1.0f;
            const int before = m_rate.step();
            if (const std::optional<int> step = m_rate.add(m_totals, m_status.quality_db, m_thread_count))
            {
                (*step > before ? m_status.steps_up : m_status.steps_down)++;
                m_status.steps_for_backlog += *step < before && m_rate.fellBehind() ? 1 : 0;
                askTheVtxFor(kVideoSteps[static_cast<size_t>(*step)]);
            }
        }
    }
    if (call_frame != m_call_frame)
    {
        m_call_frame = call_frame;
        m_joiner.reset();
    }
    m_joiner.setRepeated(repeated);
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
    m_status.video_bytes = m_joiner.videoBytes();
    sendMessages(call_frame);
}

//===================================================================================
//===================================================================================
// The next message for the VTX when the one before is out. It hears the beacons worse than it is heard, so a setting is
// sent until the VTX confirms it, and again after each new connection. One that it does not know holds up the others only
// once.
void Receiver::sendMessages(int64_t call_frame)
{
    // Each of them is sent twice by the link.
    constexpr int kTries = 10;
    if (call_frame != m_told_call)
    {
        m_told_call = call_frame;
        // It may have been switched off, which ends the recording.
        m_status.recording.reset();
        m_status.storage.reset();
        // Also those that it confirmed before: a VTX V2 1S that was switched off has forgotten that the picture is turned.
        for (const auto& [setting, value] : m_vtx_settings)
        {
            if (!isAction(setting) || m_setting_tries.count(setting) != 0)
            {
                m_setting_tries[setting] = 0;
                m_status.settings_taken.erase(setting);
            }
        }
        m_status.settings_ignored.clear();
        // There may be new recordings by now, or it is another VTX.
        if (m_setting_tries.erase(kFormatStorageSetting) != 0)
        {
            m_status.settings_ignored.insert(kFormatStorageSetting);
        }
        m_size_answer.reset();
    }
    if (m_link.isSending() || !m_link.isReceiving())
    {
        return;
    }
    if (m_size_answer)
    {
        m_link.send(*m_size_answer);
        m_sending_setting.reset();
        m_size_answer.reset();
        return;
    }
    // All of them take 10 s. A picture that is upside down is the worst of it.
    const auto turn = [](const auto& entry) { return std::pair(entry.second, entry.first != kRotationSetting); };
    const auto next = std::min_element(m_setting_tries.begin(), m_setting_tries.end(), [&turn](const auto& a, const auto& b) { return turn(a) < turn(b); });
    if (next == m_setting_tries.end())
    {
        return;
    }
    auto& [setting, tries] = *next;
    if (tries == kTries)
    {
        for (const auto& [ignored, unused] : m_setting_tries)
        {
            m_status.settings_ignored.insert(ignored);
        }
        return;
    }
    tries++;
    // With another number the VTX would change the size of the picture once more, which stops the video each time, or begin
    // another recording.
    const uint16_t number = isAction(setting) ? m_action_numbers[setting] : ++m_setting_number;
    m_link.send(settingCommand(setting, m_vtx_settings[setting], number));
    m_sending_setting = setting;
}

//===================================================================================
//===================================================================================
// With m_link_mutex.
void Receiver::confirm(uint8_t setting)
{
    m_setting_tries.erase(setting);
    m_status.settings_taken.insert(setting);
    if (setting == kStartRecordingSetting || setting == kStopRecordingSetting)
    {
        // Its report comes a moment later.
        m_status.recording = setting == kStartRecordingSetting;
    }
    m_status.settings_ignored.erase(setting);
}

//===================================================================================
//===================================================================================
void Receiver::setVtx(const VtxSettings& settings)
{
    const std::lock_guard<std::mutex> lock(m_link_mutex);
    if (settings == m_vtx_settings)
    {
        return;
    }
    for (const auto& [setting, value] : m_vtx_settings)
    {
        if (settings.count(setting) == 0)
        {
            m_setting_tries.erase(setting);
            m_status.settings_taken.erase(setting);
            m_status.settings_ignored.erase(setting);
        }
    }
    for (const auto& [setting, value] : settings)
    {
        const auto before = m_vtx_settings.find(setting);
        if (before != m_vtx_settings.end() && before->second == value)
        {
            continue;
        }
        m_setting_tries[setting] = 0;
        m_status.settings_taken.erase(setting);
        m_status.settings_ignored.erase(setting);
        if (isAction(setting))
        {
            m_action_numbers[setting] = ++m_setting_number;
        }
    }
    m_vtx_settings = settings;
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
// While binding a reply can change it after beaconFor(). The beacon may go to either frequency then.
size_t Receiver::beaconShift() const
{
    const std::lock_guard<std::mutex> lock(m_link_mutex);
    return m_link.shift();
}

//===================================================================================
//===================================================================================
void Receiver::askFor(const VideoStep& step)
{
    const std::lock_guard<std::mutex> lock(m_link_mutex);
    askTheVtxFor(step);
    m_rate_fixed = true;
}

//===================================================================================
//===================================================================================
// With m_link_mutex.
void Receiver::askTheVtxFor(const VideoStep& step)
{
    m_link.askFor(step);
    m_status.step = step;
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
float Receiver::takeWorstQuality()
{
    const std::lock_guard<std::mutex> lock(m_link_mutex);
    return std::exchange(m_worst_quality, std::nullopt).value_or(0.0f);
}

//===================================================================================
//===================================================================================
bool Receiver::isBinding() const
{
    const std::lock_guard<std::mutex> lock(m_link_mutex);
    return m_link.isBinding();
}

//===================================================================================
//===================================================================================
Receiver::Status Receiver::status() const
{
    const std::lock_guard<std::mutex> lock(m_link_mutex);
    Status status = m_status;
    status.binding = m_link.bindingStage();
    status.binding_vtx = m_link.boundVtx();
    status.receiving = m_link.isReceiving();
    status.in_step = m_link.isInStep();
    status.calls = m_link.calls();
    status.shift = m_link.shift();
    status.offset = m_link.offset();
    return status;
}

//===================================================================================
//===================================================================================
size_t Receiver::takeMostWaiting()
{
    const std::lock_guard<std::mutex> lock(m_jobs_mutex);
    return std::exchange(m_most_waiting, 0);
}

//===================================================================================
//===================================================================================
BeaconPackets::BeaconPackets(double offset_hz, std::vector<uint8_t> header) : m_header(std::move(header))
{
    for (const double shift : kCallShiftsHz)
    {
        m_makers.emplace_back(offset_hz + shift);
    }
}

//===================================================================================
//===================================================================================
void BeaconPackets::prepare(const std::vector<BeaconMessage>& messages, size_t shift, int threads, const std::function<bool()>& wanted)
{
    std::atomic<size_t> next = {0};
    std::vector<std::thread> workers;
    for (int n = 0; n < threads; n++)
    {
        workers.emplace_back([&]
                             {
                                 for (size_t at = next++; at < messages.size() && wanted(); at = next++)
                                 {
                                     if (find(messages[at], shift) == nullptr)
                                     {
                                         const Packet packet = make(messages[at], shift);
                                         const std::lock_guard<std::mutex> lock(m_mutex);
                                         m_packets[shift].emplace(messages[at], packet);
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
BeaconPackets::Packet BeaconPackets::packet(const BeaconMessage& message, size_t shift, bool keep)
{
    if (Packet found = find(message, shift); found != nullptr)
    {
        return found;
    }
    Packet made = make(message, shift);
    if (keep)
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_packets[shift].emplace(message, made);
    }
    return made;
}

//===================================================================================
//===================================================================================
BeaconPackets::Packet BeaconPackets::find(const BeaconMessage& message, size_t shift) const
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    const auto found = m_packets[shift].find(message);
    return found != m_packets[shift].end() ? found->second : nullptr;
}

//===================================================================================
//===================================================================================
BeaconPackets::Packet BeaconPackets::make(const BeaconMessage& message, size_t shift) const
{
    std::vector<uint8_t> packet = m_header;
    const std::vector<uint8_t> content = m_makers[shift].make(message);
    packet.insert(packet.end(), content.begin(), content.end());
    return std::make_shared<const std::vector<uint8_t>>(std::move(packet));
}

//===================================================================================
//===================================================================================
BeaconQueue::BeaconQueue(size_t frames, std::function<Packet(int64_t frame)> make, std::function<void()> on_start)
    : m_frames(frames),
      m_make(std::move(make)),
      m_on_start(std::move(on_start)),
      m_thread([this] { work(); })
{
}

//===================================================================================
//===================================================================================
BeaconQueue::~BeaconQueue()
{
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_ended = true;
    }
    m_changed.notify_one();
    m_thread.join();
}

//===================================================================================
//===================================================================================
std::optional<BeaconQueue::Packet> BeaconQueue::at(int64_t frame)
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    if (frame > m_wanted)
    {
        m_wanted = frame;
        while (!m_ready.empty() && m_ready.front().first < frame)
        {
            m_ready.pop_front();
        }
        m_changed.notify_one();
    }
    return !m_ready.empty() && m_ready.front().first == frame ? std::optional(m_ready.front().second) : std::nullopt;
}

//===================================================================================
//===================================================================================
void BeaconQueue::setFrames(size_t frames)
{
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_frames = frames;
    }
    m_changed.notify_one();
}

//===================================================================================
//===================================================================================
// Goes on with the frame that is wanted when it fell behind.
void BeaconQueue::work()
{
    m_on_start();
    int64_t next = 0;
    std::unique_lock<std::mutex> lock(m_mutex);
    while (true)
    {
        m_changed.wait(lock, [&] { return m_ended || next < m_wanted + static_cast<int64_t>(m_frames); });
        if (m_ended)
        {
            return;
        }
        const int64_t frame = std::max(next, m_wanted);
        next = frame + 1;
        lock.unlock();
        Packet packet = m_make(frame);
        lock.lock();
        if (frame >= m_wanted)
        {
            m_ready.emplace_back(frame, std::move(packet));
        }
    }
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
