// The wfb-ng link of the OpenIPC WFB-ng mode against a camera made of PixelPilot's
// Transmitter: real session keys and encryption, no radio.

#include "test_framework.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <sodium.h>
#include <unistd.h>

#include "TxFrame.h"
#include "openipc_wfb_frame.h"
#include "openipc_wfb_key.h"
#include "openipc_wfb_link.h"

using namespace gs::openipc;

namespace
{

//===================================================================================
//===================================================================================
// A new key pair of camera and ground station in two files of their own directory.
class KeyFiles
{
public:
    KeyFiles()
        : m_directory(std::filesystem::temp_directory_path() / ("gs_wfb_link_test_" + std::to_string(getpid())))
    {
        std::filesystem::create_directories(m_directory);
        uint8_t camera_public[crypto_box_PUBLICKEYBYTES];
        uint8_t camera_secret[crypto_box_SECRETKEYBYTES];
        uint8_t ground_public[crypto_box_PUBLICKEYBYTES];
        uint8_t ground_secret[crypto_box_SECRETKEYBYTES];
        crypto_box_keypair(camera_public, camera_secret);
        crypto_box_keypair(ground_public, ground_secret);
        write(camera(), camera_secret, ground_public);
        write(ground(), ground_secret, camera_public);
    }

    ~KeyFiles()
    {
        std::error_code error;
        std::filesystem::remove_all(m_directory, error);
    }

    std::string camera() const
    {
        return (m_directory / "drone.key").string();
    }

    std::string ground() const
    {
        return (m_directory / "gs.key").string();
    }

private:
    static void write(const std::string& path, const uint8_t* secret_key, const uint8_t* public_key)
    {
        FILE* file = std::fopen(path.c_str(), "wb");
        CHECK(file != nullptr);
        std::fwrite(secret_key, 1, crypto_box_SECRETKEYBYTES, file);
        std::fwrite(public_key, 1, crypto_box_PUBLICKEYBYTES, file);
        std::fclose(file);
    }

    std::filesystem::path m_directory;
};

//===================================================================================
//===================================================================================
// The camera's video transmitter with one FEC setting; its frames go straight into the
// link. wfb_tx starts a new session in the same way when its FEC is changed.
class CameraVideo final : public Transmitter
{
public:
    CameraVideo(OpenIpcWfbLink& link, int fec_k, int fec_n, const std::string& key_path)
        : Transmitter(fec_k, fec_n, key_path, 0, makeChannelId(kDefaultLinkId, kVideoRadioPort)),
          m_link(link)
    {
    }

    void selectOutput(int /* idx */) override
    {
    }

    void dumpStats(FILE* /* fp */,
                   uint64_t /* ts */,
                   uint32_t& /* injected_packets */,
                   uint32_t& /* dropped_packets */,
                   uint32_t& /* injected_bytes */) override
    {
    }

protected:
    void injectPacket(const uint8_t* buf, size_t size) override
    {
        std::vector<uint8_t> frame(kIeee80211HeaderSize);
        writeWfbIeeeHeader(frame.data(), 0x08, makeChannelId(kDefaultLinkId, kVideoRadioPort), 0);
        frame.insert(frame.end(), buf, buf + size);
        const uint8_t rssi[2] = {60, 60};
        const int8_t snr[2] = {30, 30};
        CHECK(m_link.processFrame(frame.data(), frame.size(), false, rssi, snr) ==
              OpenIpcWfbLink::FrameResult::Authenticated);
    }

private:
    OpenIpcWfbLink& m_link;
};

}

TEST(OpenIpcWfbLink, ImportsGroundKeyAndAuthenticatesCamera)
{
    CHECK(sodium_init() >= 0);
    const KeyFiles keys;
    const auto directory = std::filesystem::path(keys.ground()).parent_path();
    const WfbKeyFiles files{keys.ground() + ".custom", keys.ground() + ".default"};
    std::filesystem::copy_file(keys.camera(), files.bundled);
    CHECK_EQ(files.activePath(), files.bundled);
    CHECK(!files.usesCustomKey());
    const auto input = readUsbKey(directory.string());
    CHECK(input.error.empty());
    CHECK(files.install(input.bytes).empty());
    CHECK(files.usesCustomKey());
    CHECK_EQ(files.activePath(), files.custom);
    CHECK(!files.install(input.bytes.substr(1)).empty());
    CHECK(!files.install(input.bytes + "x").empty());
    CHECK(!files.install(std::string(64, '\0')).empty());

    OpenIpcWfbLink link;
    std::string error;
    CHECK(link.init(files.activePath(), kDefaultLinkId, {}, error));
    CameraVideo camera(link, 2, 3, keys.camera());
    camera.sendSessionKey();
    CHECK(files.restore().empty());
    CHECK_EQ(files.activePath(), files.bundled);
    CHECK(!std::filesystem::exists(files.custom));
    CHECK(files.install(input.bytes).empty());
    std::filesystem::remove(files.bundled);
    CHECK(!files.restore().empty());
    CHECK_EQ(files.activePath(), files.custom);
}

TEST(OpenIpcWfbLink, ReportsTheFecOfTheCamera)
{
    CHECK(sodium_init() >= 0);
    const KeyFiles keys;
    OpenIpcWfbLink link;
    size_t received = 0;
    OpenIpcWfbLink::Callbacks callbacks;
    callbacks.video_rtp = [&received](const uint8_t*, size_t)
    {
        received++;
    };
    std::string error;
    CHECK(link.init(keys.ground(), kDefaultLinkId, callbacks, error));

    // Not known before the camera's first session key.
    link.collectStatistics();
    CHECK_EQ(link.counters().video_fec_k, 0u);
    CHECK_EQ(link.counters().video_fec_n, 0u);

    const std::vector<uint8_t> payload(200, 0x5a);
    CameraVideo strong(link, 10, 15, keys.camera());
    strong.sendSessionKey();
    for (int i = 0; i < 20; i++)
    {
        strong.sendPacket(payload.data(), payload.size(), 0);
    }
    link.collectStatistics();
    CHECK_EQ(link.counters().video_fec_k, 10u);
    CHECK_EQ(link.counters().video_fec_n, 15u);
    CHECK_EQ(received, static_cast<size_t>(20));

    // alink takes another profile: the FEC changes with the new session.
    CameraVideo weak(link, 2, 3, keys.camera());
    weak.sendSessionKey();
    weak.sendPacket(payload.data(), payload.size(), 0);
    weak.sendPacket(payload.data(), payload.size(), 0);
    link.collectStatistics();
    CHECK_EQ(link.counters().video_fec_k, 2u);
    CHECK_EQ(link.counters().video_fec_n, 3u);
    CHECK_EQ(received, static_cast<size_t>(22));
}
