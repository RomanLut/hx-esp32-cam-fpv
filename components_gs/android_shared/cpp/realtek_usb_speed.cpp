#include "realtek_usb_speed.h"

#include <cstdint>
#include <stdexcept>
#include <string>

#include <libusb.h>

namespace
{

// The registers and their order are those of rtw_usb_switch_mode_new() in the Linux driver rtw88
// (GPL-2.0 OR BSD-3-Clause).
constexpr uint16_t kPowerControl = 0x0004;
constexpr uint16_t kPadControl = 0x00c4;
constexpr uint16_t kChipId = 0x00fc;
constexpr uint16_t kBusTimeout = 0x10c3;

constexpr uint8_t kChipId8822b = 0x0a;
// Bits of kPadControl.
constexpr uint32_t kResume = 1u << 16;
constexpr uint32_t kStayPowered = 1u << 17;
constexpr uint32_t kModeMask = 3u << 18;
constexpr uint32_t kModeUsb2 = 1u << 18;
constexpr uint32_t kModeUsb3 = 2u << 18;
constexpr uint32_t kSwitchable = 1u << 20;
// How long it stays away, in a unit of its own.
constexpr uint32_t kWaitMask = 0xffu << 8;
constexpr uint32_t kWait = 4u << 8;
// Bit of kPowerControl: turns the Wi-Fi part off, and with that begins the change.
constexpr uint16_t kPowerOff = 1u << 9;

//===================================================================================
//===================================================================================
// Reads or writes a register, with Realtek's vendor request.
template <typename T>
void access(libusb_device_handle* handle, uint8_t direction, uint16_t reg, T& value)
{
    constexpr uint8_t kRegisterRequest = 5;
    constexpr unsigned kTimeoutMs = 500;
    const int result = libusb_control_transfer(handle, static_cast<uint8_t>(direction | LIBUSB_REQUEST_TYPE_VENDOR), kRegisterRequest, reg, 0,
                                               reinterpret_cast<uint8_t*>(&value), sizeof(value), kTimeoutMs);
    if (result != static_cast<int>(sizeof(value)))
    {
        throw std::runtime_error("USB speed: access to register " + std::to_string(reg) + " failed, " + (result < 0 ? libusb_error_name(result) : "short transfer"));
    }
}

//===================================================================================
//===================================================================================
// Reads a register.
template <typename T>
T get(libusb_device_handle* handle, uint16_t reg)
{
    T value = 0;
    access(handle, LIBUSB_ENDPOINT_IN, reg, value);
    return value;
}

//===================================================================================
//===================================================================================
// Writes a register.
template <typename T>
void set(libusb_device_handle* handle, uint16_t reg, T value)
{
    access(handle, LIBUSB_ENDPOINT_OUT, reg, value);
}

} // namespace

//===================================================================================
//===================================================================================
// The adapter remembers that it was asked, so nobody asks again and again in a USB 2 port.
RealtekUsbSpeed realtekUsbSpeed(libusb_device_handle* handle)
{
    if (libusb_get_device_speed(libusb_get_device(handle)) >= LIBUSB_SPEED_SUPER)
    {
        return RealtekUsbSpeed::Super;
    }
    if (get<uint8_t>(handle, kChipId) != kChipId8822b)
    {
        return RealtekUsbSpeed::High;
    }
    const uint32_t pad = get<uint32_t>(handle, kPadControl);
    const bool asked = (pad & kModeMask) == kModeUsb3;
    return (pad & (kModeMask | kSwitchable)) != 0 && !asked ? RealtekUsbSpeed::CanSwitch : RealtekUsbSpeed::High;
}

//===================================================================================
//===================================================================================
// The Wi-Fi part is turned off, and when it comes on again by itself the adapter connects anew.
void switchRealtekUsb(libusb_device_handle* handle, bool usb3)
{
    set<uint8_t>(handle, kBusTimeout, static_cast<uint8_t>(get<uint8_t>(handle, kBusTimeout) & ~1u));
    const uint32_t pad = (get<uint32_t>(handle, kPadControl) & ~(kModeMask | kWaitMask)) | (usb3 ? kModeUsb3 : kModeUsb2) | kResume | kWait;
    set<uint32_t>(handle, kPadControl, pad);
    set<uint16_t>(handle, kPowerControl, static_cast<uint16_t>(get<uint16_t>(handle, kPowerControl) | kPowerOff));
    try
    {
        set<uint32_t>(handle, kPadControl, pad | kStayPowered);
    }
    catch (const std::runtime_error&)
    {
        // Seen every time on Windows, and the adapter came back as it should: it is on its way off the bus already.
    }
}

//===================================================================================
//===================================================================================
// Reads a register that every chip has.
bool realtekAnswers(libusb_device_handle* handle)
{
    try
    {
        get<uint8_t>(handle, kChipId);
        return true;
    }
    catch (const std::runtime_error&)
    {
        return false;
    }
}
