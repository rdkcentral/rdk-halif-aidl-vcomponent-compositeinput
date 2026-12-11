#include "utility/vcomponent_CompositeInputAvProfile.h"
#include <iostream>
#include <stdexcept>
using namespace com::rdk::hal::compositeinput;
#define CHECK(x) do { if (!(x)) throw std::runtime_error("check failed line " + std::to_string(__LINE__) + ": " #x); } while (0)
const std::string good = R"(compositeinput:
  command: stream_playback
  params:
    schemaVersion: 1
    port: 0
    enabled: true
    mode: raw_loop
    loop: true
    video:
      path: /run/compositeinput/video.i420
      pixelFormat: I420
      width: 720
      height: 576
      stride: 720
      frameCount: 1
      fpsNumerator: 50
      fpsDenominator: 2
)";
std::string replace(std::string s, const std::string& from, const std::string& to) {
    auto i = s.find(from); CHECK(i != std::string::npos); s.replace(i, from.size(), to); return s;
}
bool parse(const std::string& yaml, AvPlaybackProfile* p, AvProfilePolicy policy) {
    auto* kvp = ut_kvp_createInstance(); CHECK(kvp);
    std::string input = yaml, error;
    bool result = false;
    if (ut_kvp_openMemory(kvp, input.data(), input.size()) == UT_KVP_STATUS_SUCCESS)
        result = parseCompositeInputAvProfile(kvp, policy, p, &error);
    ut_kvp_destroyInstance(kvp);
    return result;
}
int main() {
    try {
        AvProfilePolicy policy; policy.portExists = [](std::int32_t id) { return id == 0; };
        AvPlaybackProfile p;
        CHECK(parse(good, &p, policy)); CHECK(p.video->fpsNumerator == 25);
        CHECK(p.identity.source == ::rdk::compositeinput_ipc::SourceKind::Composite && !p.audio);
        const auto reject = [&](const std::string& text) {
            auto prior = p;
            CHECK(!parse(text, &p, policy));
            CHECK(p.enabled == prior.enabled && p.video->path == prior.video->path);
        };
        for (auto change : {
            std::pair{"schemaVersion: 1","schemaVersion: 2"}, {"port: 0","port: -1"},
            {"port: 0","port: 1"}, {"enabled: true","enabled: yes"},
            {"width: 720","width: 721"}, {"height: 576","height: 0"},
            {"stride: 720","stride: 724"}, {"stride: 720","strideBytes: 720"},
            {"fpsDenominator: 2","fpsDenominator: 0"}, {"fpsNumerator: 50","fpsNumerator: 4294967296"},
            {"mode: raw_loop","mode: encoded"}, {"loop: true","loop: false"},
            {"frameCount: 1","frameCount: 18446744073709551616"},
            {"pixelFormat: I420","pixelFormat: RGBA8888_BYTES"},
            {"path: /run/compositeinput/video.i420","path: /run/compositeinput/../video.i420"},
            {"width: 720","width: [720]"}, {"width: 720","width: {a: 720}"},
            {"width: 720","width: 720\n      width: 722"},
            {"width: 720","width: 0720"}, {"width: 720","width: +720"}, {"width: 720","width: 7.2e2"}
        }) reject(replace(good, change.first, change.second));
        // ut_kvp exposes path lookups only: unrecognised fields, tags and aliases are tolerated,
        // provided every required value still validates as plain text.
        for (auto change : {
            std::pair{"width: 720","width: 720\n      unknown: 1"},
            {"width: 720","width: !!int 720"},
            {"width: 720","width: &size 720\n      evil: *size"}
        }) CHECK(parse(replace(good, change.first, change.second), &p, policy) && p.video->width == 720);
        // An embedded NUL truncates the scalar; nothing after it can reach the profile.
        if (parse(replace(good, "path: /run/compositeinput/video.i420",
                          R"(path: "/run/compositeinput/evil\0tail")"), &p, policy))
            CHECK(p.video->path.find("tail") == std::string::npos);
        auto unsupported = policy; unsupported.videoSupported = [](auto, const auto&) { return false; };
        CHECK(!parse(good, &p, unsupported));
        const std::string audio = R"(    audio:
      enabled: true
      path: /run/compositeinput/audio.s16le
      sampleFormat: S16LE
      sampleRate: 48000
      channels: 2
      blockFrames: 480
)";
        CHECK(parse(good + audio, &p, policy) && p.audio && p.audio->blockBytes == 1920);
        for (auto change : {
            std::pair{"sampleRate: 48000","sampleRate: 192000"}, {"sampleRate: 48000","sampleRateHz: 48000"},
            {"sampleFormat: S16LE","sampleFormat: S32LE"}, {"channels: 2","channels: 3"},
            {"blockFrames: 480","blockFrames: 479"}, {"blockFrames: 480","blockFrames: 4097"}
        }) reject(good + replace(audio, change.first, change.second));
        CHECK(parse(good + "    audio: {enabled: false}\n", &p, policy) && !p.audio);
        reject(good + "    audio: {enabled: false, channels: 2}\n");
        reject(good + "    audio: {}\n");
        reject(replace(good, "path: /run/compositeinput/video.i420", "path: /" + std::string(4096, 'x')));
        reject(good + "    unknown: " + std::string(66000, 'x') + "\n");
        const std::string disable = "compositeinput: {command: stream_playback, params: {schemaVersion: 1, port: 0, enabled: false}}";
        CHECK(parse(disable, &p, policy) && !p.enabled && !p.video);
        CHECK(!parse(replace(disable, "enabled: false", "enabled: false, loop: true"), &p, policy));
        std::cout << "strict Composite parser: passed\n";
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
