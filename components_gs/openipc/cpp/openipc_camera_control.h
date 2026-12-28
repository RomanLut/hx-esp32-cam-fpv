#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "gs_openipc_config.h"

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// Video settings of an OpenIPC camera, on a worker thread so the menu never waits for
// the camera. Values are read from majestic's web API (GET /api/v1/config.json with
// Basic auth as root). Changes go to POST /api/v1/config (OpenIpcCameraApi::Majestic),
// or on APFPV firmware to air_man_ap's video modes and the web UI's flip page. The
// bytes travel through exchange (the tunnel TCP client in WFB-ng mode, the station's
// TCP client in APFPV mode); the class only builds requests and reads replies. While
// asked to (pollTemperature), the idle worker also reads the chip temperature from
// majestic's /metrics every few seconds. The radio settings of wfb-ng firmware (STBC,
// LDPC) are on a page of the camera's web UI (wfb.cgi): the camera uses them after a
// restart, which this class can also ask for.
class OpenIpcCameraControl
{
public:
    // majestic's web server.
    static constexpr uint16_t kWebPort = 80;
    // air_man_ap's command port on APFPV firmware (one text command per connection).
    static constexpr uint16_t kAirManPort = 12355;

    // Sends one request to the camera's port and returns its whole reply; false with
    // error when the camera did not answer. Must give up soon after cancel turns true.
    using Exchange = std::function<bool(uint16_t port,
                                        const std::string& request,
                                        std::string& reply,
                                        const std::atomic<bool>* cancel,
                                        std::string& error)>;

    OpenIpcCameraControl(OpenIpcCameraApi api, Exchange exchange);
    ~OpenIpcCameraControl();

    // Reads the settings, trying the passwords in order (the first that works is kept).
    void load(const std::vector<std::string>& passwords);
    // Reads the settings with a password the user entered.
    void tryPassword(const std::string& password);
    // Changes one setting and reads the settings back; ignored before they were loaded
    // and for a setting or value the camera's API does not take.
    void apply(OpenIpcCameraSetting setting, const std::string& value);
    // Reads the radio settings (Majestic API); ignored before the settings were loaded.
    void loadRadio();
    // Restarts the camera and waits until it answers again (Majestic API).
    void restart();
    // The session ended or the camera changed: drops queued work, aborts the request
    // in flight and forgets the values (state Idle).
    void reset();
    OpenIpcCameraSettings settings() const;
    // Called by the UI thread while the camera can answer (video arrives): the worker
    // reads the temperature when idle, at most every kTemperaturePeriodMs.
    void pollTemperature();
    // Camera chip temperature in C from the last read, 0 when unknown or older than
    // kTemperatureFreshMs.
    int temperature() const;
    // node_hwmon_temp_celsius of majestic's /metrics text; false when missing.
    static bool parseTemperature(const std::string& metrics, int& celsius);
    // Seconds since the camera started, from the same text; false when missing.
    static bool parseUptime(const std::string& metrics, int64_t& seconds);
    // STBC and LDPC switches of the web UI's wfb.cgi page; false when it has none.
    static bool parseRadio(const std::string& page, OpenIpcCameraValues& values);

    // Value at a dotted path ("video0.size") of a JSON document: strings unescaped,
    // numbers and literals as written. False when the path is missing.
    static bool findJsonValue(const std::string& json, const std::string& path, std::string& value);
    // The video settings in majestic's config.json.
    static bool parseValues(const std::string& json, OpenIpcCameraValues& values);
    // POST body for one setting ({"video0":{"fps":60}}), empty for an invalid value and
    // for the APFPV and radio settings.
    static std::string settingJson(OpenIpcCameraSetting setting, const std::string& value);
    // The setting and value can be applied to a camera with these settings.
    static bool accepts(const OpenIpcCameraSettings& settings, OpenIpcCameraSetting setting, const std::string& value);
    // air_man_ap command that sets a video mode, empty for a mode it cannot quote.
    static std::string videoModeCommand(const std::string& mode);
    // Non-empty lines of a text reply, without surrounding white space.
    static std::vector<std::string> replyLines(const std::string& reply);
    static std::string buildRequest(const std::string& method,
                                    const std::string& path,
                                    const std::string& password,
                                    const std::string& body);
    // Status code and body of an HTTP reply (body cut to Content-Length when given).
    static bool parseResponse(const std::string& reply, int& status, std::string& body);
    // The reply's headers and Content-Length bytes of body have arrived.
    static bool responseComplete(const std::string& reply);
    static std::string base64(const std::string& text);

private:
    //===================================================================================
    //===================================================================================
    // One queued job of the worker.
    struct Command
    {
        //===================================================================================
        //===================================================================================
        // What the job does.
        enum class Kind
        {
            Load,
            Apply,
            LoadRadio,
            Restart,
        };
        Kind kind = Kind::Load;
        std::vector<std::string> passwords;
        // The password came from the user (a failure says "Wrong password").
        bool entered = false;
        OpenIpcCameraSetting setting = OpenIpcCameraSetting::Size;
        std::string value;
    };

    void enqueue(Command command);
    void run();
    void runLoad(const Command& command, uint64_t generation);
    void runApply(const Command& command, uint64_t generation);
    void runLoadRadio(uint64_t generation);
    void runRestart(uint64_t generation);
    // Reads the wfb.cgi page into settings (radio state, values, restart_needed); the
    // HTTP status, 0 without a reply.
    int readRadio(OpenIpcCameraSettings& settings, uint64_t generation);
    // The camera's uptime from /metrics.
    enum class UptimeReply
    {
        NoReply,
        Unknown,    // the camera answers, but tells no uptime
        Known
    };
    UptimeReply readUptime(int64_t& seconds);
    // APFPV: reads air_man_ap's video modes and the current one into settings.
    void loadVideoModes(OpenIpcCameraSettings& settings);
    // Sends the change of command; the HTTP status (200 also for an air_man_ap command
    // the camera applied), 0 without a reply, -1 when the camera refused it.
    int sendChange(const Command& command, const std::string& password, std::string& error);
    // Reads the settings after a change into settings; true when the changed value
    // arrived (APFPV firmware applies a change by restarting majestic, so it is read a
    // few times). False in read_ok when nothing could be read.
    bool readBack(const Command& command, OpenIpcCameraSettings& settings, bool& read_ok);
    // APFPV: the mode air_man_ap reports as current when it is one of modes, else empty.
    std::string currentVideoMode(const std::vector<std::string>& modes);
    // Waits, returning false at once when the job is cancelled.
    bool pause(int milliseconds);
    // Sends one request; returns the HTTP status, 0 when the camera did not answer.
    int request(const std::string& method,
                const std::string& path,
                const std::string& password,
                const std::string& body,
                std::string& response_body,
                std::string& error);
    // Replaces the settings shown unless reset() came in meanwhile.
    void publish(uint64_t generation, const OpenIpcCameraSettings& settings);
    // Reads the temperature once (worker, no job running).
    void runTemperature(uint64_t generation);
    // Starts the worker if needed (m_mutex held).
    void startWorkerLocked();

    const OpenIpcCameraApi m_api;
    Exchange m_exchange;
    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<Command> m_commands;
    OpenIpcCameraSettings m_settings;
    // Bumped by reset(): results of older jobs are dropped.
    uint64_t m_generation = 0;
    std::atomic<bool> m_cancel{false};
    bool m_stop = false;
    std::thread m_thread;
    // The radio settings the camera transmits with: those of its file when it started, or
    // when they were read first. Only a restart (seen by its uptime) replaces them.
    bool m_radio_known = false;
    bool m_radio_stbc = false;
    bool m_radio_ldpc = false;
    // The camera's uptime at the last radio read and when that was, -1: unknown.
    int64_t m_uptime_s = -1;
    int64_t m_uptime_ms = 0;
    // Temperature reads are due (pollTemperature) and when the last one started.
    bool m_temperature_wanted = false;
    int64_t m_temperature_poll_ms = 0;
    std::atomic<int> m_temperature_c{0};
    std::atomic<int64_t> m_temperature_ms{0};
};

}
