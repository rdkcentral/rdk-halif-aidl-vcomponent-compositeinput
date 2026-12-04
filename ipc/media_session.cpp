/*
 * If not stated otherwise in this file or this component's LICENSE file the
 * following copyright and licenses apply:
 *
 * Copyright 2026 RDK Management
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/**
 * @file media_session.cpp
 * @brief Media negotiation, session lifecycle, and frame-transfer implementation.
 */

#include <rdk/compositeinput_ipc/media_session.h>
#include "detail.h"

#include <atomic>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <sys/random.h>
#include <tuple>

namespace rdk::compositeinput_ipc
{
namespace
{

using Bytes = std::vector<std::uint8_t>;
using Fields = std::map<std::uint16_t, Tlv>;
enum class State
{
    Waiting,
    Offering,
    Active,
    Flushing,
    Closing,
    Closed
};

void require(bool condition, const char* message)
{
    if (!condition)
        throw std::invalid_argument(message);
}

using PoolKey = std::tuple<SourceKind, std::int32_t, MediaKind>;
// Process-wide, not MediaStream-owned: recreating a producer must not bypass
// quarantine while an old consumer may still retain exported mappings.
std::mutex poolReservationsMutex;
std::set<PoolKey> poolReservations;

void reservePool(const PoolKey& key)
{
    std::lock_guard<std::mutex> lock(poolReservationsMutex);
    require(poolReservations.insert(key).second,
            "media pool reserved or quarantined; coordinated consumer cleanup required");
}

void releasePoolReservation(const PoolKey& key)
{
    std::lock_guard<std::mutex> lock(poolReservationsMutex);
    poolReservations.erase(key);
}

void randomBytes(void* data, std::size_t size)
{
    auto* out = static_cast<unsigned char*>(data);
    while (size)
    {
        const auto count = ::getrandom(out, size, 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            detail::fail("media session getrandom");
        out += count;
        size -= static_cast<std::size_t>(count);
    }
}

std::uint64_t randomId()
{
    std::uint64_t id = 0;
    while (!id)
        randomBytes(&id, sizeof(id));
    return id;
}

Fields fields(const Bytes& bytes, std::uint16_t count)
{
    std::vector<std::uint16_t> tags;
    for (std::uint16_t i = 1; i <= count; ++i)
        tags.push_back(i);
    Fields result;
    for (auto& field : decodeTlvs(bytes, tags))
        result.emplace(field.tag, std::move(field));
    require(result.size() == count, "missing media field");
    return result;
}

std::uint64_t number(const Fields& f, std::uint16_t tag)
{
    return asU64(f.at(tag));
}

Bytes scalar(std::uint64_t value)
{
    return encodeTlvs({u64Field(1, value)});
}

void empty(const Bytes& payload)
{
    require(decodeTlvs(payload, {}).empty(), "unexpected media fields");
}

std::uint64_t product(std::uint64_t a, std::uint64_t b)
{
    require(a && b && a <= UINT64_MAX / b, "media layout overflow/zero");
    return a * b;
}

std::uint64_t layoutBytes(const MediaFormat& f, MediaKind media)
{
    if (media == MediaKind::Video)
    {
        if (f.format == 3)
        {
            require(f.width && f.height && !(f.width & 1) && !(f.height & 1) &&
                        f.stride == f.width && f.fpsNumerator && f.fpsDenominator &&
                        !f.sampleRate && !f.channels && !f.blockFrames,
                    "invalid I420 layout");
            const auto luma = product(f.width, f.height);
            require(luma <= (64ULL * 1024 * 1024) * 2 / 3, "I420 frame exceeds 64 MiB");
            return luma + luma / 2;
        }
        require(f.format == 1 && f.width && f.height && f.fpsNumerator && f.fpsDenominator &&
                    f.stride >= product(f.width, 4) && !f.sampleRate && !f.channels &&
                    !f.blockFrames,
                "invalid RGBA layout");
        return product(f.stride, f.height);
    }
    require(media == MediaKind::Audio && f.format == 2 && f.sampleRate &&
                (f.channels == 1 || f.channels == 2) && f.blockFrames && !f.width && !f.height &&
                !f.stride && !f.fpsNumerator && !f.fpsDenominator,
            "invalid S16LE layout");
    return product(product(f.channels, 2), f.blockFrames);
}

void validProfile(MediaSessionProfile profile, MediaKind media, std::uint64_t format)
{
    require((profile == MediaSessionProfile::LegacyV1 &&
             ((media == MediaKind::Video && format == 1) ||
              (media == MediaKind::Audio && format == 2))) ||
                (profile == MediaSessionProfile::NativeI420V2 && media == MediaKind::Video &&
                 format == 3),
            "unsupported media profile/format");
}

void validLimits(const MediaLimits& l)
{
    require(l.maxPoolBytes && l.maxSlots && l.maxSlots <= 32 && l.lease.count() > 0,
            "invalid media limits");
    (void)detail::deadline(l.lease);
}

void fits(const MediaFormat& f, MediaKind media, const MediaLimits& l, std::uint64_t slots)
{
    (void)layoutBytes(f, media);
    validLimits(l);
    require(slots && slots <= l.maxSlots, "media slot limit");
    if (media == MediaKind::Video)
        require(f.width <= l.maxWidth && f.height <= l.maxHeight && f.stride <= l.maxStride,
                "video capability mismatch");
    else
        require(f.sampleRate <= l.maxSampleRate && f.channels <= l.maxChannels &&
                    f.blockFrames <= l.maxBlockFrames,
                "audio capability mismatch");
}

void frameBounds(const MediaFormat& f, MediaKind media, std::uint64_t bytes, std::uint64_t samples,
                 std::uint64_t flags)
{
    require(flags <= 1, "unsupported frame flags");
    if (media == MediaKind::Video)
        require(bytes == layoutBytes(f, media) && !samples, "video frame size");
    else
        require(samples && samples <= f.blockFrames &&
                    bytes == product(samples, product(f.channels, 2)),
                "PCM alignment/count");
}

Bytes helloPayload(MediaKind media, const MediaLimits& l, MediaSessionProfile profile)
{
    const auto format =
        profile == MediaSessionProfile::NativeI420V2 ? 3u : (media == MediaKind::Video ? 1u : 2u);
    validProfile(profile, media, format);
    return encodeTlvs({u64Field(1, static_cast<std::uint64_t>(profile)), u64Field(2, 1),
                       u64Field(3, 0), u64Field(4, format), u64Field(5, MaxPacketBytes),
                       u64Field(6, 2), u64Field(7, controlAbiId()), u64Field(8, l.maxPoolBytes),
                       u64Field(9, l.maxSlots), u64Field(10, l.maxWidth), u64Field(11, l.maxHeight),
                       u64Field(12, l.maxStride), u64Field(13, l.maxSampleRate),
                       u64Field(14, l.maxChannels), u64Field(15, l.maxBlockFrames),
                       u64Field(16, l.lease.count())});
}

MediaLimits parseHello(const Bytes& payload, MediaKind media, MediaSessionProfile profile)
{
    const auto f = fields(payload, 16);
    validProfile(profile, media, number(f, 4));
    require(number(f, 1) == static_cast<std::uint64_t>(profile) && number(f, 2) == 1 &&
                number(f, 3) == 0 && number(f, 5) == MaxPacketBytes && number(f, 6) == 2 &&
                number(f, 7) == controlAbiId() && number(f, 16) <= INT_MAX,
            "unsupported media HELLO");
    MediaLimits l;
    l.maxPoolBytes = number(f, 8);
    l.maxSlots = number(f, 9);
    l.maxWidth = number(f, 10);
    l.maxHeight = number(f, 11);
    l.maxStride = number(f, 12);
    l.maxSampleRate = number(f, 13);
    l.maxChannels = number(f, 14);
    l.maxBlockFrames = number(f, 15);
    l.lease = Timeout{number(f, 16)};
    validLimits(l);
    return l;
}

Bytes ackPayload(const MediaFormat& f, const InstanceNonce& nonce, Timeout lease,
                 MediaSessionProfile profile)
{
    return encodeTlvs({u64Field(1, static_cast<std::uint64_t>(profile)),
                       u64Field(2, 2),
                       u64Field(3, controlAbiId()),
                       {4, true, {nonce.begin(), nonce.end()}},
                       u64Field(5, lease.count()),
                       u64Field(6, f.format),
                       u64Field(7, f.width),
                       u64Field(8, f.height),
                       u64Field(9, f.stride),
                       u64Field(10, f.fpsNumerator),
                       u64Field(11, f.fpsDenominator),
                       u64Field(12, f.sampleRate),
                       u64Field(13, f.channels),
                       u64Field(14, f.blockFrames)});
}

struct Wire
{
    Connection connection;
    Header identity;
    Timeout lease;
    detail::Clock::time_point progress = detail::Clock::now();
    detail::Clock::time_point phaseDeadline = detail::Clock::time_point::max();
    std::uint64_t sent = 0, received = 0;
    State state = State::Waiting;
    std::shared_ptr<SharedPool> pool;

    Wire(Connection c, Header h, Timeout l) : connection(std::move(c)), identity(h), lease(l) {}
    ~Wire()
    {
        stop();
    }

    void stop() noexcept
    {
        state = State::Closed;
        if (pool)
            pool->retire();
        ::shutdown(connection.nativeHandle(), SHUT_RDWR);
    }

    void check()
    {
        if (state == State::Closed)
            throw std::logic_error("media session closed");
        if (detail::Clock::now() >= std::min(progress + lease, phaseDeadline))
        {
            stop();
            throw std::system_error(ETIMEDOUT, std::generic_category(), "media peer lease");
        }
    }

    Timeout bounded(Timeout timeout)
    {
        const auto until = detail::deadline(timeout);
        check();
        return detail::remaining(std::min({until, progress + lease, phaseDeadline}));
    }

    void send(MessageType type, const Bytes& payload, Timeout timeout,
              const std::vector<int>& fds = {})
    {
        check();
        require(sent != UINT64_MAX, "media message ID exhausted");
        auto h = identity;
        h.type = type;
        h.messageId = ++sent;
        connection.send(h, payload, fds, bounded(timeout));
    }

    Packet receive(Timeout timeout, bool learnGeneration = false, bool preOfferControl = false)
    {
        auto packet = connection.receive(bounded(timeout));
        check(); // Progress received after lease expiry cannot revive a session.
        const auto& h = packet.header;
        const bool earlyControl = preOfferControl && !h.generation &&
                                  (h.type == MessageType::Ping || h.type == MessageType::Pong ||
                                   h.type == MessageType::DetachStream);
        require(h.source == identity.source && h.port == identity.port &&
                    h.media == identity.media && h.session == identity.session && !h.revision &&
                    h.messageId > received &&
                    (h.generation == identity.generation || earlyControl ||
                     (learnGeneration && h.type == MessageType::PoolOffer && !identity.generation &&
                      h.generation)),
                "foreign/stale media record");
        received = h.messageId;
        return packet;
    }

    void renew()
    {
        progress = detail::Clock::now();
    }

    bool heartbeat(const Packet& packet, Timeout timeout)
    {
        if (packet.header.type != MessageType::Ping && packet.header.type != MessageType::Pong)
            return false;
        empty(packet.payload);
        if (packet.header.type == MessageType::Ping)
            send(MessageType::Pong, {}, timeout);
        renew();
        return true;
    }
};

bool eligible(const Status& s, std::uint64_t format)
{
    return s.sourceReady && s.connected && s.lifecycle == "STARTED" &&
           s.signal == StatusSignal::Locked && s.profile == ProfileState::Ready && s.generation &&
           std::find(s.formats.begin(), s.formats.end(), format) != s.formats.end();
}

} // namespace

struct MediaStream::Impl
{
    std::shared_ptr<StatusSource> source;
    MediaKind media;
    MediaFormat format;
    MediaSessionProfile profile;
    std::uint32_t slots;
    std::uint64_t maxPoolBytes;
    InstanceNonce nonce{};
    std::atomic<bool> attached{false};
};

MediaStream::MediaStream(std::shared_ptr<StatusSource> source, MediaKind media, MediaFormat format,
                         std::uint32_t slots, std::uint64_t maxPoolBytes)
    : MediaStream(std::move(source), media, format, slots, maxPoolBytes,
                  MediaSessionProfile::LegacyV1)
{
}

MediaStream::MediaStream(std::shared_ptr<StatusSource> source, MediaKind media, MediaFormat format,
                         std::uint32_t slots, std::uint64_t maxPoolBytes,
                         MediaSessionProfile profile)
    : impl_(std::make_unique<Impl>())
{
    require(source && slots && slots <= 32 && maxPoolBytes, "invalid media stream");
    validProfile(profile, media, format.format);
    const auto bytes = layoutBytes(format, media);
    require(bytes <= maxPoolBytes / slots, "media stream memory cap");
    impl_->source = std::move(source);
    impl_->media = media;
    impl_->format = format;
    impl_->profile = profile;
    impl_->slots = slots;
    impl_->maxPoolBytes = maxPoolBytes;
    do
    {
        randomBytes(impl_->nonce.data(), impl_->nonce.size());
    } while (std::all_of(impl_->nonce.begin(), impl_->nonce.end(),
                         [](std::uint8_t byte) { return byte == 0; }));
}
MediaStream::~MediaStream() = default;

MediaFrame::MediaFrame(std::shared_ptr<SharedPool> pool, Frame frame, FrameView view)
    : pool_(std::move(pool)), frame_(frame), view_(view)
{
}
MediaFrame::~MediaFrame() = default;
MediaFrame::MediaFrame(MediaFrame&&) noexcept = default;
MediaFrame& MediaFrame::operator=(MediaFrame&&) noexcept = default;
FrameView MediaFrame::view() const
{
    if (!pool_)
        throw std::logic_error("released media frame");
    return view_;
}
const Frame& MediaFrame::metadata() const noexcept
{
    return frame_;
}

struct MediaProducerSession::Impl
{
    std::shared_ptr<MediaStream> stream;
    Wire wire;
    MediaLimits limits;
    bool ownsGate = false;
    bool accepted = false;
    std::optional<PoolKey> poolReservation;
    bool poolExportAttempted = false;
    bool cleanupConfirmed = false;
    std::uint64_t sequence = 0;

    Impl(Connection c, std::shared_ptr<MediaStream> s, Timeout lease)
        : stream(std::move(s)), wire(std::move(c), {}, lease)
    {
    }
    ~Impl()
    {
        wire.stop();
        // Socket closure cannot prove that remote mappings have been destroyed.
        // Failed pre-export setup, however, has exposed no pool to the peer.
        if (poolReservation && (!poolExportAttempted || cleanupConfirmed))
            releasePoolReservation(*poolReservation);
        if (ownsGate)
            stream->impl_->attached = false;
    }

    void beginFlush(std::uint64_t replacement, Timeout timeout)
    {
        if (wire.state == State::Flushing || wire.state == State::Closing)
            return;
        require(!replacement || replacement >= wire.identity.generation,
                "replacement generation regressed");
        wire.state = State::Flushing; // Publication stops before socket I/O.
        wire.phaseDeadline = detail::Clock::now() + wire.lease;
        wire.send(MessageType::Flush, scalar(replacement), timeout);
    }

    void reconcile(Timeout timeout)
    {
        wire.check();
        const auto& s = *stream->impl_;
        const auto status = s.source->snapshot();
        const bool ready = eligible(status, s.format.format);
        if (wire.state == State::Waiting && ready)
        {
            const PoolKey key{wire.identity.source, wire.identity.port, wire.identity.media};
            reservePool(key);
            poolReservation = key;
            wire.identity.generation = status.generation;
            auto pool = SharedPool::create(status.generation, randomId(), s.slots,
                                           layoutBytes(s.format, s.media),
                                           std::min(s.maxPoolBytes, limits.maxPoolBytes));
            wire.pool = std::make_shared<SharedPool>(std::move(pool));
            wire.state = State::Offering;
            wire.phaseDeadline = detail::Clock::now() + wire.lease;
            const auto payload = poolPayload(wire.pool->description());
            auto fds = wire.pool->exportFds();
            // A failed send may still have transferred descriptors. Quarantine
            // conservatively once transmission is attempted, even before ACCEPT.
            poolExportAttempted = true;
            wire.send(MessageType::PoolOffer, payload, timeout, fds);
        }
        else if ((wire.state == State::Offering || wire.state == State::Active) &&
                 (!ready || status.generation != wire.identity.generation))
        {
            beginFlush(status.generation, timeout);
        }
    }

    bool allReleased() const
    {
        if (!wire.pool)
            return true;
        for (std::uint32_t i = 0; i < wire.pool->description().slots; ++i)
            if (!wire.pool->available(i))
                return false;
        return true;
    }
};

MediaProducerSession::MediaProducerSession(Connection connection,
                                           std::shared_ptr<MediaStream> stream, uid_t roleUid,
                                           Timeout lease, Timeout timeout)
    : impl_(std::make_unique<Impl>(std::move(connection), std::move(stream), lease))
{
    auto& p = *impl_;
    auto& w = p.wire;
    const auto until = detail::deadline(timeout);
    require(p.stream && lease.count() > 0, "invalid media producer configuration");
    (void)detail::deadline(lease);
    require(w.connection.peer().uid == roleUid, "unauthorized media role UID");
    auto& s = *p.stream->impl_;
    require(!s.attached.exchange(true), "media stream busy");
    p.ownsGate = true;
    const auto status = s.source->snapshot();
    w.identity.source = status.source;
    w.identity.port = status.port;
    w.identity.media = s.media;
    // Handshake has its own overall deadline, not the eventual media lease.
    w.lease = timeout;
    auto hello = w.receive(detail::remaining(until));
    require(hello.header.type == MessageType::Hello, "media HELLO required");
    p.limits = parseHello(hello.payload, s.media, s.profile);
    fits(s.format, s.media, p.limits, s.slots);
    w.identity.session = randomId();
    const auto selectedLease = std::min(lease, p.limits.lease);
    w.send(MessageType::HelloAck, ackPayload(s.format, s.nonce, selectedLease, s.profile),
           detail::remaining(until));
    auto attach = w.receive(detail::remaining(until));
    require(attach.header.type == MessageType::AttachStream, "ATTACH_STREAM required");
    empty(attach.payload);
    w.lease = selectedLease;
    w.renew();
    p.reconcile(detail::remaining(until));
    if (w.state == State::Waiting)
        w.send(MessageType::Waiting, scalar(1), detail::remaining(until));
}
MediaProducerSession::~MediaProducerSession() = default;

bool MediaProducerSession::pump(Timeout timeout)
{
    auto& p = *impl_;
    auto& w = p.wire;
    try
    {
        const auto until = detail::deadline(timeout);
        p.reconcile(detail::remaining(until));
        Packet packet;
        try
        {
            packet = w.receive(detail::remaining(until), false,
                               !p.accepted &&
                                   (w.state == State::Offering || w.state == State::Flushing));
        }
        catch (const std::system_error& e)
        {
            if (e.code().value() != ETIMEDOUT)
                throw;
            w.check();
            return false;
        }
        if (w.heartbeat(packet, detail::remaining(until)))
            return true;
        switch (packet.header.type)
        {
        case MessageType::PoolAccept:
            require(w.pool && (w.state == State::Offering || w.state == State::Flushing) &&
                        number(fields(packet.payload, 1), 1) == w.pool->description().id,
                    "invalid pool acceptance");
            // A late acceptance during flush cannot restore Active.
            p.accepted = true;
            if (w.state == State::Offering)
            {
                w.phaseDeadline = detail::Clock::time_point::max();
                w.state = State::Active;
                p.reconcile(detail::remaining(until));
            }
            break;
        case MessageType::PoolReject:
            require(w.pool && number(fields(packet.payload, 1), 1) == w.pool->description().id,
                    "invalid pool rejection");
            throw std::runtime_error("consumer rejected media pool");
        case MessageType::Release:
            require(w.pool && (w.state == State::Active || w.state == State::Flushing) &&
                        w.pool->release(parseRelease(packet)),
                    "invalid/duplicate media release");
            break;
        case MessageType::DetachStream:
            empty(packet.payload);
            p.beginFlush(0, detail::remaining(until));
            break;
        case MessageType::Flushed:
            empty(packet.payload);
            require(w.state == State::Flushing && p.allReleased(), "premature FLUSHED");
            // Valid FLUSHED is the cooperating consumer's cleanup promise.
            // Failure to deliver DETACHED does not undo that acknowledgement.
            p.cleanupConfirmed = true;
            w.send(MessageType::Detached, {}, detail::remaining(until));
            w.stop();
            return true;
        default:
            throw std::invalid_argument("illegal producer media transition");
        }
        w.renew();
        return true;
    }
    catch (...)
    {
        w.stop();
        throw;
    }
}

bool MediaProducerSession::publish(const Bytes& bytes, std::uint64_t ptsNs,
                                   std::uint64_t durationNs, std::uint64_t sampleCount,
                                   std::uint64_t flags, Timeout timeout)
{
    auto& p = *impl_;
    auto& w = p.wire;
    try
    {
        p.reconcile(timeout);
        if (w.state != State::Active)
            return false;
        const auto& s = *p.stream->impl_;
        frameBounds(s.format, s.media, bytes.size(), sampleCount, flags);
        require(p.sequence != UINT64_MAX, "media sequence exhausted");
        for (std::uint32_t slot = 0; slot < s.slots; ++slot)
        {
            if (!w.pool->available(slot))
                continue;
            const auto frame =
                w.pool->publish(slot, ++p.sequence, bytes, ptsNs, durationNs, flags, sampleCount);
            w.send(MessageType::FrameReady, framePayload(frame), timeout);
            return true;
        }
        return false;
    }
    catch (...)
    {
        w.stop();
        throw;
    }
}
void MediaProducerSession::flush(std::uint64_t replacement, Timeout timeout)
{
    try
    {
        impl_->wire.check();
        impl_->beginFlush(replacement, timeout);
    }
    catch (...)
    {
        impl_->wire.stop();
        throw;
    }
}
void MediaProducerSession::ping(Timeout timeout)
{
    try
    {
        impl_->wire.send(MessageType::Ping, {}, timeout);
    }
    catch (...)
    {
        impl_->wire.stop();
        throw;
    }
}
void MediaProducerSession::checkLease()
{
    impl_->wire.check();
}
Timeout MediaProducerSession::lease() const noexcept
{
    return impl_->wire.lease;
}
bool MediaProducerSession::active() const
{
    const auto& p = *impl_;
    const auto status = p.stream->impl_->source->snapshot();
    return p.wire.state == State::Active && detail::Clock::now() < p.wire.progress + p.wire.lease &&
           eligible(status, p.stream->impl_->format.format) &&
           status.generation == p.wire.identity.generation;
}
bool MediaProducerSession::closed() const noexcept
{
    return impl_->wire.state == State::Closed;
}

struct MediaConsumerSession::Impl
{
    Wire wire;
    MediaLimits limits;
    MediaFormat format;
    InstanceNonce nonce{};
    std::map<std::uint64_t, Frame> outstanding;
    bool detachRequested = false;

    Impl(Connection c, Header h, MediaLimits l) : wire(std::move(c), h, l.lease), limits(l) {}
};

MediaConsumerSession::MediaConsumerSession(Connection connection, SourceKind source,
                                           std::int32_t port, MediaKind media, MediaLimits limits,
                                           Timeout timeout)
    : MediaConsumerSession(std::move(connection), source, port, media, limits,
                           MediaSessionProfile::LegacyV1, timeout)
{
}

MediaConsumerSession::MediaConsumerSession(Connection connection, SourceKind source,
                                           std::int32_t port, MediaKind media, MediaLimits limits,
                                           MediaSessionProfile profile, Timeout timeout)
    : impl_(std::make_unique<Impl>(std::move(connection),
                                   Header{MessageType::Hello, source, media, port, 0, 0, 0, 0},
                                   limits))
{
    auto& p = *impl_;
    auto& w = p.wire;
    validLimits(limits);
    const auto until = detail::deadline(timeout);
    w.lease = timeout;
    w.send(MessageType::Hello, helloPayload(media, limits, profile), detail::remaining(until));
    // Session is assigned by the authenticated producer in HELLO_ACK only.
    auto ack = w.connection.receive(detail::remaining(until));
    const auto& h = ack.header;
    require(h.type == MessageType::HelloAck && h.source == source && h.port == port &&
                h.media == media && h.session && !h.generation && !h.revision && h.messageId == 1,
            "invalid media HELLO_ACK identity");
    const auto f = fields(ack.payload, 14);
    require(number(f, 1) == static_cast<std::uint64_t>(profile) && number(f, 2) == 2 &&
                number(f, 3) == controlAbiId() && f.at(4).value.size() == 16 &&
                std::any_of(f.at(4).value.begin(), f.at(4).value.end(),
                            [](std::uint8_t b) { return b != 0; }) &&
                number(f, 5) && number(f, 5) <= static_cast<std::uint64_t>(limits.lease.count()),
            "invalid media HELLO_ACK capabilities");
    std::copy(f.at(4).value.begin(), f.at(4).value.end(), p.nonce.begin());
    p.format = {number(f, 6),  number(f, 7),  number(f, 8),  number(f, 9), number(f, 10),
                number(f, 11), number(f, 12), number(f, 13), number(f, 14)};
    validProfile(profile, media, p.format.format);
    fits(p.format, media, limits, 1);
    w.identity.session = h.session;
    w.received = h.messageId;
    w.send(MessageType::AttachStream, {}, detail::remaining(until));
    w.lease = Timeout{number(f, 5)};
    w.renew();
}
MediaConsumerSession::~MediaConsumerSession() = default;

std::optional<MediaEvent> MediaConsumerSession::poll(Timeout timeout)
{
    auto& p = *impl_;
    auto& w = p.wire;
    try
    {
        const auto until = detail::deadline(timeout);
        Packet packet;
        try
        {
            packet = w.receive(detail::remaining(until), true);
        }
        catch (const std::system_error& e)
        {
            if (e.code().value() != ETIMEDOUT)
                throw;
            w.check();
            return std::nullopt;
        }
        if (w.heartbeat(packet, detail::remaining(until)))
            return MediaEvent{MediaEventType::Pong, {}, 0};
        switch (packet.header.type)
        {
        case MessageType::Waiting:
            require(w.state == State::Waiting && number(fields(packet.payload, 1), 1) == 1,
                    "unexpected WAITING");
            w.renew();
            return MediaEvent{MediaEventType::Waiting, {}, 0};
        case MessageType::PoolOffer:
        {
            require(w.state == State::Waiting && !w.pool, "unexpected pool offer");
            const auto d = parsePool(packet);
            fits(p.format, w.identity.media, p.limits, d.slots);
            require(d.slotBytes == layoutBytes(p.format, w.identity.media),
                    "pool slot does not match negotiated layout");
            w.identity.generation = d.generation;
            try
            {
                auto imported =
                    SharedPool::import(d, std::move(packet.fds.at(0)), std::move(packet.fds.at(1)),
                                       p.limits.maxPoolBytes);
                w.pool = std::make_shared<SharedPool>(std::move(imported));
            }
            catch (...)
            {
                // Rejection is advisory only; every failure still retires locally.
                try
                {
                    w.send(MessageType::PoolReject, scalar(d.id), detail::remaining(until));
                }
                catch (...)
                {
                }
                throw;
            }
            w.send(MessageType::PoolAccept, scalar(d.id), detail::remaining(until));
            w.state = State::Active;
            w.renew();
            return MediaEvent{MediaEventType::Ready, {}, 0};
        }
        case MessageType::FrameReady:
        {
            require(w.state == State::Active && w.pool, "frame before acceptance/after flush");
            const auto frame = parseFrame(packet);
            frameBounds(p.format, w.identity.media, frame.bytes, frame.sampleCount, frame.flags);
            for (const auto& held : p.outstanding)
                require(held.second.slot != frame.slot, "consumer-held slot reused");
            const auto view = w.pool->acquire(frame);
            p.outstanding.emplace(frame.sequence, frame);
            w.renew();
            return MediaEvent{MediaEventType::Frame, MediaFrame(w.pool, frame, view), 0};
        }
        case MessageType::Flush:
        {
            require(w.state == State::Waiting || w.state == State::Active, "unexpected FLUSH");
            const auto replacement = number(fields(packet.payload, 1), 1);
            require(!replacement || replacement >= w.identity.generation,
                    "flush generation regressed");
            w.state = State::Flushing;
            w.phaseDeadline = detail::Clock::now() + w.lease;
            w.renew();
            return MediaEvent{MediaEventType::Flush, {}, replacement};
        }
        case MessageType::Detached:
            empty(packet.payload);
            require(w.state == State::Closing && p.outstanding.empty(), "unexpected DETACHED");
            w.stop();
            return MediaEvent{MediaEventType::Detached, {}, 0};
        default:
            throw std::invalid_argument("illegal consumer media transition");
        }
    }
    catch (...)
    {
        w.stop();
        throw;
    }
}

MediaEvent MediaConsumerSession::receive(Timeout timeout)
{
    auto event = poll(timeout);
    if (event)
        return std::move(*event);
    impl_->wire.stop();
    throw std::system_error(ETIMEDOUT, std::generic_category(), "media receive deadline");
}

void MediaConsumerSession::release(MediaFrame& frame, bool dropped, Timeout timeout)
{
    auto& p = *impl_;
    auto& w = p.wire;
    // Local token misuse must not send a release or invalidate a different session.
    require(frame.pool_ && frame.pool_ == w.pool, "foreign/released media token");
    const auto found = p.outstanding.find(frame.frame_.sequence);
    require(found != p.outstanding.end() && found->second.slot == frame.frame_.slot,
            "unknown media token");
    try
    {
        require(w.state == State::Active || w.state == State::Flushing, "release in wrong state");
        w.send(MessageType::Release, releasePayload(frame.frame_, dropped), timeout);
        p.outstanding.erase(found);
        frame.pool_.reset();
        frame.view_ = {};
    }
    catch (...)
    {
        w.stop();
        throw;
    }
}
void MediaConsumerSession::acknowledgeFlush(Timeout timeout)
{
    auto& p = *impl_;
    require(p.wire.state == State::Flushing && p.outstanding.empty(),
            "quiesce and release all frames before FLUSHED");
    try
    {
        p.wire.send(MessageType::Flushed, {}, timeout);
        p.wire.state = State::Closing;
    }
    catch (...)
    {
        p.wire.stop();
        throw;
    }
}
void MediaConsumerSession::detach(Timeout timeout)
{
    auto& p = *impl_;
    require(!p.detachRequested && (p.wire.state == State::Waiting || p.wire.state == State::Active),
            "detach already requested/invalid state");
    try
    {
        p.wire.send(MessageType::DetachStream, {}, timeout);
        p.detachRequested = true;
    }
    catch (...)
    {
        p.wire.stop();
        throw;
    }
}
void MediaConsumerSession::ping(Timeout timeout)
{
    try
    {
        impl_->wire.send(MessageType::Ping, {}, timeout);
    }
    catch (...)
    {
        impl_->wire.stop();
        throw;
    }
}
void MediaConsumerSession::checkLease()
{
    impl_->wire.check();
}
Timeout MediaConsumerSession::lease() const noexcept
{
    return impl_->wire.lease;
}
MediaFormat MediaConsumerSession::format() const noexcept
{
    return impl_->format;
}
bool MediaConsumerSession::closed() const noexcept
{
    return impl_->wire.state == State::Closed;
}

} // namespace rdk::compositeinput_ipc
