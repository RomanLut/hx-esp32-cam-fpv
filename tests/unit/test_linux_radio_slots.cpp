// The USB ports the Linux GS takes its radios from, while cards are plugged in and out.

#include "test_framework.h"

#include "gs_linux_radio_slots.h"

#include <filesystem>
#include <fstream>

#include <unistd.h>

namespace
{
using Ports = std::vector<std::string>;
namespace fs = std::filesystem;

//===================================================================================
//===================================================================================
// A folder with the files that the kernel has for USB devices.
class UsbFolder
{
public:
    UsbFolder() : m_path(fs::temp_directory_path() / ("gs_usb_devices_" + std::to_string(getpid())))
    {
        fs::remove_all(m_path);
        fs::create_directories(m_path);
    }

    ~UsbFolder() { fs::remove_all(m_path); }

    std::string path() const { return m_path.string(); }

    void write(const std::string& port, const std::string& file, const std::string& text)
    {
        fs::create_directories(m_path / port);
        std::ofstream(m_path / port / file) << text << "\n";
    }

    void plugIn(const std::string& port, const std::string& vendor, const std::string& product, int address)
    {
        write(port, "idVendor", vendor);
        write(port, "idProduct", product);
        write(port, "busnum", "7");
        write(port, "devnum", std::to_string(address));
    }

    // The folder stays elsewhere, or a new one could get its number. The kernel does not give a number again for long.
    void pullOut(const std::string& port) { fs::rename(m_path / port, m_path / ("gone" + std::to_string(m_gone++))); }

private:
    fs::path m_path;
    int m_gone = 0;
};
}

//===================================================================================
//===================================================================================
// Started without a card: the first ones that come are used, once two checks saw them.
TEST(LinuxRadioSlots, StartsEmptyAndTakesCardsThatCome)
{
    LinuxRadioSlots slots;
    slots.select({}, true);
    CHECK(!slots.update({}));
    CHECK(!slots.update({{"1-1.3", 5}}));
    CHECK(!slots.isSettled({"1-1.3", 5}));
    CHECK(slots.update({{"1-1.3", 5}}));
    CHECK(slots.isSettled({"1-1.3", 5}));
    CHECK(slots.ports() == Ports({"1-1.3"}));

    slots.update({{"1-1.2", 6}, {"1-1.3", 5}});
    CHECK(slots.update({{"1-1.2", 6}, {"1-1.3", 5}}));
    // In the order of the ports, as after a start with both.
    CHECK(slots.ports() == Ports({"1-1.2", "1-1.3"}));
    CHECK_EQ(slots.slotOf("1-1.2"), 1u);
    CHECK_EQ(slots.slotOf("1-1.4"), 0u);
    // Two are enough.
    slots.update({{"1-1.2", 6}, {"1-1.3", 5}, {"1-1.4", 7}});
    CHECK(!slots.update({{"1-1.2", 6}, {"1-1.3", 5}, {"1-1.4", 7}}));
    CHECK_EQ(slots.ports().size(), 2u);
}

//===================================================================================
//===================================================================================
// Another card in the same socket has the same port, but must settle under its new address.
TEST(LinuxRadioSlots, SwapInTheSamePort)
{
    LinuxRadioSlots slots;
    slots.select({"1-1.3"}, true);
    slots.update({{"1-1.3", 4}});
    slots.update({{"1-1.3", 4}});
    CHECK(slots.isSettled({"1-1.3", 4}));
    CHECK(!slots.update({}));
    CHECK(!slots.isSettled({"1-1.3", 4}));
    CHECK(!slots.update({{"1-1.3", 9}}));
    CHECK(!slots.isSettled({"1-1.3", 9}));
    CHECK(!slots.update({{"1-1.3", 9}}));
    CHECK(slots.isSettled({"1-1.3", 9}));
    CHECK(slots.ports() == Ports({"1-1.3"}));
}

//===================================================================================
//===================================================================================
// A card that moves to another port gets its number back, and the other card keeps its own.
TEST(LinuxRadioSlots, CardInAnotherPortFillsTheEmptySlot)
{
    LinuxRadioSlots slots;
    slots.select({"1-1.1", "1-1.2"}, true);
    slots.update({{"1-1.1", 4}, {"1-1.2", 5}});
    slots.update({{"1-1.2", 5}});
    slots.update({{"1-1.2", 5}});
    CHECK(slots.ports() == Ports({"1-1.1", "1-1.2"}));
    slots.update({{"1-1.2", 5}, {"1-1.4", 6}});
    CHECK(slots.update({{"1-1.2", 5}, {"1-1.4", 6}}));
    CHECK(slots.ports() == Ports({"1-1.4", "1-1.2"}));
}

//===================================================================================
//===================================================================================
// A card that enumerates again is away for a moment. A third card must not take its slot then.
TEST(LinuxRadioSlots, ShortAbsenceKeepsTheSlot)
{
    LinuxRadioSlots slots;
    slots.select({"1-1.1", "1-1.2"}, true);
    slots.update({{"1-1.1", 4}, {"1-1.2", 5}, {"1-1.3", 6}});
    slots.update({{"1-1.1", 4}, {"1-1.2", 5}, {"1-1.3", 6}});
    CHECK(!slots.update({{"1-1.2", 5}, {"1-1.3", 6}}));
    CHECK(!slots.update({{"1-1.1", 7}, {"1-1.2", 5}, {"1-1.3", 6}}));
    CHECK(slots.ports() == Ports({"1-1.1", "1-1.2"}));
    // Really gone: the third one replaces it.
    slots.update({{"1-1.2", 5}, {"1-1.3", 6}});
    CHECK(slots.update({{"1-1.2", 5}, {"1-1.3", 6}}));
    CHECK(slots.ports() == Ports({"1-1.3", "1-1.2"}));
}

//===================================================================================
//===================================================================================
// With radios named on the command line, only their ports are used.
TEST(LinuxRadioSlots, NamedPortsOnly)
{
    LinuxRadioSlots slots;
    slots.select({"1-1.1"}, false);
    slots.update({{"1-1.2", 5}});
    CHECK(!slots.update({{"1-1.2", 5}}));
    CHECK(slots.ports() == Ports({"1-1.1"}));
}

// A slow card in the first port: the numbers are those of a start with both, not in the order they were found.
TEST(LinuxRadioSlots, LateCardGetsTheNumberOfItsPort)
{
    LinuxRadioSlots slots;
    slots.select({"1-1.10"}, true);
    slots.update({{"1-1.10", 5}});
    CHECK_EQ(slots.slotOf("1-1.10"), 1u);
    slots.update({{"1-1.2", 6}, {"1-1.10", 5}});
    slots.update({{"1-1.2", 6}, {"1-1.10", 5}});
    CHECK_EQ(slots.slotOf("1-1.2"), 1u);
    CHECK_EQ(slots.slotOf("1-1.10"), 2u);
    // From now on they keep them.
    slots.update({{"1-1.10", 5}});
    CHECK_EQ(slots.slotOf("1-1.10"), 2u);
}

//===================================================================================
//===================================================================================
// Another device in a port, or the same one enumerated again, is noticed without a look at the empty port in between.
TEST(LinuxUsbDevices, TellsWhatIsInAPortNow)
{
    UsbFolder folder;
    UsbDevices devices(folder.path());
    CHECK(!devices.at("7-1.4"));
    folder.plugIn("7-1.4", "2357", "0138", 7);
    const auto first = devices.at("7-1.4");
    CHECK(first.has_value());
    CHECK_EQ(first->vendor, 0x2357u);
    CHECK_EQ(first->product, 0x0138u);
    CHECK_EQ(first->bus, 7u);
    CHECK_EQ(first->address, 7u);

    folder.pullOut("7-1.4");
    folder.plugIn("7-1.4", "0bda", "a81a", 8);
    const auto second = devices.at("7-1.4");
    CHECK(second.has_value());
    CHECK_EQ(second->vendor, 0x0bdau);
    CHECK_EQ(second->product, 0xa81au);
    CHECK_EQ(second->address, 8u);

    folder.pullOut("7-1.4");
    CHECK(!devices.at("7-1.4"));
}

//===================================================================================
//===================================================================================
// The files of a known device are not opened again: here they are changed, which the kernel never does.
TEST(LinuxUsbDevices, ReadsADeviceOnce)
{
    UsbFolder folder;
    UsbDevices devices(folder.path());
    folder.plugIn("7-1.4", "2357", "0138", 7);
    CHECK(devices.at("7-1.4").has_value());
    folder.write("7-1.4", "devnum", "9");
    const auto device = devices.at("7-1.4");
    CHECK(device.has_value());
    CHECK_EQ(device->address, 7u);
}

//===================================================================================
//===================================================================================
// The folder of a new device is there before its files.
TEST(LinuxUsbDevices, WaitsForTheFiles)
{
    UsbFolder folder;
    UsbDevices devices(folder.path());
    folder.write("7-1.4", "idVendor", "2357");
    CHECK(!devices.at("7-1.4"));
    folder.plugIn("7-1.4", "2357", "0138", 7);
    const auto device = devices.at("7-1.4");
    CHECK(device.has_value());
    CHECK_EQ(device->address, 7u);
}
