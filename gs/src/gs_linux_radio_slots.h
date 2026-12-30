#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

//===================================================================================
//===================================================================================
// One USB radio on the bus: the socket it sits in and the address it got when it was
// enumerated. A radio that was pulled out and put back has the same port, but a new address.
struct UsbRadioAddress
{
    std::string port;
    unsigned address = 0;

    bool operator==(const UsbRadioAddress& other) const
    {
        return port == other.port && address == other.address;
    }
};

//===================================================================================
//===================================================================================
// What USB devices are, from the directories that the kernel makes for them, one for each port.
//
// The radios are looked for twice a second, and that asks for the same few devices again and again. Opening their files
// each time took 6 % of a core of the Radxa. What is in them stays the same for as long as the device is there, and one that
// is plugged in again, or enumerated again, gets a new directory with a number (inode) of its own. So the files are read
// once per directory. Network interfaces and drivers come and go in the same directory: those are not kept here.
class UsbDevices
{
public:
    struct Device
    {
        uint32_t vendor = 0;
        uint32_t product = 0;
        unsigned bus = 0;
        unsigned address = 0;
    };

    // Root: /sys/bus/usb/devices, another folder in the tests.
    explicit UsbDevices(std::string root) : m_root(std::move(root)) {}

    // Nothing when no device is in the port, or its files are not there yet.
    std::optional<Device> at(const std::string& port);

private:
    struct Known
    {
        uint64_t directory = 0;
        Device device;
    };
    const std::string m_root;
    std::mutex m_mutex;
    std::map<std::string, Known> m_known;
};

// Order of the ports, and so of the adapter numbers: "5-1.2" comes before "5-1.10".
std::vector<int> portSortKey(const std::string& port);

//===================================================================================
//===================================================================================
// Which USB ports the ground station takes its radios from. Slot N is "RTL USB Adapter N"
// in the menu. A slot belongs to a port, so a radio keeps its number while the other one is
// unplugged, and gets it back when it returns to its socket.
// Until both slots are taken, their radios are in the order of the ports, whichever was found first:
// the numbers are the same after every start.
//
// update() is called regularly with the radios on the bus. A radio counts as settled when the
// previous call saw it too: sysfs shows a device before its interfaces are there and before
// udev has heard of it.
class LinuxRadioSlots
{
public:
    static constexpr size_t kCount = 2;

    // take_new_ports: radios in other ports may fill empty slots. False when the user named
    // the radios on the command line.
    void select(std::vector<std::string> ports, bool take_new_ports);
    // Returns true when a port was added to the slots or replaced in them.
    bool update(const std::vector<UsbRadioAddress>& present);
    bool isSettled(const UsbRadioAddress& radio) const;
    // Slot of a port, 1 for the first one; 0 for a port without one.
    size_t slotOf(const std::string& port) const;
    const std::vector<std::string>& ports() const
    {
        return m_ports;
    }

private:
    std::vector<std::string> m_ports;
    std::vector<UsbRadioAddress> m_previous;
    std::vector<UsbRadioAddress> m_settled;
    bool m_take_new_ports = false;
};
