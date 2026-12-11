#include <rdk/compositeinput_ipc/producer.h>
#include <rdk/compositeinput_ipc/media_session.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <system_error>

namespace rdk::playback {
namespace {
using namespace compositeinput_ipc;
using Clock = std::chrono::steady_clock;
constexpr Timeout ioTimeout{20}, handshakeTimeout{250}, flushTimeout{250}, peerLease{1000};
constexpr std::uint32_t slots = 3;
constexpr std::uint64_t nanosecondsPerSecond =
    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::seconds{1}).count();

// Exact integer arithmetic prevents cumulative
// cadence or modular asset-offset overflow, even for long-running sessions.
std::uint64_t scaled(std::uint64_t value, std::uint64_t numerator, std::uint64_t denominator) {
#if defined(__SIZEOF_INT128__)
    __extension__ using Wide = unsigned __int128;
    const Wide result = Wide(value) * numerator / denominator;
    if (result > UINT64_MAX) throw std::overflow_error("Composite media timeline exhausted");
    return static_cast<std::uint64_t>(result);
#else
    const auto whole = numerator / denominator;
    const auto fraction = numerator % denominator;
    std::uint64_t result = 0, remainder = 0;
    const auto add = [&](std::uint64_t amount) {
        if (amount > UINT64_MAX - result)
            throw std::overflow_error("Composite media timeline exhausted");
        result += amount;
    };
    // Both operands are below denominator; subtract before adding to avoid overflow.
    const auto addRemainder = [&](std::uint64_t amount) {
        if (remainder >= denominator - amount) {
            remainder -= denominator - amount;
            add(1);
        } else {
            remainder += amount;
        }
    };
    // Long multiplication/division, retaining only the quotient and remainder.
    for (unsigned bit = 64; bit-- > 0;) {
        add(result);
        addRemainder(remainder);
        if ((value >> bit) & 1) {
            add(whole);
            addRemainder(fraction);
        }
    }
    return result;
#endif
}
std::uint64_t nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now().time_since_epoch()).count();
}
struct Timeline {
    struct Snapshot { bool eligible; std::uint64_t epoch, origin, now; };
    std::mutex mutex;
    bool eligible = false;
    std::uint64_t epoch = 0, origin = 0;
    void set(bool value) noexcept {
        std::lock_guard<std::mutex> lock(mutex);
        if (value == eligible) return;
        // Exhaustion fails closed, never wraps into an old generation.
        if (epoch == UINT64_MAX - 1) { eligible = false; return; }
        ++epoch;
        if (value) origin = nowNs();
        eligible = value;
    }
    Snapshot snapshot() {
        std::lock_guard<std::mutex> lock(mutex);
        return {eligible, epoch, origin, nowNs()};
    }
    template <typename Publish>
    bool publishIfCurrent(std::uint64_t expectedEpoch, Publish&& publish) {
        // The worker holds only this timeline lock during IPC, never the port
        // mutex. set() waits for an in-flight commit before invalidating it.
        std::lock_guard<std::mutex> lock(mutex);
        return eligible && epoch == expectedEpoch && publish();
    }
};

struct Worker {
    std::shared_ptr<const Prepared> retained;
    std::shared_ptr<Timeline> timeline;
    Endpoint endpoint;
    MediaKind media;
    MediaFormat format{};
    std::size_t unitBytes;
    std::shared_ptr<StatusSource> source;
    std::shared_ptr<MediaStream> stream;
    std::unique_ptr<Server> server;
    std::atomic<bool> stopping{false};
    std::thread thread;
    std::mutex waitMutex;
    std::condition_variable wake;
    std::uint64_t observedEpoch = UINT64_MAX;
    std::uint64_t published = 0, skipped = 0, sessions = 0, failures = 0;
    Clock::time_point nextReport{};

    Worker(std::shared_ptr<const Prepared> bytes, std::shared_ptr<Timeline> clock,
           Endpoint target, MediaKind kind)
        : retained(std::move(bytes)), timeline(std::move(clock)),
          endpoint(std::move(target)), media(kind) {
        const auto& p = retained->profile;
        if (media == MediaKind::Video) {
            const auto& v = *p.video;
            format.format = 3;
            format.width = v.width; format.height = v.height; format.stride = v.stride;
            format.fpsNumerator = v.fpsNumerator; format.fpsDenominator = v.fpsDenominator;
            unitBytes = v.frameBytes;
        } else {
            const auto& a = *p.audio;
            format.format = 2;
            format.sampleRate = a.sampleRate; format.channels = a.channels;
            format.blockFrames = a.blockFrames;
            unitBytes = a.blockBytes;
        }
        source = std::make_shared<StatusSource>(status(timeline->snapshot()));
        stream = std::make_shared<MediaStream>(source, media, format, slots,
            unitBytes * slots + 4096,
            media == MediaKind::Video ? MediaSessionProfile::NativeI420V2
                                     : MediaSessionProfile::LegacyV1);
        // Bind synchronously so partial endpoint/thread failures roll back start.
        server = std::make_unique<Server>(endpoint.socket, 0660, 1);
    }
    ~Worker() { requestStop(); join(); }
    void start() { thread = std::thread([this] { run(); }); }
    void requestStop() noexcept { stopping = true; wake.notify_all(); }
    void join() noexcept {
        if (thread.joinable()) thread.join();
        server.reset();
    }
    Status status(const Timeline::Snapshot& time) const {
        Status s;
        s.source = SourceKind::Composite;
        s.port = retained->profile.identity.port;
        s.lifecycle = "STARTED"; s.profile = ProfileState::Ready;
        s.connected = time.eligible;
        s.signal = time.eligible ? StatusSignal::Locked : StatusSignal::NoSignal;
        s.sourceReady = time.eligible; s.generation = time.epoch + 1;
        s.formats = {format.format};
        return s;
    }
    Timeline::Snapshot reconcile() {
        const auto time = timeline->snapshot();
        if (time.epoch != observedEpoch) {
            source->update(status(time));
            observedEpoch = time.epoch;
        }
        return time;
    }
    void report(const std::exception& error) noexcept {
        ++failures;
        if (Clock::now() < nextReport) return;
        nextReport = Clock::now() + std::chrono::seconds(1);
        std::fprintf(stderr, "Composite producer port=%d revision=%llu media=%u failure=%s\n",
            retained->profile.identity.port, static_cast<unsigned long long>(retained->revision),
            unsigned(media), error.what());
    }
    void finish(MediaProducerSession& session) noexcept {
        try {
            if (session.closed()) return;
            session.flush(0, ioTimeout);
            const auto deadline = Clock::now() + flushTimeout;
            while (!session.closed() && Clock::now() < deadline) session.pump(Timeout{5});
            // Session destruction retains the IPC layer's fail-closed quarantine
            // when FLUSHED did not prove remote retirement.
        } catch (const std::exception& error) { report(error); }
    }
    bool copyUnit(std::vector<std::uint8_t>& out, std::uint64_t unit) {
        const auto& bytes = media == MediaKind::Video ? retained->video : retained->audio;
        // Preparation guarantees whole units; modulo before multiplication.
        const auto offset = (unit % (bytes.size() / unitBytes)) * unitBytes;
        for (std::size_t done = 0; done < unitBytes && !stopping;) {
            const auto count = std::min<std::size_t>(65536, unitBytes - done);
            std::memcpy(out.data() + done, bytes.data() + offset + done, count);
            done += count;
        }
        return !stopping;
    }
    void serve(Connection connection) {
        reconcile();
        MediaProducerSession session(std::move(connection), stream, endpoint.consumerUid,
                                     peerLease, handshakeTimeout);
        ++sessions;
        std::vector<std::uint8_t> bytes(unitBytes);
        std::uint64_t lastUnit = 0;
        bool haveLastUnit = false;
        std::uint64_t lastEpoch = UINT64_MAX;
        auto pingAt = Clock::now() + session.lease() / 3;
        try {
            while (!stopping && !session.closed()) {
                const auto time = reconcile();
                session.pump(Timeout{1});
                if (session.closed()) break;
                if (Clock::now() >= pingAt) {
                    session.ping(ioTimeout);
                    pingAt = Clock::now() + session.lease() / 3;
                }
                if (time.epoch != lastEpoch) {
                    haveLastUnit = false; lastEpoch = time.epoch;
                }
                if (time.eligible && session.active()) {
                    const bool audio = media == MediaKind::Audio;
                    const auto numerator = audio ? format.sampleRate : format.fpsNumerator;
                    const auto denominator = nanosecondsPerSecond *
                        (audio ? format.blockFrames : format.fpsDenominator);
                    const auto unit = scaled(time.now - time.origin, numerator, denominator);
                    if ((!haveLastUnit || unit > lastUnit) && copyUnit(bytes, unit)) {
                        const auto begin = scaled(unit, denominator, numerator);
                        const auto end = scaled(unit + 1, denominator, numerator);
                        // Refresh the worker-owned StatusSource before entering
                        // the gate; invalidation and the complete publication
                        // commit must not interleave after the final epoch check.
                        const auto current = reconcile();
                        if (current.eligible && current.epoch == time.epoch && !stopping) {
                            const bool gap = !haveLastUnit || unit != lastUnit + 1;
                            if (begin > UINT64_MAX - time.origin)
                                throw std::overflow_error("Composite PTS exhausted");
                            if (timeline->publishIfCurrent(time.epoch, [&] {
                                return !stopping && session.publish(bytes, time.origin + begin,
                                    end - begin, audio ? format.blockFrames : 0,
                                    gap ? 1 : 0, ioTimeout);
                            })) {
                                if (haveLastUnit && gap) skipped += unit - lastUnit - 1;
                                lastUnit = unit; haveLastUnit = true; ++published;
                            }
                        }
                    }
                }
                std::unique_lock<std::mutex> lock(waitMutex);
                wake.wait_for(lock, Timeout{1}, [this] { return stopping.load(); });
            }
        } catch (...) { finish(session); throw; }
        finish(session);
    }
    void run() noexcept {
        while (!stopping) {
            try {
                auto connection = server->accept(endpoint.consumerUid, Timeout{20});
                if (!stopping) serve(std::move(connection));
            } catch (const std::system_error& error) {
                if (error.code().value() != ETIMEDOUT) report(error);
            } catch (const std::exception& error) { report(error); }
        }
        std::fprintf(stderr,
            "Composite producer port=%d revision=%llu media=%u stopped sessions=%llu published=%llu skipped=%llu failures=%llu\n",
            retained->profile.identity.port, static_cast<unsigned long long>(retained->revision),
            unsigned(media), static_cast<unsigned long long>(sessions),
            static_cast<unsigned long long>(published), static_cast<unsigned long long>(skipped),
            static_cast<unsigned long long>(failures));
    }
};
} // namespace

struct ProducerRun::Impl {
    std::shared_ptr<const Prepared> retained;
    std::shared_ptr<Timeline> timeline = std::make_shared<Timeline>();
    std::unique_ptr<Worker> video, audio;
    Impl(std::shared_ptr<const Prepared> prepared, Configuration configuration)
        : retained(std::move(prepared)) {
        if (!retained) throw std::invalid_argument("Missing prepared Composite profile");
        auto p = retained->profile;
        std::string error;
        if (!validate(&p, &error) || !p.enabled || !p.video ||
            p.identity.source != SourceKind::Composite ||
            configuration.identity.source != SourceKind::Composite ||
            configuration.identity.port != p.identity.port || !configuration.video ||
            (p.audio && !configuration.audio) ||
            (configuration.audio && configuration.audio->socket == configuration.video->socket) ||
            retained->profile.video->frameBytes != p.video->frameBytes ||
            retained->profile.video->assetBytes != p.video->assetBytes ||
            retained->video.size() != p.video->assetBytes ||
            (p.audio && (retained->profile.audio->blockBytes != p.audio->blockBytes ||
                        retained->audio.empty() || retained->audio.size() % p.audio->blockBytes ||
                        retained->audio.size() > 160ULL * 1024 * 1024 - retained->video.size())))
            throw std::invalid_argument("Invalid Composite prepared profile/endpoints: " + error);
        video = std::make_unique<Worker>(retained, timeline, *configuration.video, MediaKind::Video);
        if (p.audio)
            audio = std::make_unique<Worker>(retained, timeline, *configuration.audio, MediaKind::Audio);
        video->start();
        if (audio) audio->start();
    }
    void stop() noexcept {
        timeline->set(false);
        video->requestStop();
        if (audio) audio->requestStop();
        video->join();
        if (audio) audio->join();
    }
    ~Impl() { stop(); }
};

ProducerRun::ProducerRun(std::shared_ptr<const Prepared> prepared, Configuration configuration)
    : impl_(std::make_unique<Impl>(std::move(prepared), std::move(configuration))) {}
ProducerRun::~ProducerRun() = default;
void ProducerRun::setEligible(bool eligible) noexcept { impl_->timeline->set(eligible); }
void ProducerRun::stop() noexcept { impl_->stop(); }
const Prepared& ProducerRun::prepared() const noexcept { return *impl_->retained; }

} // namespace rdk::playback
