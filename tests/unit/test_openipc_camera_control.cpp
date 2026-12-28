#include "test_framework.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "openipc_camera_control.h"
#include "openipc_tunnel_tcp.h"

using gs::openipc::OpenIpcCameraControl;
using gs::openipc::TunnelTcpClient;

namespace
{

constexpr uint32_t kGroundIp = 0x0A050003;
constexpr uint32_t kCameraIp = 0x0A05000A;

// Shortened majestic config.json as the RunCam's camera returns it.
const char* kConfigJson =
    "{ \"system\": { \"webPort\": 80, \"staticDir\": \"\\/var\\/www\", \"telemetry\": true }, "
    "\"image\": { \"mirror\": false, \"flip\": true, \"contrast\": 50 }, "
    "\"video0\": { \"enabled\": true, \"codec\": \"h265\", \"fps\": 60, \"bitrate\": 19000, \"crop\": [ ], "
    "\"roiRect\": [ { \"a\": [1, 2] } ], \"size\": \"1920x1080\", \"qpDelta\": -4 }, "
    "\"video1\": { \"codec\": \"h264\", \"size\": \"\" } }";

//===================================================================================
//===================================================================================
// Reads a big-endian 16-bit value.
uint16_t be16(const uint8_t* p)
{
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

//===================================================================================
//===================================================================================
// Reads a big-endian 32-bit value.
uint32_t be32(const uint8_t* p)
{
    return (static_cast<uint32_t>(be16(p)) << 16) | be16(p + 2);
}

//===================================================================================
//===================================================================================
// The camera's side of one TCP connection, run on its own thread: answers the
// client's request with a fixed reply, in small segments, then closes. Can drop
// chosen segments in both directions to exercise the retransmissions.
class FakeCameraServer
{
public:
    explicit FakeCameraServer(TunnelTcpClient*& client) : m_client(client)
    {
        m_thread = std::thread(&FakeCameraServer::run, this);
    }

    ~FakeCameraServer()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stop = true;
        }
        m_cv.notify_all();
        m_thread.join();
    }

    // TunnelTcpClient::SendIp: queues the client's packet for the server thread.
    bool receive(const uint8_t* packet, size_t size)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_inbox.emplace_back(packet, packet + size);
        m_cv.notify_all();
        return true;
    }

    std::string reply = "HTTP/1.0 200 OK\r\n\r\nhello";
    // Segments of the reply.
    size_t segment = 7;
    // Drop the first SYN / the first data segment of the client.
    bool drop_first_syn = false;
    bool drop_first_data = false;
    // Drop the server's second reply segment once (the client's duplicate ACK brings it
    // back).
    bool drop_second_reply_segment = false;
    // Answer the SYN with a reset.
    bool refuse = false;
    // Never close: the reply ends at its Content-Length.
    bool keep_open = false;

    std::string request;
    int syns = 0;
    int fins_received = 0;
    uint16_t client_mss = 0;

private:
    //===================================================================================
    //===================================================================================
    // Server thread: handles the client's packets in order.
    void run()
    {
        for (;;)
        {
            std::vector<uint8_t> packet;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_cv.wait(lock, [this]
                {
                    return m_stop || !m_inbox.empty();
                });
                if (m_stop)
                {
                    return;
                }
                packet = std::move(m_inbox.front());
                m_inbox.pop_front();
            }
            onPacket(packet);
        }
    }

    //===================================================================================
    //===================================================================================
    // Sends a segment to the client, framed as a tunnel payload.
    void send(uint32_t seq, uint8_t flags, const std::string& data, uint16_t mss = 0)
    {
        const std::vector<uint8_t> ip = TunnelTcpClient::buildSegment(kCameraIp,
                                                                      80,
                                                                      kGroundIp,
                                                                      m_client_port,
                                                                      seq,
                                                                      m_rcv_nxt,
                                                                      flags,
                                                                      8192,
                                                                      mss,
                                                                      reinterpret_cast<const uint8_t*>(data.data()),
                                                                      data.size(),
                                                                      1);
        std::vector<uint8_t> payload(2 + ip.size());
        payload[0] = static_cast<uint8_t>(ip.size() >> 8);
        payload[1] = static_cast<uint8_t>(ip.size());
        std::copy(ip.begin(), ip.end(), payload.begin() + 2);
        m_client->onTunnelPayload(payload.data(), payload.size());
    }

    //===================================================================================
    //===================================================================================
    // Sends the reply from offset to its end, then the FIN.
    void sendReplyFrom(size_t offset)
    {
        int index = 0;
        for (size_t at = offset; at < reply.size(); at += segment, index++)
        {
            if (drop_second_reply_segment && index == 1 && !m_dropped_reply)
            {
                m_dropped_reply = true;
                continue;
            }
            send(m_iss + 1 + static_cast<uint32_t>(at), TunnelTcpClient::kAck, reply.substr(at, segment));
        }
        if (!keep_open)
        {
            send(m_iss + 1 + static_cast<uint32_t>(reply.size()), TunnelTcpClient::kAck | TunnelTcpClient::kFin, "");
        }
    }

    //===================================================================================
    //===================================================================================
    // One packet of the client.
    void onPacket(const std::vector<uint8_t>& packet)
    {
        const uint8_t* tcp = packet.data() + 20;
        const size_t offset = static_cast<size_t>(tcp[12] >> 4) * 4;
        const uint32_t seq = be32(tcp + 4);
        const uint32_t ack = be32(tcp + 8);
        const uint8_t flags = tcp[13];
        const std::string data(reinterpret_cast<const char*>(tcp + offset), packet.size() - 20 - offset);
        if ((flags & TunnelTcpClient::kSyn) != 0)
        {
            syns++;
            if (drop_first_syn && syns == 1)
            {
                return;
            }
            m_client_port = be16(tcp);
            client_mss = offset >= 24 ? be16(tcp + 22) : 0;
            m_rcv_nxt = seq + 1;
            if (refuse)
            {
                send(0, TunnelTcpClient::kRst | TunnelTcpClient::kAck, "");
                return;
            }
            send(m_iss, TunnelTcpClient::kSyn | TunnelTcpClient::kAck, "", 1400);
            return;
        }
        if ((flags & TunnelTcpClient::kRst) != 0)
        {
            return;
        }
        if (!data.empty())
        {
            if (drop_first_data && !m_dropped_data)
            {
                m_dropped_data = true;
                return;
            }
            if (seq == m_rcv_nxt)
            {
                request += data;
                m_rcv_nxt += static_cast<uint32_t>(data.size());
            }
            send(m_iss + 1 + static_cast<uint32_t>(m_sent), TunnelTcpClient::kAck, "");
            if (!m_replied && request.find("\r\n\r\n") != std::string::npos)
            {
                m_replied = true;
                m_sent = reply.size();
                sendReplyFrom(0);
            }
            return;
        }
        if ((flags & TunnelTcpClient::kFin) != 0)
        {
            fins_received++;
            m_rcv_nxt = seq + 1;
            send(m_iss + 2 + static_cast<uint32_t>(reply.size()), TunnelTcpClient::kAck, "");
            return;
        }
        // A duplicate ACK below what was sent: retransmit from there.
        const uint32_t acked = ack - (m_iss + 1);
        if (m_replied && acked < reply.size() && ++m_dup_acks == 2)
        {
            m_dup_acks = 0;
            drop_second_reply_segment = false;
            sendReplyFrom(acked);
        }
    }

    TunnelTcpClient*& m_client;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<std::vector<uint8_t>> m_inbox;
    bool m_stop = false;
    std::thread m_thread;
    uint16_t m_client_port = 0;
    uint32_t m_iss = 0x7000fff0;
    uint32_t m_rcv_nxt = 0;
    size_t m_sent = 0;
    bool m_replied = false;
    bool m_dropped_data = false;
    bool m_dropped_reply = false;
    int m_dup_acks = 0;
};

//===================================================================================
//===================================================================================
// A client wired to a fake camera (the server, declared last, stops first).
struct TcpPair
{
    TunnelTcpClient* client_ptr = nullptr;
    TunnelTcpClient client{kGroundIp, kCameraIp, [this](const uint8_t* packet, size_t size)
    {
        return server.receive(packet, size);
    }};
    FakeCameraServer server{client_ptr};

    TcpPair()
    {
        client_ptr = &client;
    }

    bool exchange(const std::string& request, std::string& reply, std::string& error)
    {
        return client.exchange(80,
                               request,
                               reply,
                               std::chrono::milliseconds(6000),
                               nullptr,
                               &OpenIpcCameraControl::responseComplete,
                               error);
    }
};

//===================================================================================
//===================================================================================
// Waits until the control leaves the Loading/Saving states (or 3 s pass).
OpenIpcCameraSettings waitSettled(const OpenIpcCameraControl& control)
{
    OpenIpcCameraSettings settings = control.settings();
    for (int i = 0; i < 300; i++)
    {
        settings = control.settings();
        if (settings.state != OpenIpcCameraSettingsState::Loading &&
            settings.state != OpenIpcCameraSettingsState::Saving)
        {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return settings;
}

//===================================================================================
//===================================================================================
// A fake majestic for OpenIpcCameraControl: answers by password and keeps the POSTs.
struct FakeMajestic
{
    std::mutex mutex;
    std::string password = "12345678";
    std::string json = kConfigJson;
    bool reachable = true;
    std::vector<std::string> posts;
    int requests = 0;

    bool exchange(const std::string& request, std::string& reply, std::string& error)
    {
        std::lock_guard<std::mutex> lock(mutex);
        requests++;
        if (!reachable)
        {
            error = "No reply from the camera";
            return false;
        }
        if (request.find("Authorization: Basic " + OpenIpcCameraControl::base64("root:" + password) + "\r\n") ==
            std::string::npos)
        {
            reply = "HTTP/1.0 401 Unauthorized\r\nWWW-Authenticate: Basic realm=\"Authentication\"\r\n\r\n";
            return true;
        }
        if (request.compare(0, 5, "POST ") == 0)
        {
            posts.push_back(request.substr(request.find("\r\n\r\n") + 4));
            reply = "HTTP/1.0 200 OK\r\nContent-Length: 2\r\n\r\n{}";
            return true;
        }
        reply = "HTTP/1.0 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                std::to_string(json.size()) + "\r\n\r\n" + json;
        return true;
    }
};

//===================================================================================
//===================================================================================
// A fake APFPV camera: majestic's config.json and the web UI's flip page on the web
// port, air_man_ap's video modes on its command port. Keeps the first line of every
// request.
struct FakeApfpvCamera
{
    std::mutex mutex;
    std::string size = "1920x1080";
    int fps = 60;
    bool flip = false;
    bool mirror = false;
    bool records = false;
    std::string current_mode;
    std::vector<std::string> requests;

    std::string json() const
    {
        return std::string("{ \"image\": { \"mirror\": ") + (mirror ? "true" : "false") + ", \"flip\": " +
               (flip ? "true" : "false") + " }, \"video0\": { \"codec\": \"h265\", \"fps\": " +
               std::to_string(fps) + ", \"bitrate\": 12000, \"size\": \"" + size + "\" }, \"records\": { \"enabled\": " +
               (records ? "true" : "false") + ", \"split\": 20 } }";
    }

    bool exchange(uint16_t port, const std::string& request, std::string& reply)
    {
        std::lock_guard<std::mutex> lock(mutex);
        requests.push_back(request.substr(0, request.find('\n')));
        if (port == OpenIpcCameraControl::kAirManPort)
        {
            if (request == "get_all_video_modes\n")
            {
                reply = "16:9 720p 30\n16:9 1080p 60\n16:9 1080p 60 50HzAC\n4:3 960p 90\n";
            }
            else if (request == "get_current_video_mode\n")
            {
                reply = current_mode.empty() ? std::string("Current mode file not found") : current_mode + "\n";
            }
            else if (request == "set_simple_video_mode '4:3 960p 90'\n")
            {
                size = "1280x960";
                fps = 90;
                current_mode = "4:3 960p 90";
                reply = "Video mode '1280x960' @ 90fps exp=10 crop='nocrop' roiRect='320x0x640x960' applied";
            }
            else
            {
                reply = "Unknown command";
            }
            return true;
        }
        const std::string flip_page = "GET /cgi-bin/aalinkFPV-cli-maj.cgi?action=set&value=";
        if (request.compare(0, flip_page.size(), flip_page) == 0)
        {
            const bool on = request.compare(flip_page.size(), 5, "true ") == 0;
            flip = on;
            mirror = on;
            reply = std::string("HTTP/1.0 200 OK\r\nContent-type: application/json\r\nConnection: close\r\n\r\n") +
                    "{\"result\":\"ok\",\"flipped\":" + (on ? "true" : "false") + "}\n";
            return true;
        }
        const std::string live_records = "GET /api/v1/set?records.enabled=";
        if (request.compare(0, live_records.size(), live_records) == 0)
        {
            records = request.compare(live_records.size(), 5, "true ") == 0;
            reply = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";
            return true;
        }
        const std::string body = json();
        reply = "HTTP/1.0 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
        return true;
    }
};

//===================================================================================
//===================================================================================
// A fake camera with wfb-ng firmware: config.json, the web UI's wfb.cgi page (its switches
// as the RunCam's camera sends them), the restart page and the uptime in /metrics.
struct FakeWfbCamera
{
    std::mutex mutex;
    bool has_radio_page = true;
    bool restarts = true;
    bool stbc = true;
    bool ldpc = true;
    int64_t uptime_s = 1000;
    // Without a picture from the image sensor /metrics is an empty page (seen on the RunCam).
    bool sensor = true;
    bool sensor_after_restart = true;
    // Requests without an answer: a camera that is away, or a lossy link.
    int lost_replies = 0;
    int lost_after_restart = 2;
    std::vector<std::string> posts;

    static std::string ok(const std::string& body)
    {
        // The web UI's pages have no Content-Length.
        return "HTTP/1.0 200 OK\r\nContent-type: text/html; charset=UTF-8\r\nConnection: close\r\n\r\n" + body;
    }

    static std::string radioSwitch(const std::string& id, bool on)
    {
        return "<input type=\"hidden\" id=\"" + id + "_off\" name=\"" + id + "\" value=\"0\">\n" +
               "<input type=\"checkbox\" id=\"" + id + "\" name=\"" + id +
               "\" value=\"1\" class=\"form-check-input\" " + (on ? "checked" : "") + ">\n";
    }

    bool exchange(const std::string& request, std::string& reply, std::string& error)
    {
        std::lock_guard<std::mutex> lock(mutex);
        const std::string line = request.substr(0, request.find(" HTTP/"));
        if (lost_replies > 0)
        {
            lost_replies--;
            error = "No reply from the camera";
            return false;
        }
        if (line == "GET /metrics" && !sensor)
        {
            reply = "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
            return true;
        }
        if (line == "GET /metrics")
        {
            reply = ok("# TYPE node_boot_time_seconds gauge\nnode_boot_time_seconds 1798446815\n"
                       "# TYPE node_time_seconds gauge\nnode_time_seconds " +
                       std::to_string(1798446815 + uptime_s) + "\n");
            return true;
        }
        if (line == "GET /api/v1/config.json")
        {
            reply = ok(kConfigJson);
            return true;
        }
        if (line.compare(0, 5, "POST ") == 0)
        {
            // Web UI pages take forms, majestic's API takes JSON.
            const bool page = line.find("/cgi-bin/") != std::string::npos;
            CHECK((request.find("Content-Type: application/x-www-form-urlencoded\r\n") != std::string::npos) == page);
            posts.push_back(line.substr(5) + " " + request.substr(request.find("\r\n\r\n") + 4));
        }
        if (line == "POST /api/v1/config")
        {
            reply = ok("{}");
            return true;
        }
        if (line == "GET /cgi-bin/wfb.cgi?tab=broadcast" && has_radio_page)
        {
            reply = ok("<html>" + radioSwitch("stbc", stbc) + radioSwitch("ldpc", ldpc) + "</html>");
            return true;
        }
        if (line == "POST /cgi-bin/wfb.cgi" && has_radio_page)
        {
            stbc = posts.back().find("&stbc=") == std::string::npos ? stbc : posts.back().back() == '1';
            ldpc = posts.back().find("&ldpc=") == std::string::npos ? ldpc : posts.back().back() == '1';
            reply = "HTTP/1.0 303 See Other\r\nLocation: /\r\nConnection: close\r\n\r\n";
            return true;
        }
        if (line == "POST /cgi-bin/restart.cgi")
        {
            if (restarts)
            {
                uptime_s = 1;
                sensor = sensor_after_restart;
                lost_replies = lost_after_restart;
            }
            reply = ok("Restarting");
            return true;
        }
        reply = "HTTP/1.0 404 Not Found\r\nConnection: close\r\n\r\n";
        return true;
    }
};

//===================================================================================
//===================================================================================
// A control connected to the fake camera, with its settings loaded.
std::unique_ptr<OpenIpcCameraControl> connectTo(FakeWfbCamera& camera)
{
    auto control = std::make_unique<OpenIpcCameraControl>(
        OpenIpcCameraApi::Majestic,
        [&camera](uint16_t, const std::string& request, std::string& reply, const std::atomic<bool>*, std::string& error)
        {
            return camera.exchange(request, reply, error);
        });
    control->load({"12345678"});
    CHECK(waitSettled(*control).state == OpenIpcCameraSettingsState::Ready);
    return control;
}

//===================================================================================
//===================================================================================
// Restarts the camera and waits for the result, which takes longer than other requests.
OpenIpcCameraSettings restartAndWait(OpenIpcCameraControl& control)
{
    control.restart();
    OpenIpcCameraSettings settings = waitSettled(control);
    for (int i = 0; i < 5 && settings.state == OpenIpcCameraSettingsState::Saving; i++)
    {
        settings = waitSettled(control);
    }
    return settings;
}

}

TEST(OpenIpcCameraControl, Base64)
{
    CHECK_EQ(OpenIpcCameraControl::base64("root:12345"), std::string("cm9vdDoxMjM0NQ=="));
    CHECK_EQ(OpenIpcCameraControl::base64("root:12345678"), std::string("cm9vdDoxMjM0NTY3OA=="));
    CHECK_EQ(OpenIpcCameraControl::base64("ab"), std::string("YWI="));
    CHECK_EQ(OpenIpcCameraControl::base64(""), std::string(""));
}

TEST(OpenIpcCameraControl, FindsJsonValuesByPath)
{
    std::string value;
    CHECK(OpenIpcCameraControl::findJsonValue(kConfigJson, "video0.size", value));
    CHECK_EQ(value, std::string("1920x1080"));
    CHECK(OpenIpcCameraControl::findJsonValue(kConfigJson, "system.staticDir", value));
    CHECK_EQ(value, std::string("/var/www"));
    CHECK(OpenIpcCameraControl::findJsonValue(kConfigJson, "video0.qpDelta", value));
    CHECK_EQ(value, std::string("-4"));
    CHECK(OpenIpcCameraControl::findJsonValue(kConfigJson, "video1.codec", value));
    CHECK_EQ(value, std::string("h264"));
    CHECK(OpenIpcCameraControl::findJsonValue(kConfigJson, "image", value));
    CHECK_EQ(value.front(), '{');
    CHECK(!OpenIpcCameraControl::findJsonValue(kConfigJson, "video0.missing", value));
    CHECK(!OpenIpcCameraControl::findJsonValue(kConfigJson, "video0.size.x", value));
    CHECK(!OpenIpcCameraControl::findJsonValue("{ \"a\": ", "a", value));
}

TEST(OpenIpcCameraControl, ParsesMajesticVideoSettings)
{
    OpenIpcCameraValues values;
    REQUIRE(OpenIpcCameraControl::parseValues(kConfigJson, values));
    CHECK_EQ(values.size, std::string("1920x1080"));
    CHECK_EQ(values.fps, 60);
    CHECK_EQ(values.bitrate_kbps, 19000);
    CHECK_EQ(values.codec, std::string("h265"));
    CHECK(values.flip);
    CHECK(!values.mirror);
    CHECK(!values.records);
    REQUIRE(OpenIpcCameraControl::parseValues(
        "{ \"video0\": { \"size\": \"1280x720\", \"fps\": 120, \"codec\": \"h265\" }, \"records\": { \"enabled\": true } }",
        values));
    CHECK(values.records);
    CHECK(!OpenIpcCameraControl::parseValues("{ \"video0\": { \"fps\": 30 } }", values));
}

TEST(OpenIpcCameraControl, BuildsSettingBodiesAndRejectsBadValues)
{
    using S = OpenIpcCameraSetting;
    CHECK_EQ(OpenIpcCameraControl::settingJson(S::Size, "1280x720"), std::string("{\"video0\":{\"size\":\"1280x720\"}}"));
    CHECK_EQ(OpenIpcCameraControl::settingJson(S::Fps, "90"), std::string("{\"video0\":{\"fps\":90}}"));
    CHECK_EQ(OpenIpcCameraControl::settingJson(S::Bitrate, "0"), std::string("{\"video0\":{\"bitrate\":0}}"));
    CHECK_EQ(OpenIpcCameraControl::settingJson(S::Codec, "h264"), std::string("{\"video0\":{\"codec\":\"h264\"}}"));
    CHECK_EQ(OpenIpcCameraControl::settingJson(S::Mirror, "true"), std::string("{\"image\":{\"mirror\":true}}"));
    CHECK_EQ(OpenIpcCameraControl::settingJson(S::Flip, "false"), std::string("{\"image\":{\"flip\":false}}"));
    CHECK(OpenIpcCameraControl::settingJson(S::Fps, "6x").empty());
    CHECK(OpenIpcCameraControl::settingJson(S::Codec, "mjpeg").empty());
    CHECK(OpenIpcCameraControl::settingJson(S::Mirror, "1").empty());
    CHECK(OpenIpcCameraControl::settingJson(S::Size, "").empty());
    CHECK(OpenIpcCameraControl::settingJson(S::VideoMode, "16:9 720p 30").empty());
    CHECK(OpenIpcCameraControl::settingJson(S::FlipImage, "true").empty());
    CHECK_EQ(OpenIpcCameraControl::settingJson(S::Records, "true"), std::string("{\"records\":{\"enabled\":true}}"));
    CHECK(OpenIpcCameraControl::settingJson(S::Records, "on").empty());
}

TEST(OpenIpcCameraControl, AcceptsOnlyTheSettingsOfTheCamerasApi)
{
    using S = OpenIpcCameraSetting;
    OpenIpcCameraSettings majestic;
    CHECK(OpenIpcCameraControl::accepts(majestic, S::Mirror, "true"));
    CHECK(!OpenIpcCameraControl::accepts(majestic, S::FlipImage, "true"));
    CHECK(!OpenIpcCameraControl::accepts(majestic, S::VideoMode, "16:9 720p 30"));
    OpenIpcCameraSettings apfpv;
    apfpv.api = OpenIpcCameraApi::Apfpv;
    apfpv.video_modes = {"16:9 720p 30", "4:3 960p 90"};
    CHECK(OpenIpcCameraControl::accepts(apfpv, S::VideoMode, "4:3 960p 90"));
    CHECK(!OpenIpcCameraControl::accepts(apfpv, S::VideoMode, "4:3 960p 120"));
    CHECK(OpenIpcCameraControl::accepts(apfpv, S::FlipImage, "false"));
    CHECK(!OpenIpcCameraControl::accepts(apfpv, S::FlipImage, "1"));
    CHECK(OpenIpcCameraControl::accepts(apfpv, S::Records, "true"));
    CHECK(OpenIpcCameraControl::accepts(majestic, S::Records, "false"));
    CHECK(!OpenIpcCameraControl::accepts(apfpv, S::Mirror, "true"));
    CHECK(!OpenIpcCameraControl::accepts(apfpv, S::Fps, "60"));
    CHECK_EQ(OpenIpcCameraControl::videoModeCommand("16:9 1080p 60 50HzAC"),
             std::string("set_simple_video_mode '16:9 1080p 60 50HzAC'\n"));
    CHECK(OpenIpcCameraControl::videoModeCommand("a'b").empty());
    CHECK(OpenIpcCameraControl::videoModeCommand("a\nb").empty());
    CHECK(OpenIpcCameraControl::videoModeCommand("").empty());
    const std::vector<std::string> lines = OpenIpcCameraControl::replyLines(" 16:9 720p 30\r\n\n4:3 960p 90 \n");
    REQUIRE(lines.size() == 2u);
    CHECK_EQ(lines[0], std::string("16:9 720p 30"));
    CHECK_EQ(lines[1], std::string("4:3 960p 90"));
    CHECK(OpenIpcCameraControl::replyLines("\n \n").empty());
}

TEST(OpenIpcCameraControl, ReadsHttpReplies)
{
    int status = 0;
    std::string body;
    CHECK(OpenIpcCameraControl::parseResponse("HTTP/1.0 200 OK\r\nContent-Length: 3\r\n\r\nabcdef", status, body));
    CHECK_EQ(status, 200);
    CHECK_EQ(body, std::string("abc"));
    CHECK(OpenIpcCameraControl::parseResponse("HTTP/1.0 401 Unauthorized\r\n\r\n", status, body));
    CHECK_EQ(status, 401);
    CHECK(!OpenIpcCameraControl::parseResponse("garbage", status, body));
    CHECK(OpenIpcCameraControl::responseComplete("HTTP/1.0 200 OK\r\ncontent-length: 2\r\n\r\n{}"));
    CHECK(!OpenIpcCameraControl::responseComplete("HTTP/1.0 200 OK\r\nContent-Length: 3\r\n\r\n{}"));
    // Without Content-Length the reply ends when the camera closes.
    CHECK(!OpenIpcCameraControl::responseComplete("HTTP/1.0 401 Unauthorized\r\n\r\n"));
    const std::string request = OpenIpcCameraControl::buildRequest("POST", "/api/v1/config", "12345", "{}");
    CHECK(request.find("POST /api/v1/config HTTP/1.0\r\n") == 0);
    CHECK(request.find("Authorization: Basic cm9vdDoxMjM0NQ==\r\n") != std::string::npos);
    CHECK(request.find("Content-Length: 2\r\n\r\n{}") != std::string::npos);
}

TEST(TunnelTcpClient, ExchangesARequestAndReply)
{
    TcpPair pair;
    pair.server.reply = "HTTP/1.0 401 Unauthorized\r\nWWW-Authenticate: Basic\r\n\r\n";
    std::string reply;
    std::string error;
    const std::string request = OpenIpcCameraControl::buildRequest("GET", "/api/v1/config.json", "x", "");
    REQUIRE(pair.exchange(request, reply, error));
    CHECK_EQ(reply, pair.server.reply);
    CHECK_EQ(pair.server.request, request);
    CHECK_EQ(pair.server.client_mss, TunnelTcpClient::kMss);
    CHECK_EQ(pair.server.syns, 1);
    CHECK_EQ(pair.client.retransmissions(), 0u);
    // Our FIN after the camera's.
    for (int i = 0; i < 100 && pair.server.fins_received == 0; i++)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK_EQ(pair.server.fins_received, 1);
}

TEST(TunnelTcpClient, RecoversLostSegments)
{
    TcpPair pair;
    pair.server.drop_first_syn = true;
    pair.server.drop_first_data = true;
    pair.server.drop_second_reply_segment = true;
    pair.server.reply = "HTTP/1.0 200 OK\r\nContent-Length: 20\r\n\r\n01234567890123456789";
    std::string reply;
    std::string error;
    // A request over several segments of the camera's MSS would be nicer; the request
    // is one segment, so the lost one is all of it.
    REQUIRE(pair.exchange(OpenIpcCameraControl::buildRequest("GET", "/", "x", ""), reply, error));
    CHECK_EQ(reply, pair.server.reply);
    CHECK_EQ(pair.server.syns, 2);
    CHECK(pair.client.retransmissions() >= 2u);
}

TEST(TunnelTcpClient, EndsAtContentLengthWithoutAClose)
{
    TcpPair pair;
    pair.server.keep_open = true;
    pair.server.reply = "HTTP/1.0 200 OK\r\nContent-Length: 5\r\n\r\nhello";
    std::string reply;
    std::string error;
    REQUIRE(pair.exchange("GET / HTTP/1.0\r\n\r\n", reply, error));
    CHECK_EQ(reply, pair.server.reply);
}

TEST(TunnelTcpClient, ReportsRefusalAndTimeout)
{
    {
        TcpPair pair;
        pair.server.refuse = true;
        std::string reply;
        std::string error;
        CHECK(!pair.exchange("GET / HTTP/1.0\r\n\r\n", reply, error));
        CHECK_EQ(error, std::string("Camera refused the connection"));
    }
    {
        TunnelTcpClient client(kGroundIp, kCameraIp, [](const uint8_t*, size_t)
        {
            return true;
        });
        std::string reply;
        std::string error;
        CHECK(!client.exchange(80, "GET /\r\n\r\n", reply, std::chrono::milliseconds(300), nullptr, {}, error));
        CHECK_EQ(error, std::string("No reply from the camera"));
        std::atomic<bool> cancel{true};
        CHECK(!client.exchange(80, "GET /\r\n\r\n", reply, std::chrono::milliseconds(3000), &cancel, {}, error));
        CHECK_EQ(error, std::string("Cancelled"));
    }
}

TEST(OpenIpcCameraControl, TriesThePasswordsInOrder)
{
    FakeMajestic camera;
    OpenIpcCameraControl control(OpenIpcCameraApi::Majestic,
                                 [&camera](uint16_t,
                                           const std::string& request,
                                           std::string& reply,
                                           const std::atomic<bool>*,
                                           std::string& error)
    {
        return camera.exchange(request, reply, error);
    });
    CHECK(control.settings().state == OpenIpcCameraSettingsState::Idle);
    control.load({"12345", "", "12345", "12345678"});
    OpenIpcCameraSettings settings = waitSettled(control);
    REQUIRE(settings.state == OpenIpcCameraSettingsState::Ready);
    CHECK(settings.loaded);
    CHECK_EQ(settings.password, std::string("12345678"));
    CHECK_EQ(settings.values.size, std::string("1920x1080"));
    // Duplicates and empty entries are not tried.
    CHECK_EQ(camera.requests, 2);

    control.load({"12345"});
    settings = waitSettled(control);
    CHECK(settings.state == OpenIpcCameraSettingsState::NeedPassword);
    CHECK_EQ(settings.message, std::string("Camera password not known"));
    CHECK(!settings.loaded);

    control.tryPassword("wrong");
    settings = waitSettled(control);
    CHECK(settings.state == OpenIpcCameraSettingsState::NeedPassword);
    CHECK_EQ(settings.message, std::string("Wrong password"));

    control.tryPassword("12345678");
    settings = waitSettled(control);
    CHECK(settings.state == OpenIpcCameraSettingsState::Ready);

    {
        std::lock_guard<std::mutex> lock(camera.mutex);
        camera.reachable = false;
    }
    control.load({"12345678"});
    settings = waitSettled(control);
    CHECK(settings.state == OpenIpcCameraSettingsState::Unreachable);
    CHECK_EQ(settings.message, std::string("No reply from the camera"));
}

TEST(OpenIpcCameraControl, AppliesASettingAndReadsItBack)
{
    FakeMajestic camera;
    OpenIpcCameraControl control(OpenIpcCameraApi::Majestic,
                                 [&camera](uint16_t,
                                           const std::string& request,
                                           std::string& reply,
                                           const std::atomic<bool>*,
                                           std::string& error)
    {
        const bool ok = camera.exchange(request, reply, error);
        // The camera applies the POST before the next GET.
        std::lock_guard<std::mutex> lock(camera.mutex);
        if (!camera.posts.empty() && camera.posts.back() == "{\"image\":{\"mirror\":true}}")
        {
            const size_t at = camera.json.find("\"mirror\": false");
            if (at != std::string::npos)
            {
                camera.json.replace(at, 15, "\"mirror\": true");
            }
        }
        return ok;
    });
    // Nothing is sent before the settings were loaded.
    control.apply(OpenIpcCameraSetting::Mirror, "true");
    CHECK(control.settings().state == OpenIpcCameraSettingsState::Idle);
    control.load({"12345678"});
    REQUIRE(waitSettled(control).state == OpenIpcCameraSettingsState::Ready);
    control.apply(OpenIpcCameraSetting::Mirror, "true");
    const OpenIpcCameraSettings settings = waitSettled(control);
    CHECK(settings.state == OpenIpcCameraSettingsState::Ready);
    CHECK_EQ(settings.message, std::string("Saved"));
    CHECK(settings.values.mirror);
    REQUIRE(camera.posts.size() == 1u);
    CHECK_EQ(camera.posts[0], std::string("{\"image\":{\"mirror\":true}}"));

    // A password changed on the camera since: ask again.
    {
        std::lock_guard<std::mutex> lock(camera.mutex);
        camera.password = "other";
    }
    control.apply(OpenIpcCameraSetting::Fps, "90");
    CHECK(waitSettled(control).state == OpenIpcCameraSettingsState::NeedPassword);

    control.reset();
    CHECK(control.settings().state == OpenIpcCameraSettingsState::Idle);
    CHECK(!control.settings().loaded);
}

TEST(OpenIpcCameraControl, ReportsAChangeTheCameraIgnored)
{
    // An APFPV majestic answers a POST with 200 and keeps its values: this fake never
    // changes them either.
    FakeMajestic camera;
    OpenIpcCameraControl control(OpenIpcCameraApi::Majestic,
                                 [&camera](uint16_t,
                                           const std::string& request,
                                           std::string& reply,
                                           const std::atomic<bool>*,
                                           std::string& error)
    {
        return camera.exchange(request, reply, error);
    });
    control.load({"12345678"});
    REQUIRE(waitSettled(control).state == OpenIpcCameraSettingsState::Ready);
    control.apply(OpenIpcCameraSetting::Mirror, "true");
    OpenIpcCameraSettings settings = waitSettled(control);
    CHECK(settings.state == OpenIpcCameraSettingsState::Ready);
    CHECK_EQ(settings.message, std::string("Not saved: camera ignored it"));
    CHECK(!settings.values.mirror);
    // alink changes the bitrate on the fly: another value read back is not a refusal.
    control.apply(OpenIpcCameraSetting::Bitrate, "8192");
    CHECK_EQ(waitSettled(control).message, std::string("Saved"));
    // The APFPV settings never reach majestic.
    control.apply(OpenIpcCameraSetting::FlipImage, "true");
    control.apply(OpenIpcCameraSetting::VideoMode, "16:9 720p 30");
    waitSettled(control);
    CHECK_EQ(camera.posts.size(), 2u);
}

TEST(OpenIpcCameraControl, UsesTheApfpvFirmwaresVideoModesAndFlipPage)
{
    using S = OpenIpcCameraSetting;
    FakeApfpvCamera camera;
    OpenIpcCameraControl control(OpenIpcCameraApi::Apfpv,
                                 [&camera](uint16_t port,
                                           const std::string& request,
                                           std::string& reply,
                                           const std::atomic<bool>*,
                                           std::string&)
    {
        return camera.exchange(port, request, reply);
    });
    CHECK(control.settings().api == OpenIpcCameraApi::Apfpv);
    control.load({"12345"});
    OpenIpcCameraSettings settings = waitSettled(control);
    REQUIRE(settings.state == OpenIpcCameraSettingsState::Ready);
    CHECK(settings.api == OpenIpcCameraApi::Apfpv);
    REQUIRE(settings.video_modes.size() == 4u);
    CHECK_EQ(settings.video_modes[2], std::string("16:9 1080p 60 50HzAC"));
    // No mode was set from the list yet.
    CHECK(settings.values.video_mode.empty());

    // majestic's own settings and modes the camera did not list are not sent.
    size_t sent = 0;
    {
        std::lock_guard<std::mutex> lock(camera.mutex);
        sent = camera.requests.size();
    }
    control.apply(S::Size, "1280x720");
    control.apply(S::VideoMode, "16:9 4k 2160p 30");
    CHECK(control.settings().state == OpenIpcCameraSettingsState::Ready);
    {
        std::lock_guard<std::mutex> lock(camera.mutex);
        CHECK_EQ(camera.requests.size(), sent);
    }

    control.apply(S::VideoMode, "4:3 960p 90");
    settings = waitSettled(control);
    CHECK_EQ(settings.message, std::string("Saved"));
    CHECK_EQ(settings.values.video_mode, std::string("4:3 960p 90"));
    CHECK_EQ(settings.values.size, std::string("1280x960"));
    CHECK_EQ(settings.values.fps, 90);

    control.apply(S::FlipImage, "true");
    settings = waitSettled(control);
    CHECK_EQ(settings.message, std::string("Saved"));
    CHECK(settings.values.flip);
    CHECK(settings.values.mirror);
    // The mode is kept while the settings are read back.
    CHECK_EQ(settings.values.video_mode, std::string("4:3 960p 90"));

    // Recording is switched live, not saved: a restart of majestic ends it.
    control.apply(S::Records, "true");
    settings = waitSettled(control);
    CHECK_EQ(settings.message, std::string("Saved"));
    CHECK(settings.values.records);
    {
        std::lock_guard<std::mutex> lock(camera.mutex);
        CHECK(std::find(camera.requests.begin(), camera.requests.end(),
                        "GET /api/v1/set?records.enabled=true HTTP/1.0\r") != camera.requests.end());
    }

    std::lock_guard<std::mutex> lock(camera.mutex);
    for (const std::string& request : camera.requests)
    {
        CHECK(request.compare(0, 5, "POST ") != 0);
    }
}

TEST(OpenIpcCameraControl, ReadsTheUptimeAndTheRadioSwitches)
{
    int64_t uptime = 0;
    CHECK(OpenIpcCameraControl::parseUptime(
        "# HELP node_boot_time_seconds x\nnode_boot_time_seconds 1798446815\nnode_time_seconds 1798448783\n", uptime));
    CHECK_EQ(uptime, static_cast<int64_t>(1968));
    CHECK(!OpenIpcCameraControl::parseUptime("node_time_seconds 1798448783\n", uptime));
    OpenIpcCameraValues values;
    const std::string on = FakeWfbCamera::radioSwitch("stbc", true);
    const std::string off = FakeWfbCamera::radioSwitch("ldpc", false);
    REQUIRE(OpenIpcCameraControl::parseRadio(on + off, values));
    CHECK(values.stbc);
    CHECK(!values.ldpc);
    // A page without one of the switches (another tab, a login page).
    CHECK(!OpenIpcCameraControl::parseRadio(on, values));
    CHECK(!OpenIpcCameraControl::parseRadio("", values));
}

TEST(OpenIpcCameraControl, SavesTheRadioSettingsAndRestartsTheCamera)
{
    using S = OpenIpcCameraSetting;
    FakeWfbCamera camera;
    const auto control = connectTo(camera);
    // Not sent before they were read.
    control->apply(S::Stbc, "false");
    CHECK(control->settings().state == OpenIpcCameraSettingsState::Ready);
    control->loadRadio();
    OpenIpcCameraSettings settings = waitSettled(*control);
    REQUIRE(settings.values.radio == OpenIpcCameraRadioState::Available);
    CHECK(settings.values.stbc);
    CHECK(settings.values.ldpc);
    CHECK(!settings.restart_needed);
    CHECK(settings.message.empty());
    CHECK(camera.posts.empty());

    // Saved, but the camera still transmits with the old value.
    control->apply(S::Stbc, "false");
    settings = waitSettled(*control);
    CHECK_EQ(settings.message, std::string("Saved"));
    CHECK(!settings.values.stbc);
    CHECK(settings.restart_needed);
    REQUIRE(camera.posts.size() == 1u);
    CHECK_EQ(camera.posts[0], std::string("/cgi-bin/wfb.cgi action=update&stbc=0"));

    // Back to the value in use: nothing to restart for.
    control->apply(S::Stbc, "true");
    CHECK(!waitSettled(*control).restart_needed);
    control->apply(S::Ldpc, "false");
    CHECK(waitSettled(*control).restart_needed);
    // Another setting leaves the radio settings as they are, reading all of them again too.
    control->apply(S::Fps, "60");
    CHECK(waitSettled(*control).restart_needed);
    control->load({"12345678"});
    waitSettled(*control);
    control->loadRadio();
    CHECK(waitSettled(*control).restart_needed);

    settings = restartAndWait(*control);
    CHECK(settings.state == OpenIpcCameraSettingsState::Ready);
    CHECK_EQ(settings.message, std::string("Camera restarted"));
    CHECK(!settings.restart_needed);
    CHECK(!settings.values.ldpc);
    CHECK_EQ(camera.posts.back(), std::string("/cgi-bin/restart.cgi restart=1"));
}

// The restart is recognised whichever side of it the image sensor failed on.
TEST(OpenIpcCameraControl, RestartsACameraWhoseSensorFails)
{
    for (const auto& [before, after] : {std::pair{true, false}, std::pair{false, false}, std::pair{false, true}})
    {
        FakeWfbCamera camera;
        camera.sensor = before;
        camera.sensor_after_restart = after;
        const auto control = connectTo(camera);
        control->loadRadio();
        waitSettled(*control);
        control->apply(OpenIpcCameraSetting::Ldpc, "false");
        CHECK(waitSettled(*control).restart_needed);
        const OpenIpcCameraSettings settings = restartAndWait(*control);
        CHECK(settings.state == OpenIpcCameraSettingsState::Ready);
        CHECK_EQ(settings.message, std::string("Camera restarted"));
        CHECK(!settings.restart_needed);
        CHECK(!settings.values.ldpc);
    }
}

TEST(OpenIpcCameraControl, NoticesACameraThatWasSwitchedOffAndOn)
{
    FakeWfbCamera camera;
    const auto control = connectTo(camera);
    control->loadRadio();
    waitSettled(*control);
    control->apply(OpenIpcCameraSetting::Ldpc, "false");
    CHECK(waitSettled(*control).restart_needed);
    {
        std::lock_guard<std::mutex> lock(camera.mutex);
        camera.uptime_s = 30;
    }
    control->loadRadio();
    CHECK(!waitSettled(*control).restart_needed);
}

TEST(OpenIpcCameraControl, ALostReplyIsNoRestart)
{
    FakeWfbCamera camera;
    camera.restarts = false;
    const auto control = connectTo(camera);
    control->loadRadio();
    waitSettled(*control);
    control->apply(OpenIpcCameraSetting::Ldpc, "false");
    waitSettled(*control);
    control->restart();
    {
        std::lock_guard<std::mutex> lock(camera.mutex);
        camera.lost_replies = 1;
    }
    // Still waiting: the camera went quiet once, but its uptime goes on.
    std::this_thread::sleep_for(std::chrono::milliseconds(4000));
    CHECK(control->settings().state == OpenIpcCameraSettingsState::Saving);
    // Leaving the mode ends the wait.
    control->reset();
    CHECK(control->settings().state == OpenIpcCameraSettingsState::Idle);
}

TEST(OpenIpcCameraControl, ACameraWithoutTheRadioPage)
{
    FakeWfbCamera camera;
    camera.has_radio_page = false;
    const auto control = connectTo(camera);
    control->loadRadio();
    OpenIpcCameraSettings settings = waitSettled(*control);
    CHECK(settings.state == OpenIpcCameraSettingsState::Ready);
    CHECK(settings.values.radio == OpenIpcCameraRadioState::Missing);
    CHECK_EQ(settings.message, std::string("Not available on this camera"));
    control->apply(OpenIpcCameraSetting::Stbc, "true");
    waitSettled(*control);
    CHECK(camera.posts.empty());

    // No answer: tried again when the page is opened again.
    {
        std::lock_guard<std::mutex> lock(camera.mutex);
        camera.has_radio_page = true;
        camera.lost_replies = 2;
    }
    control->loadRadio();
    settings = waitSettled(*control);
    CHECK(settings.values.radio == OpenIpcCameraRadioState::Failed);
    CHECK_EQ(settings.message, std::string("No reply from the camera"));
    control->loadRadio();
    CHECK(waitSettled(*control).values.radio == OpenIpcCameraRadioState::Available);
}
