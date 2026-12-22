#include "openipc_camera_control.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>

#include "Log.h"

namespace gs::openipc
{

namespace
{

constexpr const char* kConfigPath = "/api/v1/config.json";
constexpr const char* kSetPath = "/api/v1/config";
// APFPV web UI page that sets image.flip and image.mirror together and reloads majestic
// (a CGI: the reply has no Content-Length and ends when the camera closes).
constexpr const char* kFlipPath = "/cgi-bin/aalinkFPV-cli-maj.cgi?action=set&value=";
// majestic's live setting: lasts until majestic restarts (APFPV recording switch).
constexpr const char* kLiveRecordsPath = "/api/v1/set?records.enabled=";
// Changes are read back this often on APFPV firmware, a second apart.
constexpr int kApfpvReadBackAttempts = 5;
// majestic's Prometheus page; served without a password (about 10 KB).
constexpr const char* kMetricsPath = "/metrics";
// Temperature reads, and how long a read stays valid without a newer one.
constexpr int64_t kTemperaturePeriodMs = 5000;
constexpr int64_t kTemperatureFreshMs = 15000;

//===================================================================================
//===================================================================================
// Milliseconds of the steady clock.
int64_t steadyClockMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

//===================================================================================
//===================================================================================
// Reads a JSON document with a cursor; enough for majestic's config.json (no number
// conversion, \u escapes outside ASCII become '?').
class JsonCursor
{
public:
    explicit JsonCursor(const std::string& text) : m_text(text)
    {
    }

    //===================================================================================
    //===================================================================================
    // Finds the value at path[index...] inside the object at the cursor.
    bool findInObject(const std::vector<std::string>& path, size_t index, std::string& value)
    {
        skipSpace();
        if (!take('{'))
        {
            return false;
        }
        for (;;)
        {
            skipSpace();
            if (take('}'))
            {
                return false;
            }
            std::string key;
            if (!readString(key))
            {
                return false;
            }
            skipSpace();
            if (!take(':'))
            {
                return false;
            }
            skipSpace();
            if (key == path[index])
            {
                if (index + 1 == path.size())
                {
                    return readValue(value);
                }
                if (peek() != '{')
                {
                    return false;
                }
                return findInObject(path, index + 1, value);
            }
            if (!skipValue())
            {
                return false;
            }
            skipSpace();
            if (take(','))
            {
                continue;
            }
            return false;
        }
    }

private:
    //===================================================================================
    //===================================================================================
    // Character at the cursor, 0 at the end.
    char peek() const
    {
        return m_pos < m_text.size() ? m_text[m_pos] : '\0';
    }

    //===================================================================================
    //===================================================================================
    // Consumes c if it is at the cursor.
    bool take(char c)
    {
        if (peek() != c)
        {
            return false;
        }
        m_pos++;
        return true;
    }

    //===================================================================================
    //===================================================================================
    // Skips white space.
    void skipSpace()
    {
        while (m_pos < m_text.size() && std::isspace(static_cast<unsigned char>(m_text[m_pos])) != 0)
        {
            m_pos++;
        }
    }

    //===================================================================================
    //===================================================================================
    // Reads a string at the cursor, unescaped.
    bool readString(std::string& out)
    {
        if (!take('"'))
        {
            return false;
        }
        out.clear();
        while (m_pos < m_text.size())
        {
            const char c = m_text[m_pos++];
            if (c == '"')
            {
                return true;
            }
            if (c != '\\')
            {
                out.push_back(c);
                continue;
            }
            if (m_pos >= m_text.size())
            {
                return false;
            }
            const char e = m_text[m_pos++];
            switch (e)
            {
                case 'n': out.push_back('\n'); break;
                case 't': out.push_back('\t'); break;
                case 'r': out.push_back('\r'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'u':
                {
                    if (m_pos + 4 > m_text.size())
                    {
                        return false;
                    }
                    const long code = std::strtol(m_text.substr(m_pos, 4).c_str(), nullptr, 16);
                    m_pos += 4;
                    out.push_back(code > 0 && code < 0x80 ? static_cast<char>(code) : '?');
                    break;
                }
                default: out.push_back(e); break;
            }
        }
        return false;
    }

    //===================================================================================
    //===================================================================================
    // Skips one value of any kind.
    bool skipValue()
    {
        std::string ignored;
        return readValue(ignored);
    }

    //===================================================================================
    //===================================================================================
    // Reads a value: a string unescaped, anything else as written.
    bool readValue(std::string& out)
    {
        const char c = peek();
        if (c == '"')
        {
            return readString(out);
        }
        const size_t start = m_pos;
        if (c == '{' || c == '[')
        {
            int depth = 0;
            while (m_pos < m_text.size())
            {
                const char d = m_text[m_pos];
                if (d == '"')
                {
                    std::string ignored;
                    if (!readString(ignored))
                    {
                        return false;
                    }
                    continue;
                }
                m_pos++;
                if (d == '{' || d == '[')
                {
                    depth++;
                }
                else if (d == '}' || d == ']')
                {
                    if (--depth == 0)
                    {
                        out = m_text.substr(start, m_pos - start);
                        return true;
                    }
                }
            }
            return false;
        }
        while (m_pos < m_text.size() && m_text[m_pos] != ',' && m_text[m_pos] != '}' && m_text[m_pos] != ']' &&
               std::isspace(static_cast<unsigned char>(m_text[m_pos])) == 0)
        {
            m_pos++;
        }
        out = m_text.substr(start, m_pos - start);
        return m_pos > start;
    }

    const std::string& m_text;
    size_t m_pos = 0;
};

//===================================================================================
//===================================================================================
// value is a non-negative decimal number.
bool isNumber(const std::string& value)
{
    return !value.empty() && value.size() <= 9 &&
           std::all_of(value.begin(), value.end(), [](char c)
           {
               return std::isdigit(static_cast<unsigned char>(c)) != 0;
           });
}

//===================================================================================
//===================================================================================
// A JSON string literal.
std::string jsonString(const std::string& value)
{
    std::string out = "\"";
    for (char c : value)
    {
        if (c == '"' || c == '\\')
        {
            out.push_back('\\');
        }
        if (static_cast<unsigned char>(c) >= 0x20)
        {
            out.push_back(c);
        }
    }
    out.push_back('"');
    return out;
}

//===================================================================================
//===================================================================================
// Value of a header (case-insensitive name) in the header block, empty if missing.
std::string headerValue(const std::string& headers, const std::string& name)
{
    std::string lower = headers;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](char c)
    {
        return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    });
    std::string key = "\r\n" + name + ":";
    std::transform(key.begin(), key.end(), key.begin(), [](char c)
    {
        return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    });
    const size_t at = lower.find(key);
    if (at == std::string::npos)
    {
        return {};
    }
    size_t start = at + key.size();
    const size_t end = headers.find("\r\n", start);
    while (start < headers.size() && headers[start] == ' ')
    {
        start++;
    }
    return headers.substr(start, (end == std::string::npos ? headers.size() : end) - start);
}

}

//===================================================================================
//===================================================================================
// Creates an idle control; the worker starts with the first job.
OpenIpcCameraControl::OpenIpcCameraControl(OpenIpcCameraApi api, Exchange exchange)
    : m_api(api), m_exchange(std::move(exchange))
{
    m_settings.state = OpenIpcCameraSettingsState::Idle;
    m_settings.api = api;
}

//===================================================================================
//===================================================================================
// Aborts the request in flight and stops the worker.
OpenIpcCameraControl::~OpenIpcCameraControl()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop = true;
        m_commands.clear();
        m_cancel.store(true);
    }
    m_cv.notify_all();
    if (m_thread.joinable())
    {
        m_thread.join();
    }
}

//===================================================================================
//===================================================================================
// Queues reading the settings with the known passwords.
void OpenIpcCameraControl::load(const std::vector<std::string>& passwords)
{
    Command command;
    command.kind = Command::Kind::Load;
    for (const std::string& password : passwords)
    {
        if (!password.empty() &&
            std::find(command.passwords.begin(), command.passwords.end(), password) == command.passwords.end())
        {
            command.passwords.push_back(password);
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_settings.state = OpenIpcCameraSettingsState::Loading;
        m_settings.message = "Connecting to the camera...";
    }
    enqueue(std::move(command));
}

//===================================================================================
//===================================================================================
// Queues reading the settings with a password the user entered.
void OpenIpcCameraControl::tryPassword(const std::string& password)
{
    Command command;
    command.kind = Command::Kind::Load;
    command.passwords.push_back(password);
    command.entered = true;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_settings.state = OpenIpcCameraSettingsState::Loading;
        m_settings.message = "Trying the password...";
    }
    enqueue(std::move(command));
}

//===================================================================================
//===================================================================================
// Queues changing one setting.
void OpenIpcCameraControl::apply(OpenIpcCameraSetting setting, const std::string& value)
{
    Command command;
    command.kind = Command::Kind::Apply;
    command.setting = setting;
    command.value = value;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_settings.loaded || m_settings.password.empty() || !accepts(m_settings, setting, value))
        {
            return;
        }
        m_settings.state = OpenIpcCameraSettingsState::Saving;
        m_settings.message = "Saving...";
    }
    enqueue(std::move(command));
}

//===================================================================================
//===================================================================================
// Drops queued work, aborts the request in flight and forgets the values.
void OpenIpcCameraControl::reset()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_commands.clear();
    m_generation++;
    m_settings = {};
    m_settings.state = OpenIpcCameraSettingsState::Idle;
    m_settings.api = m_api;
    m_cancel.store(true);
    m_temperature_wanted = false;
    m_temperature_c.store(0);
    m_temperature_ms.store(0);
}

//===================================================================================
//===================================================================================
// Asks the worker to keep the temperature fresh; it reads it when no job is running.
void OpenIpcCameraControl::pollTemperature()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stop || m_temperature_wanted)
        {
            return;
        }
        m_temperature_wanted = true;
        startWorkerLocked();
    }
    m_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Camera chip temperature in C, 0 when unknown or stale.
int OpenIpcCameraControl::temperature() const
{
    return steadyClockMs() - m_temperature_ms.load() < kTemperatureFreshMs ? m_temperature_c.load() : 0;
}

//===================================================================================
//===================================================================================
// node_hwmon_temp_celsius of majestic's /metrics ("node_hwmon_temp_celsius 63").
bool OpenIpcCameraControl::parseTemperature(const std::string& metrics, int& celsius)
{
    static const std::string kName = "node_hwmon_temp_celsius ";
    size_t pos = 0;
    while ((pos = metrics.find(kName, pos)) != std::string::npos)
    {
        // A sample line, not the "# HELP"/"# TYPE" comments that also name it.
        if (pos == 0 || metrics[pos - 1] == '\n')
        {
            char* end = nullptr;
            const double value = std::strtod(metrics.c_str() + pos + kName.size(), &end);
            if (end != metrics.c_str() + pos + kName.size())
            {
                celsius = static_cast<int>(value + 0.5);
                return true;
            }
        }
        pos += kName.size();
    }
    return false;
}

//===================================================================================
//===================================================================================
// Reads the temperature once; a reset() meanwhile drops the result.
void OpenIpcCameraControl::runTemperature(uint64_t generation)
{
    std::string body;
    std::string error;
    const int status = request("GET", kMetricsPath, "", "", body, error);
    int celsius = 0;
    if (status != 200 || !parseTemperature(body, celsius))
    {
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    if (generation == m_generation)
    {
        m_temperature_c.store(celsius);
        m_temperature_ms.store(steadyClockMs());
    }
}

//===================================================================================
//===================================================================================
// What the menu shows.
OpenIpcCameraSettings OpenIpcCameraControl::settings() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_settings;
}

//===================================================================================
//===================================================================================
// Queues a job (a newer load replaces queued ones) and starts the worker if needed.
void OpenIpcCameraControl::enqueue(Command command)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stop)
        {
            return;
        }
        if (command.kind == Command::Kind::Load)
        {
            m_commands.clear();
        }
        m_commands.push_back(std::move(command));
        startWorkerLocked();
    }
    m_cv.notify_all();
}

//===================================================================================
//===================================================================================
// Starts the worker thread on first use (m_mutex held).
void OpenIpcCameraControl::startWorkerLocked()
{
    if (!m_thread.joinable())
    {
        m_thread = std::thread(&OpenIpcCameraControl::run, this);
    }
}

//===================================================================================
//===================================================================================
// Worker: runs the queued jobs one by one; between jobs it reads the temperature
// while pollTemperature() asked for it. The read is not a queued job, so publish()
// never mistakes it for a newer settings job.
void OpenIpcCameraControl::run()
{
    for (;;)
    {
        Command command;
        uint64_t generation = 0;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            const auto temperature_due = [this]()
            {
                return m_temperature_wanted && steadyClockMs() - m_temperature_poll_ms >= kTemperaturePeriodMs;
            };
            m_cv.wait_for(lock, std::chrono::milliseconds(500), [this, &temperature_due]
            {
                return m_stop || !m_commands.empty() || temperature_due();
            });
            if (m_stop)
            {
                return;
            }
            if (m_commands.empty())
            {
                if (!temperature_due())
                {
                    continue;
                }
                // One read per request: the UI thread asks again while video arrives.
                m_temperature_wanted = false;
                m_temperature_poll_ms = steadyClockMs();
                generation = m_generation;
                m_cancel.store(false);
                lock.unlock();
                runTemperature(generation);
                continue;
            }
            command = std::move(m_commands.front());
            m_commands.pop_front();
            generation = m_generation;
            m_cancel.store(false);
        }
        if (command.kind == Command::Kind::Load)
        {
            runLoad(command, generation);
        }
        else
        {
            runApply(command, generation);
        }
    }
}

//===================================================================================
//===================================================================================
// Reads the settings with each password until one works.
void OpenIpcCameraControl::runLoad(const Command& command, uint64_t generation)
{
    OpenIpcCameraSettings result;
    for (const std::string& password : command.passwords)
    {
        std::string body;
        std::string error;
        const int status = request("GET", kConfigPath, password, "", body, error);
        if (status == 0)
        {
            result.state = OpenIpcCameraSettingsState::Unreachable;
            result.message = error;
            publish(generation, result);
            return;
        }
        if (status == 401)
        {
            continue;
        }
        if (status == 200 && parseValues(body, result.values))
        {
            result.state = OpenIpcCameraSettingsState::Ready;
            result.loaded = true;
            result.password = password;
            LOGI("OpenIPC camera settings: {} {} fps {} kbit/s {}",
                 result.values.size,
                 result.values.fps,
                 result.values.bitrate_kbps,
                 result.values.codec);
            if (m_api == OpenIpcCameraApi::Apfpv)
            {
                loadVideoModes(result);
            }
            publish(generation, result);
            return;
        }
        result.state = OpenIpcCameraSettingsState::Error;
        result.message = status == 200 ? std::string("Unexpected reply from the camera")
                                       : "Camera replied HTTP " + std::to_string(status);
        publish(generation, result);
        return;
    }
    result.state = OpenIpcCameraSettingsState::NeedPassword;
    result.message = command.entered ? "Wrong password" : "Camera password not known";
    publish(generation, result);
}

//===================================================================================
//===================================================================================
// Writes one setting, then reads the settings back to see that the camera took it.
void OpenIpcCameraControl::runApply(const Command& command, uint64_t generation)
{
    OpenIpcCameraSettings result = settings();
    if (!result.loaded)
    {
        return;
    }
    std::string error;
    const int status = sendChange(command, result.password, error);
    result.state = OpenIpcCameraSettingsState::Ready;
    if (status == 401)
    {
        result = {};
        result.state = OpenIpcCameraSettingsState::NeedPassword;
        result.message = "Camera password changed";
        publish(generation, result);
        return;
    }
    if (status != 200)
    {
        // Short: the menu's status lines hold about 33 characters.
        result.message = status == 0   ? std::string("Not saved: no reply")
                         : status < 0 ? std::string("Not saved: camera refused it")
                                      : "Not saved: HTTP " + std::to_string(status);
        publish(generation, result);
        return;
    }
    bool read_ok = false;
    const bool changed = readBack(command, result, read_ok);
    if (!read_ok)
    {
        result.message = "Saved (could not read it back)";
    }
    else if (changed)
    {
        result.message = "Saved";
    }
    else
    {
        // The camera answered 200 and kept the old value (an APFPV majestic takes the
        // POST and does nothing with it).
        LOGW("OpenIPC camera ignored {} = {}", openIpcCameraSettingName(command.setting), command.value);
        result.message = "Not saved: camera ignored it";
    }
    publish(generation, result);
}

//===================================================================================
//===================================================================================
// Reads air_man_ap's video modes and the current one.
void OpenIpcCameraControl::loadVideoModes(OpenIpcCameraSettings& settings)
{
    std::string reply;
    std::string error;
    settings.video_modes.clear();
    settings.values.video_mode.clear();
    if (!m_exchange || !m_exchange(kAirManPort, "get_all_video_modes\n", reply, &m_cancel, error))
    {
        LOGW("OpenIPC camera video modes: {}", error.empty() ? std::string("no reply") : error);
        settings.message = "Video modes not available";
        return;
    }
    settings.video_modes = replyLines(reply);
    settings.values.video_mode = currentVideoMode(settings.video_modes);
    LOGI("OpenIPC camera video modes: {}, current '{}'", settings.video_modes.size(), settings.values.video_mode);
}

//===================================================================================
//===================================================================================
// The mode air_man_ap reports as current, if it is one of modes ("Current mode file not
// found" until a mode was set).
std::string OpenIpcCameraControl::currentVideoMode(const std::vector<std::string>& modes)
{
    std::string reply;
    std::string error;
    if (!m_exchange || !m_exchange(kAirManPort, "get_current_video_mode\n", reply, &m_cancel, error))
    {
        return {};
    }
    const std::vector<std::string> lines = replyLines(reply);
    if (lines.size() != 1 || std::find(modes.begin(), modes.end(), lines[0]) == modes.end())
    {
        return {};
    }
    return lines[0];
}

//===================================================================================
//===================================================================================
// Sends one change the way the camera's API takes it.
int OpenIpcCameraControl::sendChange(const Command& command, const std::string& password, std::string& error)
{
    std::string body;
    if (m_api == OpenIpcCameraApi::Majestic)
    {
        return request("POST", kSetPath, password, settingJson(command.setting, command.value), body, error);
    }
    if (command.setting == OpenIpcCameraSetting::FlipImage)
    {
        return request("GET", std::string(kFlipPath) + command.value, password, "", body, error);
    }
    if (command.setting == OpenIpcCameraSetting::Records)
    {
        // Only until majestic restarts (a reboot or a video mode change ends recording),
        // which suits a recording switch better than the saved setting.
        return request("GET", std::string(kLiveRecordsPath) + command.value, password, "", body, error);
    }
    // air_man_ap writes the mode's values with cli, reloads majestic, restarts aalink and
    // msposd, then answers ("Video mode '1920x1080' @ 60fps ... applied"), in about 6 s.
    std::string reply;
    if (!m_exchange || !m_exchange(kAirManPort, videoModeCommand(command.value), reply, &m_cancel, error))
    {
        if (error.empty())
        {
            error = "No reply from the camera";
        }
        return 0;
    }
    if (reply.find("applied") == std::string::npos)
    {
        LOGW("OpenIPC camera video mode '{}': {}", command.value, reply);
        return -1;
    }
    return 200;
}

//===================================================================================
//===================================================================================
// Reads the settings after a change; true when the changed value arrived.
bool OpenIpcCameraControl::readBack(const Command& command, OpenIpcCameraSettings& settings, bool& read_ok)
{
    // majestic applies a POST before it answers. The APFPV flip page answers before
    // majestic has reloaded, so the new value can take a moment to show.
    const int attempts = m_api == OpenIpcCameraApi::Apfpv ? kApfpvReadBackAttempts : 1;
    read_ok = false;
    for (int attempt = 0; attempt < attempts; attempt++)
    {
        if (attempt > 0 && !pause(1000))
        {
            return false;
        }
        std::string json;
        std::string error;
        OpenIpcCameraValues values;
        if (request("GET", kConfigPath, settings.password, "", json, error) != 200 || !parseValues(json, values))
        {
            continue;
        }
        values.video_mode = settings.values.video_mode;
        if (command.setting == OpenIpcCameraSetting::VideoMode)
        {
            // air_man_ap answered that it applied the mode.
            const std::string current = currentVideoMode(settings.video_modes);
            values.video_mode = current.empty() ? command.value : current;
        }
        read_ok = true;
        settings.values = values;
        // alink and aalink change the bitrate on the fly: another value is theirs.
        if (command.setting == OpenIpcCameraSetting::Bitrate ||
            openIpcCameraSettingValue(command.setting, values) == command.value)
        {
            return true;
        }
    }
    return false;
}

//===================================================================================
//===================================================================================
// Waits in short steps, giving up when the job is cancelled.
bool OpenIpcCameraControl::pause(int milliseconds)
{
    for (int waited = 0; waited < milliseconds; waited += 50)
    {
        if (m_cancel.load())
        {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return !m_cancel.load();
}

//===================================================================================
//===================================================================================
// Sends one request through exchange; the HTTP status, or 0 without a reply.
int OpenIpcCameraControl::request(const std::string& method,
                                  const std::string& path,
                                  const std::string& password,
                                  const std::string& body,
                                  std::string& response_body,
                                  std::string& error)
{
    std::string reply;
    if (!m_exchange || !m_exchange(kWebPort, buildRequest(method, path, password, body), reply, &m_cancel, error))
    {
        if (error.empty())
        {
            error = "No reply from the camera";
        }
        return 0;
    }
    int status = 0;
    if (!parseResponse(reply, status, response_body))
    {
        error = "Not an HTTP reply";
        return 0;
    }
    return status;
}

//===================================================================================
//===================================================================================
// Publishes a job's result unless reset() came in since the job started.
void OpenIpcCameraControl::publish(uint64_t generation, const OpenIpcCameraSettings& settings)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (generation != m_generation)
    {
        return;
    }
    // A job queued after this one already shows its own state.
    if (!m_commands.empty())
    {
        m_settings.loaded = settings.loaded;
        m_settings.values = settings.values;
        m_settings.password = settings.password;
        m_settings.video_modes = settings.video_modes;
        return;
    }
    m_settings = settings;
    m_settings.api = m_api;
}

//===================================================================================
//===================================================================================
// Finds the value at a dotted path of a JSON document.
bool OpenIpcCameraControl::findJsonValue(const std::string& json, const std::string& path, std::string& value)
{
    std::vector<std::string> parts;
    size_t start = 0;
    for (;;)
    {
        const size_t dot = path.find('.', start);
        parts.push_back(path.substr(start, dot == std::string::npos ? std::string::npos : dot - start));
        if (dot == std::string::npos)
        {
            break;
        }
        start = dot + 1;
    }
    JsonCursor cursor(json);
    return cursor.findInObject(parts, 0, value);
}

//===================================================================================
//===================================================================================
// Reads the video settings out of majestic's config.json.
bool OpenIpcCameraControl::parseValues(const std::string& json, OpenIpcCameraValues& values)
{
    OpenIpcCameraValues parsed;
    std::string fps;
    std::string bitrate;
    std::string flip;
    std::string mirror;
    std::string records;
    if (!findJsonValue(json, "video0.size", parsed.size) || !findJsonValue(json, "video0.fps", fps) ||
        !findJsonValue(json, "video0.codec", parsed.codec))
    {
        return false;
    }
    parsed.fps = std::atoi(fps.c_str());
    if (findJsonValue(json, "video0.bitrate", bitrate))
    {
        parsed.bitrate_kbps = std::atoi(bitrate.c_str());
    }
    parsed.flip = findJsonValue(json, "image.flip", flip) && flip == "true";
    parsed.mirror = findJsonValue(json, "image.mirror", mirror) && mirror == "true";
    parsed.records = findJsonValue(json, "records.enabled", records) && records == "true";
    values = parsed;
    return true;
}

//===================================================================================
//===================================================================================
// POST body that changes one setting; empty when the value does not fit the setting.
std::string OpenIpcCameraControl::settingJson(OpenIpcCameraSetting setting, const std::string& value)
{
    switch (setting)
    {
        case OpenIpcCameraSetting::Size:
            return value.empty() ? std::string() : "{\"video0\":{\"size\":" + jsonString(value) + "}}";
        case OpenIpcCameraSetting::Fps:
            return isNumber(value) ? "{\"video0\":{\"fps\":" + value + "}}" : std::string();
        case OpenIpcCameraSetting::Bitrate:
            return isNumber(value) ? "{\"video0\":{\"bitrate\":" + value + "}}" : std::string();
        case OpenIpcCameraSetting::Codec:
            return value == "h264" || value == "h265" ? "{\"video0\":{\"codec\":\"" + value + "\"}}" : std::string();
        case OpenIpcCameraSetting::Flip:
            return value == "true" || value == "false" ? "{\"image\":{\"flip\":" + value + "}}" : std::string();
        case OpenIpcCameraSetting::Mirror:
            return value == "true" || value == "false" ? "{\"image\":{\"mirror\":" + value + "}}" : std::string();
        case OpenIpcCameraSetting::Records:
            return value == "true" || value == "false" ? "{\"records\":{\"enabled\":" + value + "}}" : std::string();
        case OpenIpcCameraSetting::VideoMode:
        case OpenIpcCameraSetting::FlipImage:
            break;
    }
    return {};
}

//===================================================================================
//===================================================================================
// The setting and value fit the camera's API (an APFPV video mode must be one it listed).
bool OpenIpcCameraControl::accepts(const OpenIpcCameraSettings& settings,
                                   OpenIpcCameraSetting setting,
                                   const std::string& value)
{
    if (settings.api == OpenIpcCameraApi::Majestic)
    {
        return !settingJson(setting, value).empty();
    }
    switch (setting)
    {
        case OpenIpcCameraSetting::VideoMode:
            return !videoModeCommand(value).empty() &&
                   std::find(settings.video_modes.begin(), settings.video_modes.end(), value) !=
                       settings.video_modes.end();
        case OpenIpcCameraSetting::FlipImage:
        case OpenIpcCameraSetting::Records:
            return value == "true" || value == "false";
        default:
            return false;
    }
}

//===================================================================================
//===================================================================================
// air_man_ap's command for a video mode (quoted: names contain spaces).
std::string OpenIpcCameraControl::videoModeCommand(const std::string& mode)
{
    if (mode.empty() || mode.find_first_of("'\r\n") != std::string::npos)
    {
        return {};
    }
    return "set_simple_video_mode '" + mode + "'\n";
}

//===================================================================================
//===================================================================================
// Non-empty, trimmed lines of a text reply.
std::vector<std::string> OpenIpcCameraControl::replyLines(const std::string& reply)
{
    std::vector<std::string> lines;
    size_t start = 0;
    while (start <= reply.size())
    {
        size_t end = reply.find('\n', start);
        if (end == std::string::npos)
        {
            end = reply.size();
        }
        size_t first = start;
        size_t last = end;
        while (first < last && std::isspace(static_cast<unsigned char>(reply[first])) != 0)
        {
            first++;
        }
        while (last > first && std::isspace(static_cast<unsigned char>(reply[last - 1])) != 0)
        {
            last--;
        }
        if (last > first)
        {
            lines.push_back(reply.substr(first, last - first));
        }
        start = end + 1;
    }
    return lines;
}

//===================================================================================
//===================================================================================
// One HTTP/1.0 request as root with the password (the server closes after the reply).
// No Host header: HTTP/1.0 needs none, majestic ignores it, and the camera's address
// differs between the modes.
std::string OpenIpcCameraControl::buildRequest(const std::string& method,
                                               const std::string& path,
                                               const std::string& password,
                                               const std::string& body)
{
    std::string request = method + " " + path + " HTTP/1.0\r\n";
    request += "Authorization: Basic " + base64("root:" + password) + "\r\n";
    request += "Connection: close\r\n";
    if (!body.empty())
    {
        request += "Content-Type: application/json\r\n";
        request += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    request += "\r\n";
    request += body;
    return request;
}

//===================================================================================
//===================================================================================
// Status code and body of an HTTP reply.
bool OpenIpcCameraControl::parseResponse(const std::string& reply, int& status, std::string& body)
{
    if (reply.compare(0, 5, "HTTP/") != 0)
    {
        return false;
    }
    const size_t space = reply.find(' ');
    if (space == std::string::npos || space + 4 > reply.size())
    {
        return false;
    }
    status = std::atoi(reply.c_str() + space + 1);
    const size_t end = reply.find("\r\n\r\n");
    if (end == std::string::npos)
    {
        body.clear();
        return status > 0;
    }
    body = reply.substr(end + 4);
    const std::string length = headerValue(reply.substr(0, end), "Content-Length");
    if (!length.empty())
    {
        const size_t size = static_cast<size_t>(std::strtoul(length.c_str(), nullptr, 10));
        if (body.size() > size)
        {
            body.resize(size);
        }
    }
    return status > 0;
}

//===================================================================================
//===================================================================================
// The headers and Content-Length bytes of body have arrived (without Content-Length
// the reply ends when the server closes).
bool OpenIpcCameraControl::responseComplete(const std::string& reply)
{
    const size_t end = reply.find("\r\n\r\n");
    if (end == std::string::npos)
    {
        return false;
    }
    const std::string length = headerValue(reply.substr(0, end), "Content-Length");
    if (length.empty())
    {
        return false;
    }
    return reply.size() - (end + 4) >= static_cast<size_t>(std::strtoul(length.c_str(), nullptr, 10));
}

//===================================================================================
//===================================================================================
// Base64 (RFC 4648, with padding) for the Basic authorization header.
std::string OpenIpcCameraControl::base64(const std::string& text)
{
    static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    size_t i = 0;
    while (i + 2 < text.size())
    {
        const uint32_t v = (static_cast<uint8_t>(text[i]) << 16) | (static_cast<uint8_t>(text[i + 1]) << 8) |
                           static_cast<uint8_t>(text[i + 2]);
        out.push_back(kAlphabet[(v >> 18) & 63]);
        out.push_back(kAlphabet[(v >> 12) & 63]);
        out.push_back(kAlphabet[(v >> 6) & 63]);
        out.push_back(kAlphabet[v & 63]);
        i += 3;
    }
    const size_t rest = text.size() - i;
    if (rest > 0)
    {
        uint32_t v = static_cast<uint8_t>(text[i]) << 16;
        if (rest == 2)
        {
            v |= static_cast<uint8_t>(text[i + 1]) << 8;
        }
        out.push_back(kAlphabet[(v >> 18) & 63]);
        out.push_back(kAlphabet[(v >> 12) & 63]);
        out.push_back(rest == 2 ? kAlphabet[(v >> 6) & 63] : '=');
        out.push_back('=');
    }
    return out;
}

}
