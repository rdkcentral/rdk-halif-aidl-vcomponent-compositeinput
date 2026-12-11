#include <rdk/compositeinput_ipc/playback.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace rdk::playback {
namespace {
constexpr std::uint64_t MiB = 1024 * 1024, ProfileLimit = 160 * MiB, ProcessLimit = 384 * MiB;
std::atomic<std::uint64_t> reserved{0};
void require(bool ok, const char* error) { if (!ok) throw std::runtime_error(error); }
std::uint64_t product(std::uint64_t a, std::uint64_t b) {
    require(!b || a <= UINT64_MAX / b, "layout: arithmetic overflow");
    return a * b;
}
std::vector<std::string> components(const std::string& path) {
    require(path.size() > 1 && path.size() <= 4095 && path.front() == '/' &&
            path.back() != '/' && path.find(':') == std::string::npos, "path: absolute local path required");
    for (unsigned char c : path) require(c >= 32 && c != 127, "path: control character");
    std::vector<std::string> parts;
    for (std::size_t begin = 1; begin < path.size();) {
        auto end = path.find('/', begin);
        auto part = path.substr(begin, end - begin);
        require(!part.empty() && part != "." && part != "..", "path: empty/dot component");
        parts.push_back(part);
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    return parts;
}
struct Reservation {
    std::uint64_t bytes;
    explicit Reservation(std::uint64_t n) : bytes(n) {
        auto old = reserved.load();
        do { require(bytes <= ProcessLimit - old, "assets: process 384 MiB budget exceeded"); }
        while (!reserved.compare_exchange_weak(old, old + bytes));
    }
    ~Reservation() { reserved.fetch_sub(bytes); }
};
struct Fd {
    int fd;
    explicit Fd(int value) : fd(value) { require(fd >= 0, "assets: safe open failed"); }
    ~Fd() { close(fd); }
    Fd(const Fd&) = delete;
};
int openAsset(const std::string& root, const std::string& path) {
    const auto roots = components(root), parts = components(path);
    require(parts.size() > roots.size() &&
            std::equal(roots.begin(), roots.end(), parts.begin()), "assets: outside approved root");
    Fd dir(open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        Fd next(openat(dir.fd, parts[i].c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        std::swap(dir.fd, next.fd);
    }
    return openat(dir.fd, parts.back().c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
}
struct Asset {
    Fd file;
    struct stat before{};
    Asset(const std::string& root, const std::string& path) : file(openAsset(root, path)) {
        require(fstat(file.fd, &before) == 0 && S_ISREG(before.st_mode) && before.st_size > 0,
                "assets: nonempty regular file required");
        require(size() <= ProfileLimit, "assets: file exceeds 160 MiB");
    }
    std::uint64_t size() const { return static_cast<std::uint64_t>(before.st_size); }
    void stable() const {
        struct stat after{};
        require(fstat(file.fd, &after) == 0 && before.st_dev == after.st_dev &&
            before.st_ino == after.st_ino && before.st_size == after.st_size &&
            before.st_mtim.tv_sec == after.st_mtim.tv_sec && before.st_mtim.tv_nsec == after.st_mtim.tv_nsec &&
            before.st_ctim.tv_sec == after.st_ctim.tv_sec && before.st_ctim.tv_nsec == after.st_ctim.tv_nsec,
            "assets: file changed during preparation");
    }
    void copy(std::vector<std::uint8_t>& bytes) {
        bytes.resize(size());
        for (std::size_t done = 0; done < bytes.size();) {
            auto n = read(file.fd, bytes.data() + done, bytes.size() - done);
            if (n < 0 && errno == EINTR) continue;
            require(n > 0, "assets: short/failed read");
            done += static_cast<std::size_t>(n);
        }
        stable();
    }
};
template<class F> bool checked(std::string* error, F fn) {
    try { fn(); if (error) error->clear(); return true; }
    catch (const std::exception& e) { if (error) *error = std::string(e.what()).substr(0, 256); }
    catch (...) { if (error) *error = "playback: resource failure"; }
    return false;
}
void validateProfile(Profile& p) {
    require((p.identity.source == compositeinput_ipc::SourceKind::Composite ||
             p.identity.source == compositeinput_ipc::SourceKind::Hdmi) &&
            p.identity.port >= 0, "identity: invalid source/port");
    require(p.schemaVersion == 1, "schemaVersion: expected 1");
    if (!p.enabled) {
        require(!p.video && !p.audio && p.mode.empty() && !p.loop, "disabled: media fields forbidden");
        return;
    }
    require(p.mode == "raw_loop" && p.loop && p.video.has_value(), "profile: raw_loop video and loop=true required");
    auto& v = *p.video;
    components(v.path);
    require(v.pixelFormat == "I420" && v.width && v.height && v.width <= 8192 && v.height <= 8192 &&
            !(v.width & 1) && !(v.height & 1) && v.stride == v.width,
            "video: tightly packed even I420 required");
    auto luma = product(v.width, v.height);
    v.frameBytes = luma + luma / 2;
    require(v.frameBytes <= 64 * MiB && v.frameCount, "video: invalid frame count/64 MiB frame cap");
    v.assetBytes = product(v.frameBytes, v.frameCount);
    require(v.assetBytes <= ProfileLimit, "video: 160 MiB cap");
    require(v.fpsNumerator && v.fpsDenominator &&
            std::uint64_t(v.fpsNumerator) * 60 >= v.fpsDenominator &&
            v.fpsNumerator <= std::uint64_t(v.fpsDenominator) * 240,
            "video: cadence outside 1/60..240 fps");
    auto gcd = std::gcd(v.fpsNumerator, v.fpsDenominator);
    v.fpsNumerator /= gcd; v.fpsDenominator /= gcd;
    if (p.audio) {
        auto& a = *p.audio;
        components(a.path);
        constexpr std::uint32_t rates[] = {8000,11025,16000,22050,24000,32000,44100,48000,88200,96000};
        require(a.sampleFormat == "S16LE" &&
                std::find(std::begin(rates), std::end(rates), a.sampleRate) != std::end(rates) &&
                a.channels >= 1 && a.channels <= 2 && a.blockFrames && a.blockFrames <= 4096 &&
                std::uint64_t(a.blockFrames) * 1000 >= std::uint64_t(a.sampleRate) * 10 &&
                std::uint64_t(a.blockFrames) * 1000 <= std::uint64_t(a.sampleRate) * 80,
                "audio: unsupported S16LE rate/channels or 10..80ms block (max 4096)");
        a.blockBytes = product(a.blockFrames, a.channels * 2);
    }
}
std::optional<Endpoint> endpoint(const std::string& prefix) {
    const auto* socket = std::getenv((prefix + "_SOCKET").c_str());
    const auto* uid = std::getenv((prefix + "_CONSUMER_UID").c_str());
    if (!socket && !uid) return {};
    require(socket && *socket && uid && *uid, "endpoint: incomplete socket/UID group");
    components(socket);
    require(std::string(socket).size() < 108, "endpoint: socket path too long");
    std::uint64_t number = 0;
    for (const unsigned char c : std::string(uid)) {
        require(c >= '0' && c <= '9' && number <= (std::numeric_limits<uid_t>::max() - (c - '0')) / 10,
                "endpoint: invalid UID");
        number = number * 10 + c - '0';
    }
    return Endpoint{socket, static_cast<uid_t>(number)};
}
}
std::string compositeAssetRoot() {
    const auto* root = std::getenv("COMPOSITEINPUT_AV_ASSET_ROOT");
    return root && *root ? root : "/run/compositeinput";
}
bool compositeConfiguration(std::int32_t port, Configuration* output, std::string* error) {
    return checked(error, [&] {
        require(output && port >= 0, "configuration: invalid output/port");
        Configuration c; c.identity = {compositeinput_ipc::SourceKind::Composite, port};
        const auto prefix = "COMPOSITEINPUT_PORT_" + std::to_string(port);
        c.video = endpoint(prefix + "_VIDEO"); c.audio = endpoint(prefix + "_PCM");
        require(!c.audio || c.video.has_value(), "endpoint: PCM requires video configuration");
        require(!c.audio || c.audio->socket != c.video->socket, "endpoint: audio/video socket collision");
        *output = std::move(c);
    });
}
bool validate(Profile* profile, std::string* error) {
    return checked(error, [&] { require(profile, "profile: null output"); auto p = *profile;
        validateProfile(p); *profile = std::move(p); });
}
bool prepare(const Profile& input, const std::string& root,
             std::shared_ptr<const Prepared>* output, std::string* error) {
    return checked(error, [&] {
        require(output, "assets: null output");
        auto p = input; validateProfile(p);
        require(p.enabled, "assets: enabled profile required");
        Asset video(root, p.video->path);
        require(video.size() == p.video->assetBytes, "video: exact asset size mismatch");
        std::unique_ptr<Asset> audio;
        auto total = video.size();
        if (p.audio) {
            audio = std::make_unique<Asset>(root, p.audio->path);
            require(audio->size() % p.audio->blockBytes == 0, "audio: exact block/frame alignment required");
            total += audio->size();
        }
        require(total <= ProfileLimit, "assets: combined 160 MiB profile cap");
        auto reservation = std::make_shared<Reservation>(total);
        auto candidate = std::make_shared<Prepared>();
        candidate->reservation = std::move(reservation);
        candidate->profile = std::move(p);
        video.copy(candidate->video);
        if (audio) {
            audio->copy(candidate->audio);
            candidate->audioSampleFrames = audio->size() / (candidate->profile.audio->channels * 2);
            audio->stable();
        }
        video.stable();
        *output = std::move(candidate);
    });
}
Store::Store(std::string root, Reporter reporter) : root_(std::move(root)), reporter_(std::move(reporter)),
    worker_(&Store::run, this) {}
Store::~Store() {
    { std::lock_guard<std::mutex> lock(mutex_); stopping_ = true; pending_.reset(); ++revision_; }
    changed_.notify_all();
    worker_.join();
}
std::uint64_t Store::submit(Profile p) {
    std::lock_guard<std::mutex> lock(mutex_);
    require(revision_ < UINT64_MAX, "revision: exhausted");
    ++revision_; requested_ = p.enabled;
    if (p.enabled) pending_ = std::move(p);
    else { pending_.reset(); current_.reset(); }
    changed_.notify_all();
    return revision_;
}
std::shared_ptr<const Prepared> Store::snapshot(bool* requested) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (requested) *requested = requested_;
    return current_;
}
void Store::waitIdle() {
    std::unique_lock<std::mutex> lock(mutex_);
    changed_.wait(lock, [&] { return !pending_ && !busy_; });
}
void Store::run() {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        changed_.wait(lock, [&] { return stopping_ || pending_.has_value(); });
        if (stopping_) return;
        auto p = std::move(*pending_); pending_.reset();
        const auto revision = revision_;
        busy_ = true;
        lock.unlock();
        std::shared_ptr<const Prepared> candidate;
        std::string error;
        bool ready = prepare(p, root_, &candidate, &error);
        std::string report;
        lock.lock();
        if (!stopping_ && revision == revision_) {
            if (ready) {
                // Only this worker owns the unpublished candidate here.
                std::const_pointer_cast<Prepared>(candidate)->revision = revision;
                current_ = std::move(candidate);
            }
            report = "source=" + std::to_string(static_cast<unsigned>(p.identity.source)) +
                " port=" + std::to_string(p.identity.port) + " requested_revision=" + std::to_string(revision) +
                " retained_revision=" + std::to_string(current_ ? current_->revision : 0) +
                (ready ? " prepared_not_activated" : " preparation_rejected: " + error);
        }
        // Reporters may snapshot/submit; never invoke them under the worker mutex.
        lock.unlock();
        try { if (!report.empty() && reporter_) reporter_(report); } catch (...) {}
        lock.lock();
        busy_ = false; changed_.notify_all();
    }
}
}
