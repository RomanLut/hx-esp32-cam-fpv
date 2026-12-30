#include "gs_linux_transport_manager.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <linux/netlink.h>
#include <linux/usb/ch9.h>
#include <linux/usbdevice_fs.h>
#include <optional>
#include <poll.h>
#include <set>
#include <spawn.h>
#include <sstream>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

#include "android_analog_transport.h"
#include "android_avatar_transport.h"
#include "android_spectrum_transport.h"
#include "android_wifi_scan_transport.h"
#include "gs_camera_calibration_shared.h"
#include "gs_linux_radio_slots.h"
#include "gs_linux_runtime.h"
#include "gs_linux_startup.h"
#include "gs_linux_video_decoder.h"
#include "gs_playback_manager.h"
#include "gs_runtime_config.h"
#include "gs_runtime_core.h"
#include "gs_runtime_state.h"
#include "gs_shared_runtime.h"
#include "gs_test_transport.h"
#include "gs_video_stabilization_shared.h"
#include "ISerialTelemetry.h"
#include "linux_apfpv_transport.h"
#include "linux_h264_encoder.h"
#include "Log.h"
#include "openipc_apfpv_transport.h"
#include "openipc_picture_recorder.h"
#include "openipc_wfb_transport.h"

using gs::core::TransportKind;
namespace fs = std::filesystem;

namespace
{
// One supported USB radio. The sysfs port name (e.g. "5-1.2": bus 5, hub port 1,
// port 2) is its identity: it stays the same for as long as the adapter sits in that
// socket, while the usbfs node /dev/bus/usb/BBB/DDD changes whenever the adapter
// re-enumerates and the kernel netdev disappears while Devourer owns the adapter.
struct UsbRadio
{
    std::string port;
    std::string path;
    unsigned address = 0;
    // RTL8822B or RTL8822E: the Spectrum, Analog and Walksnail Avatar modes can read the samples of its receiver.
    bool gives_samples = false;
    // "RTL8812AU 0bda:8812", for the menu.
    std::string model;
};

const fs::path kUsbDevices = "/sys/bus/usb/devices";
// Runtime modprobe configuration (tmpfs: a reboot restores normal driver loading).
const fs::path kModprobeBlacklist = "/run/modprobe.d/esp32camfpv-devourer.conf";

//===================================================================================
//===================================================================================
// Lists the interface directories of one USB device, e.g. 5-1.2/5-1.2:1.0.
std::vector<fs::path> usbInterfaces(const std::string& port)
{
    std::vector<fs::path> interfaces;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(kUsbDevices / port, ec))
    {
        if (entry.path().filename().string().rfind(port + ":", 0) == 0)
        {
            interfaces.push_back(entry.path());
        }
    }
    std::sort(interfaces.begin(), interfaces.end());
    return interfaces;
}

//===================================================================================
//===================================================================================
// The name of the kernel's network interface of the radio at a sysfs port, empty without one.
std::string netdevAtPort(const std::string& port)
{
    std::error_code ec;
    for (const auto& interface : usbInterfaces(port))
    {
        for (const auto& net : fs::directory_iterator(interface / "net", ec))
        {
            return net.path().filename();
        }
    }
    return {};
}

//===================================================================================
//===================================================================================
// Tells the current usbfs node and the model of a supported radio at a sysfs port.
std::optional<UsbRadio> radioAtPort(const std::string& port)
{
    static constexpr uint32_t ids[] =
    {
#include "rtl_usb_ids.inc"
    };
    static constexpr uint32_t sampling_ids[] =
    {
#include "sampling_usb_ids.inc"
    };
    static constexpr std::pair<uint32_t, const char*> chip_names[] =
    {
#include "usb_chip_names.inc"
    };
    static UsbDevices s_devices(kUsbDevices.string());
    const auto device = s_devices.at(port);
    const uint32_t id = device ? (device->vendor << 16) | device->product : 0;
    if (!device || std::find(std::begin(ids), std::end(ids), id) == std::end(ids))
    {
        return std::nullopt;
    }
    UsbRadio radio{port, fmt::format("/dev/bus/usb/{:03}/{:03}", device->bus, device->address), device->address};
    radio.gives_samples = std::find(std::begin(sampling_ids), std::end(sampling_ids), id) != std::end(sampling_ids);
    const auto chip = std::find_if(std::begin(chip_names), std::end(chip_names), [&](const auto& entry)
    {
        return entry.first == id;
    });
    radio.model = fmt::format("{} {:04x}:{:04x}", chip != std::end(chip_names) ? chip->second : "unknown model", device->vendor, device->product);
    return radio;
}

//===================================================================================
//===================================================================================
// Enumerates only USB radios supported by this build, in physical port order.
std::vector<UsbRadio> usbRadios()
{
    std::vector<UsbRadio> radios;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(kUsbDevices, ec))
    {
        // Interface entries ("5-1.2:1.0") and root hubs ("usb5") are not radios.
        const std::string name = entry.path().filename();
        if (name.find(':') != std::string::npos || name.rfind("usb", 0) == 0)
        {
            continue;
        }
        if (auto radio = radioAtPort(name))
        {
            radios.push_back(*radio);
        }
    }
    std::sort(radios.begin(), radios.end(), [](const UsbRadio& a, const UsbRadio& b)
    {
        return portSortKey(a.port) < portSortKey(b.port);
    });
    return radios;
}

//===================================================================================
//===================================================================================
// Runs a system tool without a shell and reports whether it exited with status 0.
// When output is given, it receives the tool's standard output.
bool runTool(std::vector<std::string> args, std::string* output = nullptr)
{
    std::vector<char*> argv;
    for (auto& arg : args)
    {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    int pipe_fds[2] = {-1, -1};
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    if (output && pipe2(pipe_fds, O_CLOEXEC) == 0)
    {
        posix_spawn_file_actions_adddup2(&actions, pipe_fds[1], STDOUT_FILENO);
    }
    pid_t pid = 0;
    const int error = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    if (pipe_fds[1] >= 0)
    {
        close(pipe_fds[1]);
    }
    if (error == 0 && pipe_fds[0] >= 0)
    {
        char buffer[256];
        ssize_t n;
        while ((n = read(pipe_fds[0], buffer, sizeof(buffer))) > 0 || (n < 0 && errno == EINTR))
        {
            output->append(buffer, n > 0 ? static_cast<size_t>(n) : 0);
        }
    }
    if (pipe_fds[0] >= 0)
    {
        close(pipe_fds[0]);
    }
    if (error != 0)
    {
        LOGE("Cannot start {}: {}", args[0], strerror(error));
        return false;
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
    {
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

//===================================================================================
//===================================================================================
// Writes one value to a sysfs control file.
bool writeSysfs(const fs::path& file, const std::string& value)
{
    std::ofstream out(file);
    out << value;
    out.flush();
    return static_cast<bool>(out);
}

//===================================================================================
//===================================================================================
// Hands the radios at the given ports from their kernel driver to Devourer.
//
// The driver is unloaded, not just detached from the adapter: on the Radxa RubyFPV
// image the out-of-tree rtl88xxau_wfb (module 88XXau_wfb) binds every RTL8812AU
// that enumerates, and its disconnect handler resets the adapter. When Devourer
// detaches it (libusb), that reset lands under Devourer: the first register read
// fails with LIBUSB_ERROR_IO, the adapter re-enumerates under a new usbfs node and
// the module binds it again. Unloading the module runs every disconnect and its USB
// reset synchronously inside delete_module() (measured: both resets are logged
// before rmmod returns, and the device keeps its address), so the adapters open
// cleanly afterwards. This also releases any other adapter that module drives.
//
// The module is also blacklisted for udev: an adapter re-enumerates whenever
// Devourer powers it down (see waitForReenumeration), and udev would otherwise load
// the module again by modalias for the new device and bind it. A blacklist only
// stops alias loading, and udevd sees it only after "udevadm control --reload";
// bindKernelDrivers() removes it before loading the module.
// A built-in driver (no module) is unbound from the adapter instead, which also runs
// the disconnect synchronously.
void releaseKernelDrivers(const std::vector<std::string>& ports)
{
    std::error_code ec;
    // Resolve the modules with the old blacklist gone, so it cannot hide them.
    fs::remove(kModprobeBlacklist, ec);
    std::set<std::string> modules;
    std::set<std::string> loaded;
    for (const auto& port : ports)
    {
        // A slot keeps its port while its radio is away. Something else may sit there by now.
        if (!radioAtPort(port))
        {
            continue;
        }
        for (const auto& interface : usbInterfaces(port))
        {
            std::string alias, resolved;
            if ((std::ifstream(interface / "modalias") >> alias) && runTool({"modprobe", "-R", alias}, &resolved))
            {
                std::istringstream lines(resolved);
                for (std::string module; lines >> module;)
                {
                    modules.insert(module);
                }
            }
            const fs::path driver = fs::canonical(interface / "driver", ec);
            if (ec || driver.filename() == "usbfs")
            {
                continue;
            }
            const fs::path module = fs::canonical(driver / "module", ec);
            if (!ec)
            {
                modules.insert(module.filename());
                loaded.insert(module.filename());
            }
            else if (writeSysfs(driver / "unbind", interface.filename()))
            {
                LOGI("Unbound {} from kernel driver {}", interface.filename().string(), driver.filename().string());
            }
            else
            {
                LOGE("Cannot unbind {} from kernel driver {}", interface.filename().string(), driver.filename().string());
            }
        }
    }
    if (!modules.empty())
    {
        fs::create_directories(kModprobeBlacklist.parent_path(), ec);
        std::ofstream blacklist(kModprobeBlacklist);
        blacklist << "# Written by the esp32-cam-fpv GS while Devourer owns the USB radios.\n";
        for (const auto& module : modules)
        {
            blacklist << "blacklist " << module << "\n";
        }
        if (!blacklist.flush())
        {
            LOGE("Cannot write {}", kModprobeBlacklist.string());
        }
        blacklist.close();
        // systemd-udevd reads the modprobe configuration once and caches it; without
        // a reload it keeps loading the module for re-enumerated adapters.
        runTool({"udevadm", "control", "--reload"});
    }
    for (const auto& module : loaded)
    {
        if (syscall(SYS_delete_module, module.c_str(), O_NONBLOCK) == 0)
        {
            LOGI("Unloaded kernel module {} for Devourer", module);
        }
        else
        {
            LOGE("Cannot unload kernel module {}: {}", module, strerror(errno));
        }
    }
}

//===================================================================================
//===================================================================================
// Hands the radios at the given ports back to their kernel driver for ESP32 APFPV.
// The Devourer blacklist is removed first. The module is loaded by the interface's modalias, the way udev loads it at boot;
// loading a module probes every matching unbound adapter synchronously. An adapter
// that is still unbound afterwards (module already loaded) is probed explicitly.
// udev then renames new netdevs asynchronously (RubyFPV's 98-custom-wifi.rules), so
// the names are read only after the udev queue has settled.
void bindKernelDrivers(const std::vector<std::string>& ports)
{
    std::vector<fs::path> unbound;
    for (const auto& port : ports)
    {
        // Something else may sit in the port of a radio that is away.
        if (!radioAtPort(port))
        {
            continue;
        }
        for (const auto& interface : usbInterfaces(port))
        {
            if (!fs::exists(interface / "driver"))
            {
                unbound.push_back(interface);
            }
        }
    }
    std::error_code ec;
    if (fs::remove(kModprobeBlacklist, ec))
    {
        runTool({"udevadm", "control", "--reload"});
    }
    if (unbound.empty())
    {
        return;
    }
    std::set<std::string> aliases;
    for (const auto& interface : unbound)
    {
        std::string alias;
        if ((std::ifstream(interface / "modalias") >> alias) && aliases.insert(alias).second &&
            !runTool({"modprobe", "-q", alias}))
        {
            LOGW("No kernel module for {} ({})", interface.filename().string(), alias);
        }
    }
    for (const auto& interface : unbound)
    {
        if (!fs::exists(interface / "driver"))
        {
            writeSysfs("/sys/bus/usb/drivers_probe", interface.filename());
        }
        LOGI("{} kernel driver: {}", interface.filename().string(),
             fs::exists(interface / "driver") ? fs::canonical(interface / "driver").filename().string() : "none");
    }
    runTool({"udevadm", "settle"});
}

//===================================================================================
//===================================================================================
// Reports whether the USB device behind a usbfs descriptor still answers a standard
// GET_STATUS request, i.e. it is still on the bus under this address.
bool usbDeviceResponds(int fd)
{
    uint8_t status[2] = {};
    usbdevfs_ctrltransfer request = {};
    request.bRequestType = USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE;
    request.bRequest = USB_REQ_GET_STATUS;
    request.wLength = sizeof(status);
    request.timeout = 200;
    request.data = status;
    return ioctl(fd, USBDEVFS_CONTROL, &request) == sizeof(status);
}

//===================================================================================
//===================================================================================
// Waits until a radio that left the bus is back at its port under a new address.
//
// Devourer powers a Jaguar1 chip down when it stops (card-disable, so the RF front
// end does not stay live). An RTL8812AU-VS 0bda:881a has APDM_HPDN set from EFUSE;
// a power-off request with that bit set takes it into HW power down, where it drops
// off the bus and enumerates again about 0.35 s later with a new address. Devourer
// now clears the bit around its card-disable and around the MAC reset of
// rtl8812au_hw_reset (the start after an exit that left the chip powered), so this
// is no longer expected; the wait stays for an adapter that still leaves the bus.
// Opening the port before it is back would find no
// device, or the dying old node. Kernel uevents wake the wait; sysfs is the state
// checked, and the socket is opened before the first check so no event is missed.
// The deadline only bounds an adapter that was unplugged instead.
void waitForReenumeration(const std::string& port, unsigned old_address)
{
    const int uevents = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    sockaddr_nl address = {};
    address.nl_family = AF_NETLINK;
    address.nl_groups = 1;
    if (uevents < 0 || bind(uevents, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
    {
        LOGE("Cannot listen for USB events to wait for port {}: {}", port, strerror(errno));
        if (uevents >= 0)
        {
            close(uevents);
        }
        return;
    }
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    for (;;)
    {
        unsigned current = 0;
        // The device node appears before its configuration: wait for the interfaces
        // too, which a kernel driver binds to.
        if ((std::ifstream(kUsbDevices / port / "devnum") >> current) && current != old_address &&
            !usbInterfaces(port).empty())
        {
            LOGI("USB port {} enumerated again as device {} after Devourer powered it down", port, current);
            break;
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (remaining <= 0)
        {
            LOGE("USB port {} did not return after Devourer powered it down", port);
            break;
        }
        pollfd waiter = {uevents, POLLIN, 0};
        if (poll(&waiter, 1, static_cast<int>(remaining)) > 0)
        {
            char event[4096];
            while (recv(uevents, event, sizeof(event), MSG_DONTWAIT) > 0)
            {
            }
        }
    }
    close(uevents);
}

//===================================================================================
//===================================================================================
// Finds the port of a radio named by its port, usbfs node or kernel netdev.
std::string radioPort(const std::string& name, const std::vector<UsbRadio>& radios)
{
    for (const auto& radio : radios)
    {
        if (name == radio.port || name == radio.path || (!name.empty() && name == netdevAtPort(radio.port)))
        {
            return radio.port;
        }
    }
    return {};
}

//===================================================================================
//===================================================================================
// Tells a sysfs port name ("5-1.2") from the name of a network interface or a usbfs node.
bool isPortName(const std::string& name)
{
    return !name.empty() && name[0] >= '0' && name[0] <= '9' && name.find('-') != std::string::npos &&
           name.find_first_not_of("0123456789.-") == std::string::npos;
}

//===================================================================================
//===================================================================================
// Name of a radio slot in the menu and the settings.
std::string slotLabel(size_t slot)
{
    return "RTL USB Adapter " + std::to_string(slot);
}

//===================================================================================
//===================================================================================
// Reports whether udev still works on events, the state "udevadm settle" waits for. For a radio
// that was just plugged in it may be loading the kernel driver, and 88XXau_wfb resets the
// adapter when it binds: Devourer must not open it before that is over, and
// releaseKernelDrivers() finds only a driver that is already bound.
bool udevIsBusy()
{
    return fs::exists("/run/udev/queue");
}

//===================================================================================
//===================================================================================
// Reports whether a mode works on the samples of the receiver, which only some adapters give.
bool needsSamples(TransportKind kind)
{
    return kind == TransportKind::Spectrum || kind == TransportKind::Analog || kind == TransportKind::Avatar;
}

//===================================================================================
//===================================================================================
// Reports whether a mode drives the radios through Devourer rather than the kernel.
bool usesDevourer(TransportKind kind)
{
    return kind == TransportKind::RawBroadcast || gs::core::usesOwnAdapterTransport(kind) ||
           kind == TransportKind::OpenIpcWfb || kind == TransportKind::OpenIpcApfpv;
}

//===================================================================================
//===================================================================================
// Adapts Devourer's filtered packet callback to Linux's polling FEC consumer.
class LinuxDevourerTransport final : public AndroidRawBroadcastTransport
{
public:
    bool init(const gs::core::RXDescriptor& rx, const gs::core::TXDescriptor& tx) override
    {
        FecBlockDecoder::Descriptor descriptor;
        descriptor.coding_k = rx.coding_k;
        descriptor.coding_n = rx.coding_n;
        descriptor.mtu = rx.mtu;
        descriptor.interface_count = rx.interfaces.size();
        if (!AndroidRawBroadcastTransport::init(rx, tx) || !s_runtimeCore.rx_decoder.init(descriptor))
        {
            return false;
        }
        // The shared driver selects its TX radio by menu slot. Linux CLI users
        // can also identify that same radio by its USB path or kernel name.
        const auto it = std::find(rx.interfaces.begin(), rx.interfaces.end(), tx.interface);
        if (it != rx.interfaces.end())
        {
            setTxInterface(getRXDescriptor().interfaces.at(it - rx.interfaces.begin()));
        }
        s_runtimeCore.rx_decoder_k = rx.coding_k;
        s_runtimeCore.rx_decoder_n = rx.coding_n;
        setTransportPacketSink([](const uint8_t* data, size_t size, int, size_t index)
        {
            s_runtimeCore.rx_decoder.pushPacket(data, size, index, Clock::now());
            std::lock_guard<std::mutex> lock(s_gs_stats_mutex);
            s_gs_stats.inPacketCounterAll[index]++;
            s_gs_stats.inPacketCounter[index]++;
        });
        return true;
    }

    void reset_rx_state() override
    {
        AndroidRawBroadcastTransport::reset_rx_state();
        s_runtimeCore.rx_decoder.reset(Clock::now());
    }

    bool receive(void* data, size_t& size, bool& restored) override
    {
        auto& decoder = s_runtimeCore.rx_decoder;
        decoder.process(Clock::now());
        const auto stats = decoder.getStats();
        {
            std::lock_guard<std::mutex> lock(s_gs_stats_mutex);
            s_gs_stats.lastPacketIndex = stats.last_packet_index;
            s_gs_stats.inUniquePacketCounter = stats.unique_packet_count;
            s_gs_stats.inDublicatedPacketCounter = stats.duplicate_packet_count;
            s_gs_stats.FECBlocksCounter = stats.fec_blocks_count;
            s_gs_stats.FECSuccPacketIndexCounter = stats.fec_success_packet_index_sum;
        }
        return decoder.receive(data, size, restored);
    }
};
}

//===================================================================================
//===================================================================================
// Selects at most two radios by USB port, in port order, including driverless WSL
// devices. The order fixes the "RTL USB Adapter N" numbers for the whole session.
bool findLinuxRXInterfaces(gs::core::RXDescriptor& rx)
{
    rx.interfaces.clear();
    for (const auto& radio : usbRadios())
    {
        rx.interfaces.push_back(radio.port);
        if (rx.interfaces.size() == 2)
        {
            break;
        }
    }
    return !rx.interfaces.empty();
}

//===================================================================================
//===================================================================================
// The wrapped usbfs descriptors must outlive libusb, including its event threads.
struct LinuxTransportManager::Impl
{
    LinuxDevourerTransport raw;
    LinuxApfpvTransport apfpv;
    GSTestTransport test;
    AndroidWifiScanTransport scan;
    AndroidSpectrumTransport spectrum;
    AndroidAnalogTransport analog;
    AndroidAvatarTransport avatar;
    gs::openipc::OpenIpcWfbTransport wfb{raw};
    gs::openipc::OpenIpcApfpvTransport station{raw};
    std::array<bool, static_cast<size_t>(TransportKind::Count)> initialized = {};
    // One usbfs descriptor per started adapter, with the port and address it opened.
    struct OpenRadio
    {
        int fd;
        std::string port;
        unsigned address;
        // The number it was opened with, 0 for a third radio.
        int slot;
    };
    std::vector<OpenRadio> descriptors;
    // The radios ESP32 APFPV was started with, with their network interfaces.
    struct KernelRadio
    {
        UsbRadioAddress radio;
        std::string netdev;
    };
    std::vector<KernelRadio> kernel_radios;
    // The USB ports of the radios. Their slot is the "RTL USB Adapter" number.
    LinuxRadioSlots slots;
    bool take_new_ports = false;
    // Radios the current mode could not use. They are not tried again until they are plugged in
    // again (a new address) or another mode is chosen: the same attempt would fail the same way.
    std::vector<UsbRadioAddress> refused;
    // The TX radio: an "RTL USB Adapter N" label, or the configured name when that is no radio.
    std::string tx_interface;
    bool ports_resolved = false;

    // Stops Devourer and closes the descriptors, except one that a trapped worker still uses
    // (see closeRadio()). An adapter that left the bus while
    // Devourer powered it down is waited for, so the next mode opens it at its port.
    void closeRadios()
    {
        scan.stopUsbAdapter();
        spectrum.stopUsbAdapter();
        analog.stopUsbAdapter();
        avatar.stopUsbAdapter();
        std::vector<OpenRadio> stopped;
        for (const auto& radio : descriptors)
        {
            if (raw.stopUsbAdapter(radio.fd))
            {
                stopped.push_back(radio);
            }
        }
        std::vector<OpenRadio> detached;
        for (const auto& radio : stopped)
        {
            if (!usbDeviceResponds(radio.fd))
            {
                detached.push_back(radio);
            }
            close(radio.fd);
        }
        descriptors.clear();
        kernel_radios.clear();
        refused.clear();
        for (const auto& radio : detached)
        {
            waitForReenumeration(radio.port, radio.address);
        }
    }

    void resolvePorts(const gs::core::RXDescriptor& rx, const gs::core::TXDescriptor& tx);
    std::vector<std::string> portsFor(TransportKind kind);
    bool isChosen(TransportKind kind, const std::string& port);
    std::vector<std::string> portsToOpen(TransportKind kind);
    bool isRefused(const UsbRadioAddress& radio) const;
    AndroidWifiScanTransport* measuringTransport(TransportKind kind);
    bool isRunning(TransportKind kind, const OpenRadio& radio);
    void closeRadio(TransportKind kind, const OpenRadio& radio);
    void forgetEmptySlots();
    void reportAdapters(TransportKind kind);
    void handOver(TransportKind kind, gs::core::RXDescriptor& rx, gs::core::TXDescriptor& tx);
};

//===================================================================================
//===================================================================================
// Maps the configured RX/TX names (ports, usbfs nodes or netdevs) to USB ports once.
// Netdev names only resolve while a kernel driver is bound, so they are looked up
// before the first handoff takes the radios away from it.
void LinuxTransportManager::Impl::resolvePorts(const gs::core::RXDescriptor& rx, const gs::core::TXDescriptor& tx)
{
    const auto radios = usbRadios();
    std::vector<std::string> ports;
    for (const auto& name : rx.interfaces)
    {
        std::string port = radioPort(name, radios);
        if (port.empty() && isPortName(name))
        {
            LOGW("No supported USB radio at port {} yet", name);
            port = name;
        }
        if (port.empty())
        {
            LOGW("RX interface {} is not a supported USB radio", name);
        }
        else if (ports.size() < LinuxRadioSlots::kCount && std::find(ports.begin(), ports.end(), port) == ports.end())
        {
            ports.push_back(port);
        }
    }
    for (size_t i = 0; i < ports.size(); i++)
    {
        LOGI("{}: USB port {}", slotLabel(i + 1), ports[i]);
    }
    slots.select(std::move(ports), take_new_ports);
    // By slot, not by port: a card that replaces the TX radio in another port takes its slot.
    const size_t tx_slot = slots.slotOf(radioPort(tx.interface, radios));
    tx_interface = tx_slot != 0 ? slotLabel(tx_slot) : tx.interface;
    ports_resolved = true;
}

//===================================================================================
//===================================================================================
// USB ports a mode may open, the preferred one first. The spectrum, analog video and Walksnail Avatar need an RTL8822B or
// RTL8822E. That may be an adapter the other modes do not use: they take the first two, and a ground
// station with two good receivers may have it as the third. The one chosen in the menu comes first when it is suitable.
std::vector<std::string> LinuxTransportManager::Impl::portsFor(TransportKind kind)
{
    std::vector<std::string> usable = slots.ports();
    if (!needsSamples(kind))
    {
        return usable;
    }
    // One that failed is not suitable: it would hide a working one.
    const auto is_suitable = [this](const UsbRadio& radio)
    {
        return radio.gives_samples && !isRefused({radio.port, radio.address});
    };
    const auto suitable = [&is_suitable](const std::string& port)
    {
        const auto radio = radioAtPort(port);
        return radio && is_suitable(*radio);
    };
    if (std::none_of(usable.begin(), usable.end(), suitable))
    {
        for (const auto& radio : usbRadios())
        {
            if (is_suitable(radio))
            {
                usable.push_back(radio.port);
                break;
            }
        }
    }
    std::stable_partition(usable.begin(), usable.end(), suitable);
    std::stable_partition(usable.begin(), usable.end(), [&](const std::string& port) { return suitable(port) && isChosen(kind, port); });
    return usable;
}

//===================================================================================
//===================================================================================
// Whether the radio of the port is the one that the user chose for a mode that uses only one.
bool LinuxTransportManager::Impl::isChosen(TransportKind kind, const std::string& port)
{
    const AndroidWifiScanTransport* const measuring = measuringTransport(kind);
    return measuring != nullptr && measuring->chosenAdapter() != 0 &&
           static_cast<int>(slots.slotOf(port)) == measuring->chosenAdapter();
}

//===================================================================================
//===================================================================================
// Ports with a radio that the mode should open now. The modes with a driver of their own use
// one radio: they get a list to try in this order while none is open.
std::vector<std::string> LinuxTransportManager::Impl::portsToOpen(TransportKind kind)
{
    std::vector<std::string> closed;
    if (gs::core::usesOwnAdapterTransport(kind) && !descriptors.empty())
    {
        return closed;
    }
    for (const auto& port : portsFor(kind))
    {
        const auto radio = radioAtPort(port);
        const bool is_open = std::any_of(descriptors.begin(), descriptors.end(), [&port](const OpenRadio& open_radio)
        {
            return open_radio.port == port;
        });
        if (radio && !is_open && !isRefused({port, radio->address}))
        {
            closed.push_back(port);
        }
    }
    return closed;
}

//===================================================================================
//===================================================================================
// Reports whether the current mode already failed to use the radio.
bool LinuxTransportManager::Impl::isRefused(const UsbRadioAddress& radio) const
{
    return std::find(refused.begin(), refused.end(), radio) != refused.end();
}

//===================================================================================
//===================================================================================
// The transport that owns the radio itself in the Wi-Fi scan, Spectrum, Analog and Walksnail Avatar modes; nullptr
// for the modes that share the raw transport.
AndroidWifiScanTransport* LinuxTransportManager::Impl::measuringTransport(TransportKind kind)
{
    switch (kind)
    {
    case TransportKind::WifiChannelScan: return &scan;
    case TransportKind::Spectrum: return &spectrum;
    case TransportKind::Analog: return &analog;
    case TransportKind::Avatar: return &avatar;
    default: return nullptr;
    }
}

//===================================================================================
//===================================================================================
// Reports whether the mode still works with the radio. A radio that stopped answering, or whose
// bring-up failed after it was opened, is refused from then on. One that the mode only wants to
// start anew (another adapter was chosen in OpenIPC APFPV) is not.
bool LinuxTransportManager::Impl::isRunning(TransportKind kind, const OpenRadio& radio)
{
    using State = AndroidRawBroadcastTransport::UsbAdapterState;
    AndroidWifiScanTransport* const measuring = measuringTransport(kind);
    const State state = measuring == nullptr ? raw.usbAdapterState(radio.fd) :
        measuring->isUsbAdapterRunning() ? State::Running : State::Failed;
    if (state == State::Failed)
    {
        LOGE("The radio at USB port {} stopped working", radio.port);
        refused.push_back({radio.port, radio.address});
    }
    return state == State::Running;
}

//===================================================================================
//===================================================================================
// Takes the slots without a radio out of the reception: the FEC decoder would wait for packets of
// the radio that was unplugged, and its last signal strength would stay on the screen.
void LinuxTransportManager::Impl::forgetEmptySlots()
{
    for (size_t slot = 1; slot <= LinuxRadioSlots::kCount; slot++)
    {
        if (std::none_of(descriptors.begin(), descriptors.end(), [&](const OpenRadio& radio)
        {
            return slots.slotOf(radio.port) == slot;
        }))
        {
            s_runtimeCore.rx_decoder.forgetInterface(slot - 1);
            std::lock_guard<std::mutex> lock(s_gs_stats_mutex);
            s_gs_stats.rssiDbm[slot - 1] = 0;
        }
    }
}

//===================================================================================
//===================================================================================
// Tells a mode that opens only one radio which ones are connected: its menu lists all with a number.
void LinuxTransportManager::Impl::reportAdapters(TransportKind kind)
{
    AndroidWifiScanTransport* const measuring = measuringTransport(kind);
    if (measuring == nullptr)
    {
        return;
    }
    std::vector<std::string> models(LinuxRadioSlots::kCount);
    for (size_t i = 0; i < slots.ports().size(); i++)
    {
        const auto radio = radioAtPort(slots.ports()[i]);
        models[i] = radio ? radio->model : std::string{};
    }
    measuring->setConnectedAdapters(std::move(models));
}

//===================================================================================
//===================================================================================
// Stops Devourer for one radio and closes its descriptor. The other radio keeps receiving.
void LinuxTransportManager::Impl::closeRadio(TransportKind kind, const OpenRadio& radio)
{
    bool released = true;
    if (AndroidWifiScanTransport* const measuring = measuringTransport(kind))
    {
        measuring->stopUsbAdapter();
    }
    else
    {
        released = raw.stopUsbAdapter(radio.fd);
    }
    // A worker trapped in the driver still uses the descriptor. Closed, its number could be given
    // to the next radio, and the worker would then write to that one.
    if (released)
    {
        close(radio.fd);
    }
}

//===================================================================================
//===================================================================================
// Gives the radios to the kernel driver (ESP32 APFPV) or to Devourer (all other radio
// modes) and rewrites the descriptors the destination transport is initialized with:
// Devourer modes get the ports, ESP32 APFPV gets the netdevs of the same ports.
void LinuxTransportManager::Impl::handOver(TransportKind kind,
                                           gs::core::RXDescriptor& rx,
                                           gs::core::TXDescriptor& tx)
{
    if (kind == TransportKind::APFPV)
    {
        const std::vector<std::string>& ports = slots.ports();
        bindKernelDrivers(ports);
        rx.interfaces.clear();
        kernel_radios.clear();
        std::string tx_netdev;
        for (size_t i = 0; i < ports.size(); i++)
        {
            const auto radio = radioAtPort(ports[i]);
            const std::string netdev = radio ? netdevAtPort(ports[i]) : std::string{};
            if (netdev.empty())
            {
                LOGW("{} (USB port {}) has no network interface", slotLabel(i + 1), ports[i]);
                if (radio)
                {
                    refused.push_back({ports[i], radio->address});
                }
                continue;
            }
            rx.interfaces.push_back(netdev);
            kernel_radios.push_back({{ports[i], radio->address}, netdev});
            if (tx_interface == slotLabel(i + 1))
            {
                tx_netdev = netdev;
            }
        }
        tx.interface = !tx_netdev.empty() ? tx_netdev : rx.interfaces.empty() ? std::string{} : rx.interfaces[0];
    }
    else if (usesDevourer(kind))
    {
        releaseKernelDrivers(portsFor(kind));
        rx.interfaces = slots.ports();
        tx.interface = tx_interface;
    }
}

//===================================================================================
//===================================================================================
// Use a custom WFB key when supplied, otherwise the packaged PixelPilot default.
// The MT7612U firmware is copied next to that key by the build (gs/radio/CMakeLists.txt).
LinuxTransportManager::LinuxTransportManager() : m_impl(std::make_unique<Impl>())
{
    AndroidRawBroadcastTransport::setUsbLockDirectory("/tmp");
    AndroidRawBroadcastTransport::setMt7612uFirmwareDirectory("build/usb/mt7612u_firmware");
    gs::openipc::OpenIpcWfbTransport::setKeyPaths({"gs.key", "build/usb/gs.key"});
    // The playback of a recording has the screen for itself.
    const auto screen_is_taken = []() { return s_playbackManager != nullptr && s_playbackManager->status().active; };
    const auto show_rows = [screen_is_taken](bool planes)
    {
        return [screen_is_taken, planes](const AndroidAnalogTransport::Pixels& pixels, int width, int height, int rows)
        {
            if (!screen_is_taken())
            {
                s_decoder.addAnalogRows(pixels, width, height, rows, planes);
            }
        };
    };
    const auto show_picture = [screen_is_taken](bool planes)
    {
        return [screen_is_taken, planes](const AndroidAnalogTransport::Pixels& pixels, int width, int height, uint32_t number)
        {
            if (screen_is_taken())
            {
                return;
            }
            if (pixels)
            {
                s_decoder.publishAnalog(pixels, width, height, number, planes);
            }
            else
            {
                s_decoder.publishNoPicture();
            }
        };
    };
    m_impl->analog.setRowSink(show_rows(false));
    m_impl->analog.setFrameSink(show_picture(false));
    // Half the memory to move, and nothing to convert for the display and the encoder.
    m_impl->analog.setPlaneSinks({[]() { return s_decoder.prefersYuv(gs::YuvMatrix::Bt601, true); }, show_rows(true), show_picture(true)});
    // The stabilization and the calibration of a lens calculate with square pixels.
    m_impl->analog.setStretchedByDisplay([]() { return !gs::stabilization::isEnabled() && !gs::calibration::isActive(); });
    // Rockchip exposes its video encoder through MPP. The Pi uses V4L2.
    std::unique_ptr<gs::IVideoEncoder> encoder;
#ifdef GS_HAVE_ROCKCHIP_ENCODER
    encoder = gs::createRockchipH265Encoder();
#endif
    if (!encoder)
    {
        encoder = gs::createLinuxH264Encoder();
    }
    if (encoder)
    {
        m_impl->analog.setRecorder(std::make_unique<gs::openipc::PictureMp4Recorder>(std::move(encoder)));
    }
}

//===================================================================================
//===================================================================================
// Stop callbacks before destroying the objects they reference.
LinuxTransportManager::~LinuxTransportManager()
{
    shutdown();
}

//===================================================================================
//===================================================================================
// Stops the active transport and hands the radios back the way a mode switch does:
// Devourer stops each adapter and powers its chip down (card-disable). exitApp() runs
// this explicitly because it leaves through _Exit, where no destructor runs.
// A radio left powered by an exit that skipped this keeps its RF front end live, and
// its firmware stays flagged as running (REG_MCUFWDL BIT7). The next Init() then takes
// the "lightweight deinit" in rtl8812au_hw_reset, and on the RTL8812AU-VS 0bda:881a
// that reset used to drop the adapter off USB at every start after a clean GS exit.
void LinuxTransportManager::shutdown()
{
    std::lock_guard<std::mutex> radios_lock(m_radios_mutex);
    if (m_shut_down)
    {
        return;
    }
    m_shut_down = true;
    if (m_active_transport)
    {
        m_active_transport->deactivate();
    }
    m_impl->closeRadios();
}

//===================================================================================
//===================================================================================
// After a playback, which had the screen.
bool LinuxTransportManager::showLastAnalogPicture()
{
    return activeKind() == TransportKind::Analog && m_impl->analog.showLastPicture();
}

//===================================================================================
//===================================================================================
// Complete the USB handoff before the destination transport is initialized: Devourer
// must have released the radios before the kernel driver may bind them, and the
// destination's descriptors must name the radios the way that transport opens them.
bool LinuxTransportManager::prepareTransportSwitch(TransportKind, TransportKind to)
{
    m_impl->closeRadios();
    m_impl->handOver(to, m_rx_descriptor, m_tx_descriptor);
    return true;
}

//===================================================================================
//===================================================================================
// Lets radios in other ports fill the empty slots.
void LinuxTransportManager::takeNewRadios()
{
    m_impl->take_new_ports = true;
}

//===================================================================================
//===================================================================================
// Hand the radios to the mode, then, for Devourer modes, open them after activation sets the
// frame format and channel. A mode works without a radio too: it shows that none was found, and
// followRadios() opens the one that is plugged in later.
bool LinuxTransportManager::switchTransport(TransportKind kind)
{
    if (m_active_transport && kind == activeKind())
    {
        return true;
    }
    std::lock_guard<std::mutex> radios_lock(m_radios_mutex);
    if (m_shut_down)
    {
        return false;
    }
    const bool is_first_mode = m_active_transport == nullptr;
    if (!m_impl->ports_resolved)
    {
        m_impl->resolvePorts(m_rx_descriptor, m_tx_descriptor);
        s_isDual = m_impl->slots.ports().size() > 1;
    }
    if (is_first_mode)
    {
        // The first mode has no predecessor, so prepareTransportSwitch() does not run.
        m_impl->handOver(kind, m_rx_descriptor, m_tx_descriptor);
    }
    if (!TransportManagerBase::switchTransport(kind))
    {
        return false;
    }
    if (!usesDevourer(kind))
    {
        return true;
    }
    if (kind == TransportKind::RawBroadcast)
    {
        m_impl->raw.setTxPower(s_groundstation_config.txPower);
    }
    if (is_first_mode && udevIsBusy())
    {
        LOGI("udev is still setting up devices, the radios are opened after that");
        return true;
    }
    const std::vector<std::string> ports = m_impl->portsToOpen(kind);
    if (ports.empty())
    {
        LOGW("No supported USB radio found, waiting for one to be plugged in");
    }
    openRadios(ports);
    return true;
}

//===================================================================================
//===================================================================================
// Opens the radios at the given ports for the active Devourer mode.
// The usbfs node is looked up by port at every open: it changes whenever an adapter
// re-enumerates. The slot is pinned to the port so "RTL USB Adapter N" keeps its number when the
// other adapter is missing or fails to start. The modes with a driver of their own use one
// adapter: the first one that starts.
void LinuxTransportManager::openRadios(const std::vector<std::string>& ports)
{
    AndroidWifiScanTransport* const measuring = m_impl->measuringTransport(activeKind());
    for (const std::string& port : ports)
    {
        const auto radio = radioAtPort(port);
        if (!radio)
        {
            LOGE("No supported radio at USB port {}", port);
            continue;
        }
        const int fd = open(radio->path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0)
        {
            LOGE("Cannot open {}: {}", radio->path, strerror(errno));
            m_impl->refused.push_back({port, radio->address});
            continue;
        }
        const int slot = static_cast<int>(m_impl->slots.slotOf(port));
        const bool started = measuring != nullptr ? measuring->startUsbAdapter(fd, slot) :
            m_impl->raw.startUsbAdapter(fd, false, slot) ==
                AndroidRawBroadcastTransport::UsbAdapterStartResult::Started;
        if (!started)
        {
            close(fd);
            LOGE("Devourer could not claim {} (USB port {})", radio->path, port);
            m_impl->refused.push_back({port, radio->address});
            continue;
        }
        m_impl->descriptors.push_back({fd, port, radio->address, slot});
        LOGI("Devourer opened {} (USB port {})", radio->path, port);
        if (measuring != nullptr)
        {
            break;
        }
    }
}

//===================================================================================
//===================================================================================
// Compares the radios on the bus with the ones in use. The port and the address in sysfs tell all
// of it without touching a radio: a card that was pulled out is gone there, and one that was put
// back or enumerated again has a new address.
void LinuxTransportManager::followRadios()
{
    std::lock_guard<std::mutex> radios_lock(m_radios_mutex);
    if (m_shut_down || m_active_transport == nullptr)
    {
        return;
    }
    std::vector<UsbRadioAddress> present;
    for (const auto& radio : usbRadios())
    {
        present.push_back({radio.port, radio.address});
    }
    // A radio that left is a new one when it returns, even if it got the same address again.
    auto& refused = m_impl->refused;
    refused.erase(std::remove_if(refused.begin(), refused.end(), [&present](const UsbRadioAddress& radio)
    {
        return std::find(present.begin(), present.end(), radio) == present.end();
    }), refused.end());
    if (m_impl->slots.update(present))
    {
        const auto& ports = m_impl->slots.ports();
        for (size_t i = 0; i < ports.size(); i++)
        {
            LOGI("{}: USB port {}", slotLabel(i + 1), ports[i]);
        }
        s_isDual = ports.size() > 1;
    }
    m_impl->reportAdapters(activeKind());
    if (isReceptionPaused())
    {
        pauseRadios();
    }
    else if (activeKind() == TransportKind::APFPV)
    {
        followKernelRadios();
    }
    else if (usesDevourer(activeKind()))
    {
        followDevourerRadios();
        if (activeKind() == TransportKind::RawBroadcast)
        {
            m_impl->forgetEmptySlots();
        }
    }
}

//===================================================================================
//===================================================================================
// Closes the radios as if they were unplugged. After the pause followRadios() finds them again. ESP32 APFPV has none open:
// it keeps its Wi-Fi connection and pauses by itself.
void LinuxTransportManager::pauseRadios()
{
    if (!m_impl->descriptors.empty())
    {
        m_impl->closeRadios();
    }
}

//===================================================================================
//===================================================================================
// Closes the radios that left the bus or stopped working and opens the ones that came, while the
// mode and the other radio go on.
void LinuxTransportManager::followDevourerRadios()
{
    const TransportKind kind = activeKind();
    auto& open_radios = m_impl->descriptors;
    for (size_t i = 0; i < open_radios.size();)
    {
        const Impl::OpenRadio open_radio = open_radios[i];
        const auto radio = radioAtPort(open_radio.port);
        bool close_it = !radio || radio->address != open_radio.address;
        if (close_it)
        {
            LOGW("The radio at USB port {} was unplugged", open_radio.port);
        }
        else if (static_cast<int>(m_impl->slots.slotOf(open_radio.port)) != open_radio.slot)
        {
            // It opens again with its new number: the TX power belongs to that.
            close_it = true;
        }
        else if (!m_impl->isRunning(kind, open_radio))
        {
            close_it = true;
        }
        else if (needsSamples(kind))
        {
            // These modes open any radio when there is no suitable one, to say what is wrong with
            // it. A suitable one replaces it, and the one chosen in the menu replaces any other.
            const auto better = radioAtPort(m_impl->portsFor(kind).front());
            close_it = better && better->port != open_radio.port &&
                       (!radio->gives_samples || m_impl->isChosen(kind, better->port)) && better->gives_samples && m_impl->slots.isSettled({better->port, better->address}) &&
                       !m_impl->isRefused({better->port, better->address});
        }
        if (!close_it)
        {
            i++;
            continue;
        }
        open_radios.erase(open_radios.begin() + static_cast<std::ptrdiff_t>(i));
        m_impl->closeRadio(kind, open_radio);
    }

    std::vector<std::string> ports = m_impl->portsToOpen(kind);
    ports.erase(std::remove_if(ports.begin(), ports.end(), [this](const std::string& port)
    {
        const auto radio = radioAtPort(port);
        return !radio || !m_impl->slots.isSettled({port, radio->address});
    }), ports.end());
    if (ports.empty() || udevIsBusy())
    {
        return;
    }
    // All radios of the mode, also the open ones: the blacklist is written anew for them. The
    // open ones are bound to usbfs and stay as they are.
    releaseKernelDrivers(m_impl->portsFor(kind));
    openRadios(ports);
}

//===================================================================================
//===================================================================================
// Gives ESP32 APFPV the network interfaces of the radios that are there now. That ends its
// connection, so it does not happen while the radio in use is there.
void LinuxTransportManager::followKernelRadios()
{
    // A new name counts as a new radio: udev renames an interface some time after the driver made it.
    const auto is_present = [](const Impl::KernelRadio& known)
    {
        const auto radio = radioAtPort(known.radio.port);
        return radio && radio->address == known.radio.address && netdevAtPort(known.radio.port) == known.netdev;
    };
    const auto& known_radios = m_impl->kernel_radios;
    const std::string used = m_impl->apfpv.interfaceInUse();
    bool changed = false;
    bool connection_lost = false;
    for (const auto& known : known_radios)
    {
        if (is_present(known))
        {
            if (known.netdev == used)
            {
                return;
            }
        }
        else
        {
            changed = true;
            connection_lost |= known.netdev == used;
        }
    }
    for (const auto& port : m_impl->slots.ports())
    {
        const auto radio = radioAtPort(port);
        if (!radio)
        {
            continue;
        }
        const UsbRadioAddress address{port, radio->address};
        // A refused one had no network interface. It may have got it later.
        changed |= m_impl->slots.isSettled(address) && (!m_impl->isRefused(address) || !netdevAtPort(port).empty()) &&
                   std::none_of(known_radios.begin(), known_radios.end(), [&address](const Impl::KernelRadio& known)
        {
            return known.radio == address;
        });
    }
    if (!changed || udevIsBusy())
    {
        return;
    }
    LOGI("The USB radios changed");
    m_impl->handOver(TransportKind::APFPV, m_rx_descriptor, m_tx_descriptor);
    m_impl->apfpv.changeInterfaces(m_rx_descriptor, m_tx_descriptor, connection_lost);
}

//===================================================================================
//===================================================================================
// Routes serial input to the OpenIPC uplink while its radio mode owns the adapter.
void LinuxTransportManager::forwardTelemetry()
{
    auto* link = dynamic_cast<gs::openipc::OpenIpcTransportBase*>(m_active_transport);
    uint8_t bytes[gs::openipc::OpenIpcWfbLink::kMaxTelemetryPayload];
    for (int i = 0; link && i < 8 && g_serialTelemetry->hasInput(); ++i)
    {
        const int n = g_serialTelemetry->read(bytes, sizeof(bytes));
        if (n <= 0)
        {
            break;
        }
        link->sendTelemetryUplink(bytes, n);
    }
}

//===================================================================================
//===================================================================================
// Supply the live OpenIPC, analog or Walksnail Avatar reception to the shared overlay.
void LinuxTransportManager::populateRadioOverlay(gs::imgui::TopOverlayData& input) const
{
    if (const auto* link = dynamic_cast<const gs::openipc::OpenIpcTransportBase*>(m_active_transport))
    {
        input.external_link_chips = link->overlayChips();
        input.external_video_quality = link->videoQuality();
    }
    else if (m_active_transport == &m_impl->analog)
    {
        input.external_link_chips = m_impl->analog.overlayChips();
        input.external_video_quality = m_impl->analog.videoQuality();
    }
    else if (m_active_transport == &m_impl->avatar)
    {
        input.external_link_chips = m_impl->avatar.overlayChips();
        input.external_video_quality = m_impl->avatar.videoQuality();
        input.air_record = gs::avatar::vtxReport().recording;
    }
}

//===================================================================================
//===================================================================================
// Resolve the radio, station, scan, spectrum, analog, Walksnail Avatar or test backend for a menu selection.
gs::core::ITransport& LinuxTransportManager::resolveTransport(TransportKind kind)
{
    switch (kind)
    {
    case TransportKind::APFPV: return m_impl->apfpv;
    case TransportKind::TestTransport: return m_impl->test;
    case TransportKind::WifiChannelScan: return m_impl->scan;
    case TransportKind::Spectrum: return m_impl->spectrum;
    case TransportKind::Analog: return m_impl->analog;
    case TransportKind::Avatar: return m_impl->avatar;
    case TransportKind::OpenIpcWfb: return m_impl->wfb;
    case TransportKind::OpenIpcApfpv: return m_impl->station;
    default: return m_impl->raw;
    }
}

//===================================================================================
//===================================================================================
// Resolve a read-only transport using the same mode mapping.
const gs::core::ITransport& LinuxTransportManager::resolveTransport(TransportKind kind) const
{
    return const_cast<LinuxTransportManager*>(this)->resolveTransport(kind);
}

//===================================================================================
//===================================================================================
// Report whether a transport has been configured.
bool LinuxTransportManager::isTransportInitialized(TransportKind kind) const
{
    return m_impl->initialized.at(static_cast<size_t>(kind));
}

//===================================================================================
//===================================================================================
// Track initialization across mode changes.
void LinuxTransportManager::setTransportInitialized(TransportKind kind, bool initialized)
{
    m_impl->initialized.at(static_cast<size_t>(kind)) = initialized;
}

//===================================================================================
//===================================================================================
// Return the process-wide transport manager.
LinuxTransportManager& getLinuxTransportManager()
{
    static LinuxTransportManager manager;
    return manager;
}
