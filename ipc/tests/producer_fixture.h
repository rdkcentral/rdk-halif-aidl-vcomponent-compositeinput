#pragma once
#include <rdk/compositeinput_ipc/producer.h>
#include <rdk/compositeinput_ipc/media_session.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) throw std::runtime_error("check failed line " + std::to_string(__LINE__) + ": " #x); } while (0)

namespace fixture {
using namespace rdk::playback;
using namespace rdk::compositeinput_ipc;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct Temp {
    std::string root;
    Temp() {
        char pattern[] = "/tmp/composite-producer-XXXXXX";
        auto* p = mkdtemp(pattern); CHECK(p); root = p;
    }
    ~Temp() { std::filesystem::remove_all(root); }
    void file(const std::string& name, const std::vector<std::uint8_t>& bytes) {
        std::ofstream out(root + "/" + name, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()), bytes.size()); CHECK(out.good());
    }
};
inline Profile profile(Temp& t, int port = 0, bool audio = true) {
    Profile p; p.enabled = p.loop = true; p.mode = "raw_loop"; p.identity.port = port;
    Video v; v.path = t.root + "/video"; v.width = v.height = v.stride = 2;
    v.fpsNumerator = 25; v.fpsDenominator = 1; v.frameCount = 3; p.video = v;
    std::vector<std::uint8_t> video;
    for (int value : {11, 22, 33}) video.insert(video.end(), 6, value);
    t.file("video", video);
    if (audio) {
        Audio a; a.path = t.root + "/audio"; a.sampleRate = 48000;
        a.channels = 1; a.blockFrames = 480; p.audio = a;
        // Two PCM blocks, deliberately unequal loop length to 3 video frames.
        std::vector<std::uint8_t> pcm(1920, 44);
        std::fill(pcm.begin() + 960, pcm.end(), 55); t.file("audio", pcm);
    }
    std::string error; CHECK(validate(&p, &error)); return p;
}
inline std::shared_ptr<const Prepared> prepared(Temp& t, int port = 0, bool audio = true,
                                               std::uint32_t numerator = 25,
                                               std::uint32_t denominator = 1) {
    auto p = profile(t, port, audio);
    p.video->fpsNumerator = numerator; p.video->fpsDenominator = denominator;
    std::shared_ptr<const Prepared> result; std::string error;
    CHECK(prepare(p, t.root, &result, &error)); return result;
}
inline Configuration config(const Temp& t, int port = 0) {
    Configuration c; c.identity.port = port;
    c.video = Endpoint{t.root + "/video.sock", getuid()};
    c.audio = Endpoint{t.root + "/audio.sock", getuid()}; return c;
}
inline MediaLimits limits() {
    MediaLimits l; l.maxPoolBytes = 1024 * 1024; l.maxSlots = 3;
    l.maxWidth = l.maxHeight = l.maxStride = 64;
    l.maxSampleRate = 96000; l.maxChannels = 2; l.maxBlockFrames = 4096;
    l.lease = Timeout{1000}; return l;
}
inline std::unique_ptr<MediaConsumerSession> consumer(
        const std::string& path, int port, MediaKind media = MediaKind::Video,
        SourceKind source = SourceKind::Composite) {
    return std::make_unique<MediaConsumerSession>(
        Client::connect(path, getuid(), Timeout{1000}), source, port, media, limits(),
        media == MediaKind::Video ? MediaSessionProfile::NativeI420V2
                                 : MediaSessionProfile::LegacyV1, Timeout{1000});
}
struct Sample { Frame frame; std::vector<std::uint8_t> bytes; };
inline Sample sample(MediaConsumerSession& consumer) {
    const auto deadline = Clock::now() + 2s;
    while (Clock::now() < deadline) {
        auto e = consumer.poll(Timeout{50});
        if (!e) continue;
        if (e->type == MediaEventType::Frame) {
            auto view = e->frame->view();
            Sample result{e->frame->metadata(), {view.data, view.data + view.size}};
            consumer.release(*e->frame); return result;
        }
        CHECK(e->type != MediaEventType::Flush && e->type != MediaEventType::Detached);
    }
    throw std::runtime_error("Timed out waiting for Composite media");
}
inline void retired(MediaConsumerSession& consumer) {
    bool flush = false;
    const auto deadline = Clock::now() + 2s;
    while (Clock::now() < deadline) {
        auto e = consumer.poll(Timeout{25});
        if (!e) continue;
        if (e->type == MediaEventType::Frame) consumer.release(*e->frame, true);
        if (e->type == MediaEventType::Flush) {
            consumer.acknowledgeFlush(); flush = true;
        }
        if (e->type == MediaEventType::Detached) { CHECK(flush); return; }
    }
    throw std::runtime_error("Timed out retiring Composite media");
}
inline void stop(ProducerRun& run, MediaConsumerSession* video = nullptr,
                 MediaConsumerSession* audio = nullptr) {
    const auto begin = Clock::now();
    auto stopping = std::async(std::launch::async, [&] { run.stop(); });
    if (video) retired(*video);
    if (audio) retired(*audio);
    stopping.get(); CHECK(Clock::now() - begin < 1500ms);
}
} // namespace fixture
