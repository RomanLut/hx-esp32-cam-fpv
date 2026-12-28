#include "recorder.h"

#include <optional>
#include <string>
#include <utility>

#include <libusb.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

#include "UsbOpen.h"
#include "WiFiDriver.h"

//===================================================================================
//===================================================================================
RealtekIqStream::Pieces makePieces()
{
    return {{kFrame, kFrame, kFrame, kFrame + 1}, gs::avatar::kPieceEvents, 1000000000, 1000, kFrame};
}

//===================================================================================
//===================================================================================
// The beacon starts 35 us after the opening and takes 0.98 ms, also when the gate closes meanwhile.
RealtekIqStream::Pieces makeSendingPieces()
{
    RealtekIqStream::Pieces pieces = makePieces();
    pieces.intervals = {kFrame, kFrame, kFrame, kFrame};
    pieces.gate_first = static_cast<uint32_t>(gs::avatar::piecePlan().first_beacon);
    return pieces;
}

//===================================================================================
//===================================================================================
SelectedChannel selected(const gs::avatar::Channel& channel)
{
    SelectedChannel selected = {};
    selected.Channel = static_cast<uint8_t>(channel.wifiChannel());
    // The second channel of 20 MHz is above the first.
    selected.ChannelOffset = 1;
    selected.ChannelWidth = CHANNEL_WIDTH_40;
    return selected;
}

//===================================================================================
//===================================================================================
// For the program `pieces`.
void savePieces(const std::string& file, const std::vector<Piece>& pieces)
{
    FILE* out = fopen(file.c_str(), "wb");
    if (out == nullptr || fwrite(pieces.data(), sizeof(Piece), pieces.size(), out) != pieces.size() || fclose(out) != 0)
    {
        throw std::runtime_error("cannot write " + file);
    }
}

//===================================================================================
//===================================================================================
void run(RealtekIqStream& stream, const RealtekIqStream::Pieces& pieces, const std::function<bool(const RealtekIqStream::ScheduleReport&, const uint64_t*)>& take)
{
    stream.startPieces(pieces);
    auto changed = Clock::now();
    for (uint32_t seen = 0;;)
    {
        stream.waitForMore(seen);
        stream.check();
        if (stream.banks() != seen)
        {
            changed = Clock::now();
        }
        else if (secondsSince(changed) > 2)
        {
            throw std::runtime_error("the recordings stopped");
        }
        for (; seen < stream.banks(); seen++)
        {
            if (!take(stream.scheduleReport(seen), reinterpret_cast<const uint64_t*>(stream.bank(seen))))
            {
                stream.stop();
                return;
            }
        }
    }
}

//===================================================================================
//===================================================================================
// Lets a thread run before the others. Real-time priority outside of Windows, which needs root.
void putFirst(std::thread& thread)
{
#ifdef _WIN32
    SetThreadPriority(thread.native_handle(), THREAD_PRIORITY_HIGHEST);
#else
    sched_param priority = {};
    priority.sched_priority = 2;
    if (pthread_setschedparam(thread.native_handle(), SCHED_FIFO, &priority) != 0)
    {
        printf("no real-time priority\n");
    }
#endif
}

//===================================================================================
//===================================================================================
Adapter::Adapter(SelectedChannel channel)
{
    libusb_init(&m_context);
    for (const auto& id : {std::pair<int, int>{0x2357, 0x0138}, {0x2357, 0x012d}, {0x2357, 0x0115}, {0x0bda, 0xb812}, {0x0bda, 0xb82c}, {0x0bda, 0xa81a}})
    {
        m_handle = m_handle != nullptr ? m_handle : libusb_open_device_with_vid_pid(m_context, static_cast<uint16_t>(id.first), static_cast<uint16_t>(id.second));
    }
    try
    {
        if (m_handle == nullptr)
        {
            throw std::runtime_error("no RTL8812BU, RTL8822BU or RTL8812EU adapter, or another program uses it");
        }
        auto log = std::make_shared<Logger>();
        log->set_level(Logger::Level::Warn);
        // As in AndroidAvatarTransport::deviceConfig().
        devourer::DeviceConfig config;
        config.tuning.skip_dig = true;
        config.tuning.thermal_track = false;
        config.tuning.j3_runtime_thread = false;
        config.tuning.skip_spur_elimination = true;
        config.tuning.wide_tx_igi_floor = 0;
        std::shared_ptr<devourer::UsbDeviceLock> lock;
        const int interface_number = devourer::find_wifi_interface(m_handle);
        if (devourer::claim_interface_then_reset(m_handle, interface_number, log, false, lock, config.usb.lock_dir, m_context) != 0)
        {
            throw std::runtime_error("the adapter is used by another program");
        }
        m_interface = interface_number;
        m_lock = lock;
        WiFiDriver driver(log);
        m_radio = driver.CreateRadio(m_handle, m_context, lock, config);
        if (!m_radio)
        {
            throw std::runtime_error("the adapter does not answer");
        }
        const std::optional<RealtekIqChip> chip = realtekIqChipNamed(m_radio->GetAdapterCaps().chip_name);
        if (!chip)
        {
            throw std::runtime_error("the adapter has another chip");
        }
        m_format = *chip == RealtekIqChip::Rtl8822E ? gs::avatar::PieceFormat::OneAntenna : gs::avatar::PieceFormat::BothAntennas;
        m_radio->InitWrite(channel);
        m_radio->SetTxPower(0);
        m_events = std::thread([this]
        {
            while (!m_stopping)
            {
                timeval timeout = {0, 50000};
                libusb_handle_events_timeout_completed(m_context, &timeout, nullptr);
            }
        });
        putFirst(m_events);
        m_stream = std::make_unique<RealtekIqStream>(m_context, m_handle, *chip, 256);
    }
    catch (...)
    {
        release();
        throw;
    }
}

//===================================================================================
//===================================================================================
Adapter::~Adapter()
{
    release();
}

//===================================================================================
//===================================================================================
void Adapter::release()
{
    m_stream.reset();
    m_stopping = true;
    if (m_events.joinable())
    {
        m_events.join();
    }
    if (m_radio)
    {
        m_radio->Stop();
        m_radio.reset();
    }
    if (m_interface >= 0)
    {
        libusb_release_interface(m_handle, m_interface);
    }
    if (m_handle != nullptr)
    {
        libusb_close(m_handle);
    }
    libusb_exit(m_context);
}
