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
// TCP client in APFPV mode); the class only builds requests and reads replies.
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
    // The session ended or the camera changed: drops queued work, aborts the request
    // in flight and forgets the values (state Idle).
    void reset();
    OpenIpcCameraSettings settings() const;

    // Value at a dotted path ("video0.size") of a JSON document: strings unescaped,
    // numbers and literals as written. False when the path is missing.
    static bool findJsonValue(const std::string& json, const std::string& path, std::string& value);
    // The video settings in majestic's config.json.
    static bool parseValues(const std::string& json, OpenIpcCameraValues& values);
    // POST body for one setting ({"video0":{"fps":60}}), empty for an invalid value and
    // for the APFPV settings.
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
};

}
