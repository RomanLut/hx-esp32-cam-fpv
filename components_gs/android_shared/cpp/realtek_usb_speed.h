#pragma once

struct libusb_device_handle;

//===================================================================================
//===================================================================================
// USB speed of adapters with an RTL8822B (RTL8812BU, RTL8822BU). They always start as USB 2 devices, also in a USB 3
// port, and change to USB 3 when a program asks for it. They stay with that until they lose their power.
//
// The RTL8812EU has USB 2 only.
enum class RealtekUsbSpeed
{
    // The adapter is connected with USB 3.
    Super,
    // With USB 2, and has not been asked for more since it got its power.
    CanSwitch,
    // With USB 2, and cannot do better: another chip, or it was asked before and came back like this, because the port,
    // the cable or a hub in between has no USB 3.
    High,
};

// These need the interface of the handle claimed, and nobody else at work with the adapter. They throw
// std::runtime_error when it does not answer.
RealtekUsbSpeed realtekUsbSpeed(libusb_device_handle* handle);
// Lets the adapter leave the bus and come back with USB 3, or with USB 2 where there is no USB 3. The handle is of
// no more use then. Only for RealtekUsbSpeed::CanSwitch. The way back to USB 2 is for tests.
void switchRealtekUsb(libusb_device_handle* handle, bool usb3 = true);

// Whether the adapter still answers. One that was unplugged does not.
bool realtekAnswers(libusb_device_handle* handle);
