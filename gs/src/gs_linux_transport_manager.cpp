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

#include "android_spectrum_transport.h"
#include "android_wifi_scan_transport.h"
#include "gs_linux_startup.h"
#include "gs_runtime_core.h"
#include "gs_shared_runtime.h"
#include "gs_test_transport.h"
#include "ISerialTelemetry.h"
#include "linux_apfpv_transport.h"
#include "Log.h"
#include "openipc_apfpv_transport.h"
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
    std::string netdev;
    unsigned address = 0;
    // RTL8822B, the only chip the Spectrum mode can measure with.
    bool measures_spectrum = false;
};

const fs::path kUsbDevices = "/sys/bus/usb/devices";
// Runtime modprobe configuration (tmpfs: a reboot restores normal driver loading).
const fs::path kModprobeBlacklist = "/run/modprobe.d/esp32camfpv-devourer.conf";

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
// Reads the current usbfs node and kernel netdev of a supported radio at a sysfs port.
std::optional<UsbRadio> radioAtPort(const std::string& port)
{
    static constexpr uint32_t ids[] =
    {
#include "rtl_usb_ids.inc"
    };
    static constexpr uint32_t rtl8822b_ids[] =
    {
#include "rtl8822b_usb_ids.inc"
    };
    const fs::path device = kUsbDevices / port;
    unsigned vendor, product, bus, address;
    if (!(std::ifstream(device / "idVendor") >> std::hex >> vendor) ||
        !(std::ifstream(device / "idProduct") >> std::hex >> product) ||
        std::find(std::begin(ids), std::end(ids), (vendor << 16) | product) == std::end(ids) ||
        !(std::ifstream(device / "busnum") >> bus) || !(std::ifstream(device / "devnum") >> address))
    {
        return std::nullopt;
    }
    UsbRadio radio{port, fmt::format("/dev/bus/usb/{:03}/{:03}", bus, address), {}, address};
    radio.measures_spectrum = std::find(std::begin(rtl8822b_ids), std::end(rtl8822b_ids), (vendor << 16) | product) !=
                              std::end(rtl8822b_ids);
    std::error_code ec;
    for (const auto& interface : usbInterfaces(port))
    {
        for (const auto& net : fs::directory_iterator(interface / "net", ec))
        {
            radio.netdev = net.path().filename();
            break;
        }
        if (!radio.netdev.empty())
        {
            break;
        }
    }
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
        if (name == radio.port || name == radio.path || (!radio.netdev.empty() && name == radio.netdev))
        {
            return radio.port;
        }
    }
    return {};
}

//===================================================================================
//===================================================================================
// Reports whether a mode drives the radios through Devourer rather than the kernel.
bool usesDevourer(TransportKind kind)
{
    return kind == TransportKind::RawBroadcast || gs::core::isMeasurementTransportKind(kind) ||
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
    gs::openipc::OpenIpcWfbTransport wfb{raw};
    gs::openipc::OpenIpcApfpvTransport station{raw};
    std::array<bool, static_cast<size_t>(TransportKind::Count)> initialized = {};
    // One usbfs descriptor per started adapter, with the port and address it opened.
    struct OpenRadio
    {
        int fd;
        std::string port;
        unsigned address;
    };
    std::vector<OpenRadio> descriptors;
    // USB ports of the selected radios; index + 1 is the "RTL USB Adapter" number.
    std::vector<std::string> ports;
    // The TX radio as configured (port, or an "RTL USB Adapter N" label), and its slot.
    std::string tx_interface;
    size_t tx_slot = 0;
    bool ports_resolved = false;

    // Stops Devourer and closes the descriptors. An adapter that left the bus while
    // Devourer powered it down is waited for, so the next mode opens it at its port.
    void closeRadios()
    {
        raw.stopUsbAdapter();
        scan.stopUsbAdapter();
        spectrum.stopUsbAdapter();
        std::vector<OpenRadio> detached;
        for (const auto& radio : descriptors)
        {
            if (!usbDeviceResponds(radio.fd))
            {
                detached.push_back(radio);
            }
            close(radio.fd);
        }
        descriptors.clear();
        for (const auto& radio : detached)
        {
            waitForReenumeration(radio.port, radio.address);
        }
    }

    void resolvePorts(const gs::core::RXDescriptor& rx, const gs::core::TXDescriptor& tx);
    std::vector<std::string> portsFor(TransportKind kind) const;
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
    for (const auto& name : rx.interfaces)
    {
        const std::string port = radioPort(name, radios);
        if (port.empty())
        {
            LOGW("RX interface {} is not a supported USB radio", name);
        }
        else if (ports.size() < 2 && std::find(ports.begin(), ports.end(), port) == ports.end())
        {
            ports.push_back(port);
        }
    }
    const std::string tx_port = radioPort(tx.interface, radios);
    const auto it = std::find(ports.begin(), ports.end(), tx_port);
    tx_slot = it != ports.end() ? static_cast<size_t>(it - ports.begin()) + 1 : 0;
    tx_interface = tx_slot != 0 ? tx_port : tx.interface;
    for (size_t i = 0; i < ports.size(); i++)
    {
        LOGI("RTL USB Adapter {}: USB port {}", i + 1, ports[i]);
    }
    ports_resolved = true;
}

//===================================================================================
//===================================================================================
// USB ports a mode may open, the preferred one first. The spectrum needs an RTL8822B. That may
// be an adapter the other modes do not use: they take the first two, and a ground station with
// two good receivers has its RTL8822B as the third.
std::vector<std::string> LinuxTransportManager::Impl::portsFor(TransportKind kind) const
{
    std::vector<std::string> usable = ports;
    if (kind != TransportKind::Spectrum)
    {
        return usable;
    }
    const auto measures = [](const std::string& port)
    {
        const auto radio = radioAtPort(port);
        return radio && radio->measures_spectrum;
    };
    if (std::none_of(usable.begin(), usable.end(), measures))
    {
        for (const auto& radio : usbRadios())
        {
            if (radio.measures_spectrum)
            {
                usable.push_back(radio.port);
                break;
            }
        }
    }
    std::stable_partition(usable.begin(), usable.end(), measures);
    return usable;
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
        bindKernelDrivers(ports);
        rx.interfaces.clear();
        std::string tx_netdev;
        for (size_t i = 0; i < ports.size(); i++)
        {
            const auto radio = radioAtPort(ports[i]);
            if (!radio || radio->netdev.empty())
            {
                LOGW("RTL USB Adapter {} (USB port {}) has no network interface", i + 1, ports[i]);
                continue;
            }
            rx.interfaces.push_back(radio->netdev);
            const std::string label = "RTL USB Adapter " + std::to_string(i + 1);
            if (i + 1 == tx_slot || tx_interface == label)
            {
                tx_netdev = radio->netdev;
            }
        }
        tx.interface = !tx_netdev.empty() ? tx_netdev : rx.interfaces.empty() ? std::string{} : rx.interfaces[0];
    }
    else if (usesDevourer(kind))
    {
        releaseKernelDrivers(portsFor(kind));
        rx.interfaces = ports;
        tx.interface = tx_interface;
    }
}

//===================================================================================
//===================================================================================
// Use a custom WFB key when supplied, otherwise the packaged PixelPilot default.
LinuxTransportManager::LinuxTransportManager() : m_impl(std::make_unique<Impl>())
{
    AndroidRawBroadcastTransport::setUsbLockDirectory("/tmp");
    gs::openipc::OpenIpcWfbTransport::setKeyPath(fs::exists("gs.key") ? "gs.key" : "build/usb/gs.key");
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
// Hand the radios to the mode, then, for Devourer modes, open each selected USB port
// after activation sets the frame format and channel.
bool LinuxTransportManager::switchTransport(TransportKind kind)
{
    if (m_active_transport && kind == activeKind())
    {
        return true;
    }
    if (!m_impl->ports_resolved)
    {
        m_impl->resolvePorts(m_rx_descriptor, m_tx_descriptor);
    }
    if (!m_active_transport)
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
    // The usbfs node is looked up by port at every open: it changes whenever an
    // adapter re-enumerates. The slot is pinned to the port so "RTL USB Adapter N"
    // keeps its number when the other adapter is missing or fails to start.
    // The measuring modes use one adapter: the first one that starts.
    AndroidWifiScanTransport* const measuring = kind == TransportKind::WifiChannelScan ? &m_impl->scan :
        kind == TransportKind::Spectrum ? &m_impl->spectrum : nullptr;
    const std::vector<std::string> ports = m_impl->portsFor(kind);
    for (size_t i = 0; i < ports.size(); i++)
    {
        const auto radio = radioAtPort(ports[i]);
        if (!radio)
        {
            LOGE("No supported radio at USB port {}", ports[i]);
            continue;
        }
        const int fd = open(radio->path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0)
        {
            LOGE("Cannot open {}: {}", radio->path, strerror(errno));
            continue;
        }
        const bool started = measuring != nullptr ? measuring->startUsbAdapter(fd) :
            m_impl->raw.startUsbAdapter(fd, false, static_cast<int>(i + 1)) ==
                AndroidRawBroadcastTransport::UsbAdapterStartResult::Started;
        if (!started)
        {
            close(fd);
            LOGE("Devourer could not claim {} (USB port {})", radio->path, ports[i]);
            continue;
        }
        m_impl->descriptors.push_back({fd, ports[i], radio->address});
        LOGI("Devourer opened {} (USB port {})", radio->path, ports[i]);
        if (measuring != nullptr)
        {
            break;
        }
    }
    return !m_impl->descriptors.empty();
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
// Supply the live OpenIPC radio and decoder measurements to the shared overlay.
void LinuxTransportManager::populateRadioOverlay(gs::imgui::TopOverlayData& input) const
{
    if (const auto* link = dynamic_cast<const gs::openipc::OpenIpcTransportBase*>(m_active_transport))
    {
        input.external_link_chips = link->overlayChips();
        input.external_video_quality = link->videoQuality();
    }
}

//===================================================================================
//===================================================================================
// Resolve the radio, station, scan, spectrum or test backend for a menu selection.
gs::core::ITransport& LinuxTransportManager::resolveTransport(TransportKind kind)
{
    switch (kind)
    {
    case TransportKind::APFPV: return m_impl->apfpv;
    case TransportKind::TestTransport: return m_impl->test;
    case TransportKind::WifiChannelScan: return m_impl->scan;
    case TransportKind::Spectrum: return m_impl->spectrum;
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
