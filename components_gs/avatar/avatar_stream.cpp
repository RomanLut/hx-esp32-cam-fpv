#include "avatar_stream.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <utility>

namespace gs::avatar
{

namespace
{

// Frame of a message, in both directions: these three bytes, two of length, one with the sum of those five, the
// message, two with its sum. Numbers have their low byte first here.
constexpr uint8_t kFrameStart[] = {0xff, 0x5a, 0x0f};
constexpr size_t kFrameHeader = 6;
constexpr size_t kFrameSum = 2;

// Settings of the camera are in a second frame within the message: 0x20, this kind of message, ff 5a 00, the setting,
// two bytes with the number of the message, four of length, one with the sum of those ten, two with the sum of the
// value, the value. The answer of the VTX is the same.
constexpr uint8_t kCameraMessage = 0x1c;
// Those of the VTX itself have another kind of message, always the same setting, and the number 0. Their value begins with a
// byte that says what it is, and the answer has a 0 after that.
constexpr uint8_t kSystemMessage = 0x0d;
constexpr uint8_t kSystemMessageSetting = 4;
// A report of the VTX is built the same, always with setting 0. The first byte says what it is about. 1 is its memory: a state
// and how much it can still record, in tenths of a GB, two bytes. Firmware 36.42.4 and later adds two bytes that are 0 with
// most VTX: they are not the upper half of that number. 2 is the list of all settings, 3 is about frequency hopping.
constexpr uint8_t kReportMessage = 0x2f;
constexpr uint8_t kMemoryReport = 1;
constexpr uint8_t kLeastMemoryReportSize = 4;
constexpr uint8_t kStorageRecording = 1;
constexpr uint8_t kStorageMissing = 2;
constexpr size_t kSettingAt = 5;
constexpr size_t kValueSizeAt = 8;
constexpr size_t kValueAt = 15;

//===================================================================================
//===================================================================================
unsigned sumOf(const uint8_t* data, size_t size)
{
    return std::accumulate(data, data + size, 0u);
}

//===================================================================================
//===================================================================================
uint32_t low32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0] | p[1] << 8 | p[2] << 16) | static_cast<uint32_t>(p[3]) << 24;
}

//===================================================================================
//===================================================================================
uint32_t high32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1] << 16 | p[2] << 8 | p[3]);
}

//===================================================================================
//===================================================================================
void appendSum(std::vector<uint8_t>& to, unsigned sum)
{
    to.push_back(static_cast<uint8_t>(sum));
    to.push_back(static_cast<uint8_t>(sum >> 8));
}

//===================================================================================
//===================================================================================
// Puts a message for the VTX into its frame.
std::vector<uint8_t> frameWith(const std::vector<uint8_t>& content)
{
    std::vector<uint8_t> frame(std::begin(kFrameStart), std::end(kFrameStart));
    frame.push_back(static_cast<uint8_t>(content.size()));
    frame.push_back(static_cast<uint8_t>(content.size() >> 8));
    frame.push_back(static_cast<uint8_t>(sumOf(frame.data(), frame.size())));
    frame.insert(frame.end(), content.begin(), content.end());
    appendSum(frame, sumOf(content.data(), content.size()));
    return frame;
}

} // namespace

//===================================================================================
//===================================================================================
// A block that is still missing is given up when one arrives that was sent so long after it that no repetition can come.
void StreamJoiner::add(const Block& block)
{
    // The repeated ones are behind by this many at most.
    const int64_t depth = m_repeated ? 12 : 1;
    const int64_t number =
        m_newest < 0 ? block.number : m_newest + static_cast<int8_t>(static_cast<uint8_t>(block.number - (m_newest & 255)));
    if (m_next < 0)
    {
        m_next = number;
    }
    if (number < m_next || m_waiting.contains(number))
    {
        return;
    }
    m_newest = std::max(m_newest, number);
    m_waiting.emplace(number, Waiting{block.video, block.messages});
    while (!m_waiting.empty())
    {
        const auto first = m_waiting.begin();
        if (first->first != m_next)
        {
            if (m_newest - m_next < depth)
            {
                break;
            }
            // What was cut there is of no use, and the next NAL unit starts at the next start code.
            m_lost += static_cast<uint64_t>(first->first - m_next);
            m_next = first->first;
            m_stream.clear();
            m_searched = 0;
            m_end_told = false;
            if (on_lost)
            {
                on_lost();
            }
        }
        const Waiting content = std::move(first->second);
        m_waiting.erase(first);
        m_next++;
        m_received++;
        m_video_bytes += content.video.size();
        if (on_messages && !content.messages.empty())
        {
            on_messages(content.messages);
        }
        join(content.video);
    }
}

//===================================================================================
//===================================================================================
void StreamJoiner::reset()
{
    m_waiting.clear();
    m_next = -1;
    m_newest = -1;
    m_stream.clear();
    m_searched = 0;
    m_end_told = false;
}

//===================================================================================
//===================================================================================
// With the start code of a unit in m_stream, whose type may not be there yet.
void StreamJoiner::lookForPictureEnd(size_t begin)
{
    constexpr size_t kCode = 3;
    constexpr int kSuffixSei = 40;
    if (m_end_told || begin + kCode >= m_stream.size() || ((m_stream[begin + kCode] >> 1) & 63) != kSuffixSei)
    {
        return;
    }
    m_end_told = true;
    if (on_picture_end)
    {
        on_picture_end();
    }
}

//===================================================================================
//===================================================================================
// m_stream begins with the start code of the unit that is being collected, or it is not known yet where one starts.
void StreamJoiner::join(const std::vector<uint8_t>& video)
{
    constexpr size_t kCode = 3;
    m_stream.insert(m_stream.end(), video.begin(), video.end());
    const auto isCode = [this](size_t at)
    {
        return m_stream[at] == 0 && m_stream[at + 1] == 0 && m_stream[at + 2] == 1;
    };
    size_t begin = 0;
    bool started = m_stream.size() >= kCode && isCode(0);
    for (size_t at = started ? std::max(m_searched, kCode) : 0; at + kCode <= m_stream.size(); at++)
    {
        if (!isCode(at))
        {
            continue;
        }
        size_t end = at;
        while (end > begin && m_stream[end - 1] == 0)
        {
            end--;
        }
        if (started)
        {
            lookForPictureEnd(begin);
        }
        if (started && end > begin + kCode && on_nal)
        {
            on_nal(&m_stream[begin + kCode], end - begin - kCode);
        }
        started = true;
        begin = at;
        m_end_told = false;
        at += kCode - 1;
    }
    if (started)
    {
        lookForPictureEnd(begin);
    }
    else
    {
        begin = m_stream.size() - std::min<size_t>(m_stream.size(), kCode - 1);
    }
    m_stream.erase(m_stream.begin(), m_stream.begin() + static_cast<ptrdiff_t>(begin));
    // The last bytes may be the beginning of a start code.
    m_searched = m_stream.size() - std::min<size_t>(m_stream.size(), kCode - 1);
}

//===================================================================================
//===================================================================================
// A block's messages start with two lengths.
void MessageReader::read(const std::vector<uint8_t>& messages, size_t at)
{
    if (on_empty && std::all_of(messages.begin(), messages.end(), [](uint8_t byte) { return byte == 0; }))
    {
        on_empty();
        return;
    }
    while (at + kFrameHeader + kFrameSum <= messages.size())
    {
        const uint8_t* frame = &messages[at];
        const size_t size = static_cast<size_t>(frame[3] | frame[4] << 8);
        const size_t whole = kFrameHeader + size + kFrameSum;
        if (!std::equal(std::begin(kFrameStart), std::end(kFrameStart), frame) || (sumOf(frame, 5) & 0xff) != frame[5] ||
            at + whole > messages.size())
        {
            at++;
            continue;
        }
        const uint8_t* content = frame + kFrameHeader;
        if ((sumOf(content, size) & 0xffff) == static_cast<unsigned>(content[size] | content[size + 1] << 8))
        {
            readOne(content, size);
        }
        else if (on_empty)
        {
            on_empty();
        }
        at += whole;
    }
}

//===================================================================================
//===================================================================================
void MessageReader::readOne(const uint8_t* data, size_t size)
{
    constexpr size_t kStatusAt = 15;
    // Some VTX send much more after these values, others almost nothing.
    constexpr size_t kLeastStatus = 7;
    if (size > 2 && data[0] == 0x20 && data[1] == 0x42)
    {
        if (on_flight_controller)
        {
            on_flight_controller(data + 2, size - 2);
        }
        return;
    }
    if (size >= kStatusAt + kLeastStatus && data[0] == 0x20 && data[1] == 0x0e && data[kStatusAt] == 0xfe)
    {
        const uint8_t* values = data + kStatusAt;
        const auto valueAt = [values](size_t at)
        {
            return static_cast<float>(values[at] << 8 | values[at + 1]);
        };
        VtxStatus status;
        status.volts = valueAt(1) * 18.162f / 1023.0f;
        status.celsius = (4825.0f * valueAt(3) - 777000.0f) / 1e4f;
        status.snr_db = valueAt(5) > 0.0f ? 10.0f * std::log10(valueAt(5) / 64.0f) : 0.0f;
        if (on_status)
        {
            on_status(status);
        }
        return;
    }
    if (size > kValueAt && data[0] == 0x20 && data[1] == kCameraMessage && size >= kValueAt + data[kValueSizeAt])
    {
        if (on_setting)
        {
            on_setting(data[kSettingAt], {data + kValueAt, data + kValueAt + data[kValueSizeAt]});
        }
        return;
    }
    if (size > kValueAt && data[0] == 0x20 && data[1] == kReportMessage && data[kSettingAt] == 0 && data[kValueSizeAt] >= kLeastMemoryReportSize &&
        size >= kValueAt + data[kValueSizeAt] && data[kValueAt] == kMemoryReport)
    {
        const uint8_t* values = data + kValueAt;
        VtxStorage storage;
        storage.recording = values[1] == kStorageRecording;
        storage.missing = values[1] == kStorageMissing;
        storage.free_tenths = static_cast<uint32_t>(values[2] | values[3] << 8);
        if (on_storage)
        {
            on_storage(storage);
        }
        return;
    }
    if (size >= kValueAt + 2 && data[0] == 0x20 && data[1] == kSystemMessage && data[kSettingAt] == kSystemMessageSetting &&
        ((data[kValueAt] | kSystemSetting) == kPowerSetting || (data[kValueAt] | kSystemSetting) == kFullPowerAtOnceSetting))
    {
        if (on_setting)
        {
            on_setting(data[kValueAt] | kSystemSetting, {});
        }
        return;
    }
    if (size == 29 && data[0] == 0x01)
    {
        if (on_identity)
        {
            on_identity(high32(data + 3), high32(data + 7));
        }
        return;
    }
    if (size >= 40 && size <= 80 && data[0] == 0x04)
    {
        const uint32_t width = low32(data + 9);
        const uint32_t height = low32(data + 13);
        const uint32_t rate = low32(data + 17);
        constexpr uint32_t kLeast = 16;
        constexpr uint32_t kMost = 8192;
        if (width < kLeast || width > kMost || height < kLeast || height > kMost || !on_picture_size)
        {
            return;
        }
        // The answer has the number of the message, its last four bytes.
        std::vector<uint8_t> answer = {0x08};
        answer.insert(answer.end(), data + size - 4, data + size);
        on_picture_size({static_cast<int>(width), static_cast<int>(height), static_cast<int>(rate)}, frameWith(answer));
    }
}

//===================================================================================
//===================================================================================
std::vector<uint8_t> settingValue(int value)
{
    const uint32_t bits = static_cast<uint32_t>(value);
    return {static_cast<uint8_t>(bits), static_cast<uint8_t>(bits >> 8), static_cast<uint8_t>(bits >> 16), static_cast<uint8_t>(bits >> 24)};
}

//===================================================================================
//===================================================================================
// Of the picture that is sent, the first of two: the other is the VTX's own recording.
std::vector<uint8_t> settingValue(const PictureSize& size)
{
    return {0, static_cast<uint8_t>(size.width), static_cast<uint8_t>(size.width >> 8), static_cast<uint8_t>(size.height),
            static_cast<uint8_t>(size.height >> 8), static_cast<uint8_t>(size.rate)};
}

//===================================================================================
//===================================================================================
std::vector<uint8_t> settingCommand(uint8_t setting, const std::vector<uint8_t>& value, uint16_t number)
{
    std::vector<uint8_t> sent = value;
    const bool system = (setting & kSystemSetting) != 0;
    if (system)
    {
        // The power has one more byte: 0 for a fixed one.
        sent = {static_cast<uint8_t>(setting & ~kSystemSetting), value.empty() ? uint8_t{0} : value[0]};
        if (setting == kPowerSetting)
        {
            sent.push_back(0);
        }
        setting = kSystemMessageSetting;
        number = 0;
    }
    std::vector<uint8_t> inner = {0xff, 0x5a, 0x00, setting, static_cast<uint8_t>(number), static_cast<uint8_t>(number >> 8),
                                  static_cast<uint8_t>(sent.size()), 0, 0, 0};
    inner.push_back(static_cast<uint8_t>(sumOf(inner.data(), inner.size())));
    appendSum(inner, sumOf(sent.data(), sent.size()));
    inner.insert(inner.end(), sent.begin(), sent.end());
    std::vector<uint8_t> content = {0x20, system ? kSystemMessage : kCameraMessage};
    content.insert(content.end(), inner.begin(), inner.end());
    return frameWith(content);
}

//===================================================================================
//===================================================================================
// Each piece has its length, times four, in front.
std::vector<std::vector<uint8_t>> commandPieces(const std::vector<uint8_t>& message)
{
    constexpr size_t kPiece = 10;
    std::vector<std::vector<uint8_t>> pieces;
    for (size_t at = 0; at < message.size(); at += kPiece)
    {
        const size_t size = std::min(kPiece, message.size() - at);
        std::vector<uint8_t> piece = {static_cast<uint8_t>(size << 2)};
        piece.insert(piece.end(), message.begin() + static_cast<ptrdiff_t>(at), message.begin() + static_cast<ptrdiff_t>(at + size));
        pieces.push_back(std::move(piece));
    }
    return pieces;
}

//===================================================================================
//===================================================================================
uint32_t PictureClock::next(double arrival)
{
    constexpr double kUsualInterval = 1.0 / 60.0;
    constexpr double kShortest = 1.0 / 200.0;
    constexpr double kLongest = 1.0 / 20.0;
    // Farther off, there was a pause or the rate is another one now.
    constexpr double kMostError = 0.2;
    constexpr double kPull = 1.0 / 32.0;
    constexpr double kLearn = 1.0 / 4096.0;
    const double error = arrival - (m_time + m_interval);
    if (!m_started || std::abs(error) > kMostError)
    {
        // Later than the picture before in any case.
        m_time = m_started ? std::max(arrival, m_time + kShortest) : arrival;
        m_interval = kUsualInterval;
        m_started = true;
    }
    else
    {
        m_interval = std::clamp(m_interval + kLearn * error, kShortest, kLongest);
        m_time += std::max(kShortest, m_interval + kPull * error);
    }
    constexpr double kRate = 90000.0;
    return static_cast<uint32_t>(static_cast<uint64_t>(std::llround(m_time * kRate)));
}

} // namespace gs::avatar
