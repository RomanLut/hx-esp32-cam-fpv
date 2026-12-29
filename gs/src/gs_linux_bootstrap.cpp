#include "gs_linux_bootstrap.h"
#include "gs_linux_gpu_clock.h"
#include "gs_linux_log_limit.h"

#include <cstdlib>
#include <random>
#include <string>

#include "avi.h"
#include "Log.h"
#include "PI_HAL.h"
#include "crc.h"
#include "gpio_buttons.h"
#include "gs_recordings_storage.h"
#include "gs_linux_runtime.h"
#include "main.h"
#include "gs_linux_runtime_loop.h"
#include "gs_linux_startup.h"
#include "gs_linux_transport_manager.h"
#include "gs_runtime_config.h"
#include "gs_runtime_core.h"
#include "gs_runtime_state.h"
#include "gs_udp_broadcast.h"
#include "utils/utils.h"
#include "../../components_gs/mcp/gs_mcp_server.h"

namespace
{

//===================================================================================
//===================================================================================
// Prints command-line usage help to stdout and returns 0.
int printLinuxHelp()
{
    printf("gs -option val -option val\n");
    printf("-rx <rx_interface1> <rx_interface2>, USB ports (5-1.2), USB paths or network names, default: auto\n");
    printf("-tx <tx_interface>, f.e. 5-1.2 or wlan1 default: first rx interface\n");
    printf("-p <gd_ip>, default: disabled\n");
    printf("-ch <wifi_channel>, default: 7\n");
    printf("-w <width>, default: GS Display -> Screen -> Video Mode (1280)\n");
    printf("-h <height>, default: GS Display -> Screen -> Video Mode (720)\n");
    printf("-fullscreen <1/0>, default: 1\n");
    printf("-vsync <1/0>, default: 1\n");
    printf("-sm <1/0>, legacy option, ignored by Devourer\n");
    printf("-serial <serial_port>, serial port for telemetry, default:");
    printf(isRadxaZero3() ? "/dev/ttyUSB0(if exists), /dev/ttyS3" : "/dev/ttyUSB0(if exists), /dev/serial0");
    printf("\n");
    LOGI("-test starts the local MJPEG test stream without a radio");
    printf("-help\n");
    return 0;
}

//===================================================================================
//===================================================================================
// Parses command-line arguments and applies them to rx/tx descriptors and config.
void parseLinuxArgs(int argc,
                      const char* argv[],
                      gs::core::RXDescriptor& rx_descriptor,
                      gs::core::TXDescriptor& tx_descriptor,
                      Ground2Air_Config_Packet& config)
{
    for (int i = 1; i < argc; ++i)
    {
        auto temp = std::string(argv[i]);
        auto next = i != argc - 1 ? std::string(argv[i + 1]) : std::string("");
        auto check_argval = [&next](std::string arg_name)
        {
            if (next.empty())
            {
                std::string er = std::string("Please provide correct argument for -") + arg_name;
                LOGE(er);
                throw er;
            }
        };

        auto check_argval_int = [&next](std::string arg_name)
        {
            if (next.empty())
            {
                std::string er = std::string("Please provide correct argument for -") + arg_name;
                LOGE(er);
                throw er;
            }
            try
            {
                std::stoi(next);
            }
            catch (std::invalid_argument&)
            {
                std::string er = std::string("Please provide correct argument for -") + arg_name;
                LOGE(er);
                throw er;
            }
        };

        if (temp == "-test")
        {
            s_groundstation_config.transportKind = gs::core::TransportKind::TestTransport;
        }
        else if (temp == "-tx")
        {
            check_argval("tx");
            tx_descriptor.interface = next;
            i++;
        }
        else if (temp == "-serial")
        {
            check_argval("serial");
            serialPortName = next;
            i++;
        }
        else if (temp == "-p")
        {
            check_argval_int("port");
            g_gsUDPBroadcast->init(std::string("127.0.0.1"), std::stoi(next));
            i++;
        }
        else if (temp == "-rx")
        {
            rx_descriptor.interfaces.clear();
        }
        else if (temp == "-ch")
        {
            check_argval_int("ch");
            s_groundstation_config.wifi_channel = std::stoi(next);
            config.dataChannel.wifi_channel = s_groundstation_config.wifi_channel;
            i++;
        }
        else if (temp == "-w")
        {
            check_argval_int("w");
            s_hal->set_width(std::stoi(next));
            i++;
        }
        else if (temp == "-h")
        {
            check_argval_int("h");
            s_hal->set_height(std::stoi(next));
            i++;
        }
        else if (temp == "-fullscreen")
        {
            check_argval_int("fullscreen");
            s_hal->set_fullscreen(std::stoi(next) > 0);
            i++;
        }
        else if (temp == "-vsync")
        {
            check_argval_int("vsync");
            s_groundstation_config.vsync = std::stoi(next) > 0;
            i++;
        }
        else if (temp == "-sm")
        {
            check_argval_int("sm");
            rx_descriptor.skip_mon_mode_cfg = std::stoi(next) > 0;
            i++;
        }
        else if (temp == "-help")
        {
            throw printLinuxHelp();
        }
        else
        {
            rx_descriptor.interfaces.push_back(temp);
        }
    }
}

//===================================================================================
//===================================================================================
// Resolves interfaces, applies settings, and initializes HAL, transport, and storage.
// Returns 1 on success, 0 or -1 on failure.
int initializeLinuxConfig(gs::core::RXDescriptor& rx_descriptor,
                            gs::core::TXDescriptor& tx_descriptor,
                            Ground2Air_Config_Packet& config)
{
    if ((rx_descriptor.interfaces.size() == 1) && (rx_descriptor.interfaces[0] == "auto"))
    {
        // Without a radio the GS starts too, and uses the one that is plugged in later.
        findLinuxRXInterfaces(rx_descriptor);
        getLinuxTransportManager().takeNewRadios();
    }

    s_groundstation_config.txInterface = s_settingsStorage["gs"]["tx_interface"];
    if (s_groundstation_config.txInterface.empty())
    {
        s_groundstation_config.txInterface = "auto";
    }

    if (tx_descriptor.interface == "auto")
    {
        bool found = false;
        for (const std::string& rx_interface : rx_descriptor.interfaces)
        {
            if (rx_interface == s_groundstation_config.txInterface)
            {
                tx_descriptor.interface = s_groundstation_config.txInterface;
                found = true;
                break;
            }
        }
        if (s_groundstation_config.txInterface.rfind("RTL USB Adapter ", 0) == 0)
        {
            tx_descriptor.interface = s_groundstation_config.txInterface;
            found = true;
        }
        if (!found && !rx_descriptor.interfaces.empty())
        {
            tx_descriptor.interface = rx_descriptor.interfaces[0];
        }
        LOGI("Using TX interface {}", tx_descriptor.interface);
    }

    s_runtimeCore.session.setConfigPacket(config);

    rx_descriptor.coding_k = config.dataChannel.fec_codec_k;
    rx_descriptor.coding_n = FEC_N;
    rx_descriptor.mtu = AIR2GROUND_MAX_MTU;

    tx_descriptor.coding_k = 2;
    tx_descriptor.coding_n = 3;
    tx_descriptor.mtu = GROUND2AIR_MAX_MTU;

    // Honor the persisted s_groundstation_config.telemetryUart selection.
    // A non-empty serialPortName from the command line is treated as an explicit
    // override of the saved setting for this run.
    if (!serialPortName.empty())
    {
        s_groundstation_config.telemetryUart = serialPortName;
    }
    applySelectedTelemetryUart();

#ifndef WRITE_RAW_MJPEG_STREAM
    if (!prepAviBuffers())
    {
        LOGE("No memory for the index of recordings, ESP32 and Analog recording is off");
    }
#endif

    s_recordingsStorage->refreshGroundStorageStatus();
    s_hal->set_vsync(s_groundstation_config.vsync, false);

    if (!s_hal->init())
    {
        return -1;
    }

    if (!getLinuxTransportManager().init(s_groundstation_config.transportKind, rx_descriptor, tx_descriptor))
    {
        return -1;
    }

    if (!gs::core::isOpenIpcTransportKind(s_groundstation_config.transportKind))
    {
        performAirUnpair(s_groundstation_config.deviceId, *s_transport);
        s_transport->setChannel(s_groundstation_config.wifi_channel);
        s_transport->setTxPower(s_groundstation_config.txPower);
    }

    return 1;
}

} // namespace

//===================================================================================
//===================================================================================
// Entry point for the Linux ground station: loads settings, parses args,
// initializes single-instance ownership first, then starts MCP, hardware, transport, and the runtime loop.
int runLinuxBootstrap(int argc, const char* argv[])
{
    if (!ensureLinuxSingleInstance())
    {
        return EXIT_FAILURE;
    }

    std::atexit(cleanupLinuxSingleInstancePidFile);
    // Here too: a GS that ends early is started again and again, with the same log.
    limitLinuxLogSize();
    // Only the owning instance changes the GPU clock; exitApp() restores it.
    gs::linux_gpu_clock::lockToMaximum();
    gs::mcp::GsMcpServer::instance().start();
    struct GsMcpServerStopScope
    {
        ~GsMcpServerStopScope()
        {
            gs::mcp::GsMcpServer::instance().stop();
        }
    } mcp_server_stop_scope;

    init_crc8_table();
    std::srand(static_cast<unsigned int>(std::time(0)));

    gs::core::RXDescriptor rx_descriptor;
    rx_descriptor.interfaces = {"auto"};

    gs::core::TXDescriptor tx_descriptor;
    tx_descriptor.interface = "auto";

    s_hal.reset(new PI_HAL());

    const uint16_t gs_device_id = generateLinuxDeviceId();
    loadSharedSettings(gs_device_id);
    printf("gs_device_id: 0x%04x\n", s_groundstation_config.deviceId);

    s_settingsStorage.loadGround2AirConfig();
    Ground2Air_Config_Packet config = s_runtimeCore.session.copyConfigPacket();

    // Video Mode from the Screen menu; -w / -h override it for this run.
    s_hal->set_width(s_groundstation_config.videoModeWidth);
    s_hal->set_height(s_groundstation_config.videoModeHeight);
    s_hal->set_refresh_rate(s_groundstation_config.videoModeRefreshHz);

    try
    {
        parseLinuxArgs(argc, argv, rx_descriptor, tx_descriptor, config);
    }
    catch (int code)
    {
        return code;
    }

    const int init_result = initializeLinuxConfig(rx_descriptor, tx_descriptor, config);
    if (init_result <= 0)
    {
        return init_result;
    }

    gpio_buttons_start();
    const int result = runLinuxRuntimeLoop((char**)argv);
    gpio_buttons_stop();
    s_hal->shutdown();
    return result;
}
