#pragma once
#include <rdk/compositeinput_ipc/ipc.h>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

namespace rdk::playback {
struct Identity {
    compositeinput_ipc::SourceKind source = compositeinput_ipc::SourceKind::Composite;
    std::int32_t port = 0;
};
struct Endpoint { std::string socket; uid_t consumerUid = 0; };
struct Configuration {
    Identity identity;
    std::optional<Endpoint> video, audio;
};
// Absent group disables that endpoint; partial groups fail. No HDMI fallback.
bool compositeConfiguration(std::int32_t port, Configuration* output, std::string* error);
std::string compositeAssetRoot();
struct Video {
    std::string path, pixelFormat = "I420";
    std::uint32_t width = 0, height = 0, stride = 0;
    std::uint32_t fpsNumerator = 0, fpsDenominator = 0;
    std::uint64_t frameCount = 0, frameBytes = 0, assetBytes = 0;
};
struct Audio {
    std::string path, sampleFormat = "S16LE";
    std::uint32_t sampleRate = 0, channels = 0, blockFrames = 0;
    std::uint64_t blockBytes = 0;
};
struct Profile {
    Identity identity;
    std::uint32_t schemaVersion = 1;
    bool enabled = false, loop = false;
    std::string mode;
    std::optional<Video> video;
    std::optional<Audio> audio;
};
// Pure validation, recomputes derived sizes and normalizes cadence.
bool validate(Profile* profile, std::string* error);
struct Prepared {
    // Reservation outlives buffers, including snapshots held by future producers.
    std::shared_ptr<void> reservation;
    Profile profile;
    std::vector<std::uint8_t> video, audio;
    std::uint64_t audioSampleFrames = 0, revision = 0;
};
bool prepare(const Profile&, const std::string& root,
             std::shared_ptr<const Prepared>* output, std::string* error);
class Store final {
public:
    using Reporter = std::function<void(const std::string&)>;
    explicit Store(std::string root, Reporter reporter = {});
    ~Store();
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;
    std::uint64_t submit(Profile);
    std::shared_ptr<const Prepared> snapshot(bool* requested = nullptr) const;
    void waitIdle();
private:
    void run();
    std::string root_;
    Reporter reporter_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    bool stopping_ = false, busy_ = false, requested_ = false;
    std::uint64_t revision_ = 0;
    std::optional<Profile> pending_;
    std::shared_ptr<const Prepared> current_;
    std::thread worker_;
};
}
