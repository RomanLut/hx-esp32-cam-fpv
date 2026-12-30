#include "gs_linux_radio_slots.h"

#include <algorithm>
#include <fstream>
#include <utility>

#include <sys/stat.h>

namespace
{

//===================================================================================
//===================================================================================
// Reports whether one of the radios sits in the port.
bool hasPort(const std::vector<UsbRadioAddress>& radios, const std::string& port)
{
    return std::any_of(radios.begin(), radios.end(), [&port](const UsbRadioAddress& radio)
    {
        return radio.port == port;
    });
}

} // namespace

//===================================================================================
//===================================================================================
// Reads the files of a device when it was not there before.
std::optional<UsbDevices::Device> UsbDevices::at(const std::string& port)
{
    const std::string directory = m_root + "/" + port;
    std::lock_guard<std::mutex> lock(m_mutex);
    struct stat now = {};
    if (stat(directory.c_str(), &now) != 0)
    {
        m_known.erase(port);
        return std::nullopt;
    }
    const auto known = m_known.find(port);
    if (known != m_known.end() && known->second.directory == now.st_ino)
    {
        return known->second.device;
    }
    Device device;
    if (!(std::ifstream(directory + "/idVendor") >> std::hex >> device.vendor) ||
        !(std::ifstream(directory + "/idProduct") >> std::hex >> device.product) ||
        !(std::ifstream(directory + "/busnum") >> device.bus) || !(std::ifstream(directory + "/devnum") >> device.address))
    {
        // The directory comes before its files, so the next time may find them.
        m_known.erase(port);
        return std::nullopt;
    }
    // Another device may have come while the files were read: then they are not kept.
    struct stat after = {};
    if (stat(directory.c_str(), &after) != 0 || after.st_ino != now.st_ino)
    {
        m_known.erase(port);
        return std::nullopt;
    }
    m_known[port] = {now.st_ino, device};
    return device;
}

//===================================================================================
//===================================================================================
// Splits a sysfs USB port name such as "5-1.10" into numbers so "5-1.2" sorts before
// "5-1.10" and adapter numbers follow the physical port order.
std::vector<int> portSortKey(const std::string& port)
{
    std::vector<int> key;
    int value = 0;
    for (char c : port)
    {
        if (c >= '0' && c <= '9')
        {
            value = value * 10 + (c - '0');
        }
        else
        {
            key.push_back(value);
            value = 0;
        }
    }
    key.push_back(value);
    return key;
}

//===================================================================================
//===================================================================================
// Sets the ports of the session's first radios.
void LinuxRadioSlots::select(std::vector<std::string> ports, bool take_new_ports)
{
    m_ports = std::move(ports);
    m_take_new_ports = take_new_ports;
}

//===================================================================================
//===================================================================================
// Gives settled radios in other ports the empty slots, in the order of present. A slot is
// empty only when its radio was missing in two calls: a radio that just enumerates again
// (Devourer or a kernel driver reset it) must not lose its slot to a third one.
bool LinuxRadioSlots::update(const std::vector<UsbRadioAddress>& present)
{
    m_settled.clear();
    for (const UsbRadioAddress& radio : present)
    {
        if (std::find(m_previous.begin(), m_previous.end(), radio) != m_previous.end())
        {
            m_settled.push_back(radio);
        }
    }

    bool changed = false;
    if (m_take_new_ports)
    {
        for (const UsbRadioAddress& radio : m_settled)
        {
            if (slotOf(radio.port) != 0)
            {
                continue;
            }
            const auto empty = std::find_if(m_ports.begin(), m_ports.end(), [&](const std::string& port)
            {
                return !hasPort(present, port) && !hasPort(m_previous, port);
            });
            if (empty != m_ports.end())
            {
                *empty = radio.port;
                changed = true;
            }
            else if (m_ports.size() < kCount)
            {
                const auto next = std::find_if(m_ports.begin(), m_ports.end(), [&](const std::string& port)
                {
                    return portSortKey(radio.port) < portSortKey(port);
                });
                m_ports.insert(next, radio.port);
                changed = true;
            }
        }
    }
    m_previous = present;
    return changed;
}

//===================================================================================
//===================================================================================
// Reports whether the radio was on the bus under this address in the last two updates.
bool LinuxRadioSlots::isSettled(const UsbRadioAddress& radio) const
{
    return std::find(m_settled.begin(), m_settled.end(), radio) != m_settled.end();
}

//===================================================================================
//===================================================================================
// Finds the slot of a port.
size_t LinuxRadioSlots::slotOf(const std::string& port) const
{
    const auto it = std::find(m_ports.begin(), m_ports.end(), port);
    return it != m_ports.end() ? static_cast<size_t>(it - m_ports.begin()) + 1 : 0;
}
