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

#pragma once

/**
 * @file media_session.h
 * @brief Media-session negotiation and producer/consumer API.
 */

#include <rdk/compositeinput_ipc/shared_pool.h>

namespace rdk::compositeinput_ipc
{

/** Explicit media profile; independent of the HCIP outer wire version. */
enum class MediaSessionProfile : std::uint64_t
{
    LegacyV1 = 1,
    NativeI420V2 = 2
};

/** Immutable negotiated layout. Legacy video: format=1, RGBA bytes.
 * NativeI420V2 video: format=3, tightly packed 8-bit Y/U/V, positive even
 * dimensions, stride=width, progressive SDR, existing limited-range color policy.
 * Audio: format=2, interleaved S16LE, channels=1 (mono) or 2 (FL,FR).
 * Fields belonging to the other media kind must be zero.
 */
struct MediaFormat
{
    std::uint64_t format = 1;
    std::uint64_t width = 0, height = 0, stride = 0;
    std::uint64_t fpsNumerator = 0, fpsDenominator = 0;
    std::uint64_t sampleRate = 0, channels = 0, blockFrames = 0;
};

/** Consumer hard limits, not peer-supplied allocation authority. */
struct MediaLimits
{
    std::uint64_t maxPoolBytes = 0;
    std::uint64_t maxSlots = 0;
    std::uint64_t maxWidth = 0, maxHeight = 0, maxStride = 0;
    std::uint64_t maxSampleRate = 0, maxChannels = 0, maxBlockFrames = 0;
    Timeout lease{500};
};

// PUBLIC_INTERFACE
/** Shared attachment gate for exactly one source/media. Reuse this same object
 * for all accepts of that stream. No threads, sockets or HAL effects.
 */
class MediaStream
{
public:
    // PUBLIC_INTERFACE
    /** Bind source and immutable format/pool limits. Source must outlive sessions
     * through shared ownership. Instance nonce is generated once for this stream.
     */
    MediaStream(std::shared_ptr<StatusSource> source, MediaKind media, MediaFormat format,
                std::uint32_t slots, std::uint64_t maxPoolBytes);
    /** Select a profile explicitly. The original overload remains LegacyV1. */
    MediaStream(std::shared_ptr<StatusSource> source, MediaKind media, MediaFormat format,
                std::uint32_t slots, std::uint64_t maxPoolBytes, MediaSessionProfile profile);
    // PUBLIC_INTERFACE
    /** Release the stream after all sessions have released their ownership. */
    ~MediaStream();
    MediaStream(const MediaStream&) = delete;
    MediaStream& operator=(const MediaStream&) = delete;

private:
    friend class MediaProducerSession;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// PUBLIC_INTERFACE
/** Move-only lease. Destruction does NOT send RELEASE. Mappings remain alive
 * while this token exists, even after its session is retired/destroyed.
 * Finish every backend read before release() or destruction.
 */
class MediaFrame
{
public:
    // PUBLIC_INTERFACE
    /** Destroy the local lease; no socket I/O and no implicit producer credit. */
    ~MediaFrame();
    // PUBLIC_INTERFACE
    /** Transfer the mapping-retaining lease. */
    MediaFrame(MediaFrame&&) noexcept;
    // PUBLIC_INTERFACE
    /** Transfer after quiescing all users of this token's previous view. */
    MediaFrame& operator=(MediaFrame&&) noexcept;
    MediaFrame(const MediaFrame&) = delete;
    MediaFrame& operator=(const MediaFrame&) = delete;
    // PUBLIC_INTERFACE
    /** Borrow immutable bytes until release/destruction; throws after release. */
    FrameView view() const;
    // PUBLIC_INTERFACE
    /** Return the immutable frame metadata. */
    const Frame& metadata() const noexcept;

private:
    friend class MediaConsumerSession;
    MediaFrame(std::shared_ptr<SharedPool> pool, Frame frame, FrameView view);
    std::shared_ptr<SharedPool> pool_;
    Frame frame_;
    FrameView view_{};
};

enum class MediaEventType
{
    Waiting,
    Ready,
    Frame,
    Flush,
    Detached,
    Pong
};

/** One received event; Flush forbids further presentation immediately. */
struct MediaEvent
{
    MediaEventType type;
    std::optional<MediaFrame> frame;
    std::uint64_t replacementGeneration = 0;
};

// PUBLIC_INTERFACE
/** Synchronous, single-thread-owned producer. One pool per session, no retries
 * after failure and no reuse across connections. Run on an IPC worker.
 * Pool reservations are process-wide per source/port/media, across MediaStream
 * recreation. After attempted pool export, retirement without valid FLUSHED
 * quarantines that identity for the remaining process lifetime. Coordinate
 * consumer cleanup before restarting the producer service; no automatic reset.
 */
class MediaProducerSession
{
public:
    // PUBLIC_INTERFACE
    /** Complete media HELLO/ATTACH within one timeout; authorize the role UID
     * independently of the HELLO role. Send WAITING or POOL_OFFER.
     * Caller supplies a connection from Server::accept and a shared stream gate.
     */
    MediaProducerSession(Connection connection, std::shared_ptr<MediaStream> stream, uid_t roleUid,
                         Timeout lease = Timeout{500}, Timeout timeout = Timeout{2000});
    // PUBLIC_INTERFACE
    /** Retire/close without claiming remote quiescence. Never overwrites held data. */
    ~MediaProducerSession();
    MediaProducerSession(const MediaProducerSession&) = delete;
    MediaProducerSession& operator=(const MediaProducerSession&) = delete;
    // PUBLIC_INTERFACE
    /** Reconcile latest source state, then process at most one peer message.
     * Returns false on ordinary idle timeout (not lease expiry). Call frequently,
     * including when no frames are generated. Throws and retires on failure.
     */
    bool pump(Timeout timeout = Timeout{0});
    // PUBLIC_INTERFACE
    /** Publish if eligible, accepted and credited; false means waiting/backpressure.
     * RGBA bytes must equal stride*height; I420 bytes must equal width*height*3/2.
     * Audio must be whole sample frames,
     * <= blockFrames and sampleCount must match. flags: bit 0 discontinuity only.
     */
    bool publish(const std::vector<std::uint8_t>& bytes, std::uint64_t ptsNs,
                 std::uint64_t durationNs, std::uint64_t sampleCount = 0, std::uint64_t flags = 0,
                 Timeout timeout = Timeout{100});
    // PUBLIC_INTERFACE
    /** Stop publication and begin terminal FLUSH; pump until DETACHED/timeout.
     * Replacement generation must be >= current generation; zero means none.
     */
    void flush(std::uint64_t replacementGeneration = 0, Timeout timeout = Timeout{100});
    // PUBLIC_INTERFACE
    /** Send a heartbeat; peer must pump to answer. Does not renew local lease. */
    void ping(Timeout timeout = Timeout{100});
    // PUBLIC_INTERFACE
    /** Check monotonic peer lease; expires permanently and throws ETIMEDOUT. */
    void checkLease();
    // PUBLIC_INTERFACE
    /** Return the negotiated peer/phase lease for heartbeat scheduling. */
    Timeout lease() const noexcept;
    // PUBLIC_INTERFACE
    /** True only after acceptance, while eligible and before shutdown. */
    bool active() const;
    // PUBLIC_INTERFACE
    /** True after graceful detach or any terminal failure. */
    bool closed() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// PUBLIC_INTERFACE
/** Synchronous, single-thread-owned consumer on a dedicated media connection.
 * Backend watchdog/scheduling must call checkLease independently of presentation.
 */
class MediaConsumerSession
{
public:
    // PUBLIC_INTERFACE
    /** Authenticate via Client::connect first; negotiate and send ATTACH_STREAM.
     * No media arrives through StatusClient/StatusService. First receive returns
     * Waiting or Ready, not a frame. timeout covers the whole handshake.
     */
    MediaConsumerSession(Connection connection, SourceKind source, std::int32_t port,
                         MediaKind media, MediaLimits limits, Timeout timeout = Timeout{2000});
    /** Request an exact profile; no fallback. Original overload remains LegacyV1. */
    MediaConsumerSession(Connection connection, SourceKind source, std::int32_t port,
                         MediaKind media, MediaLimits limits, MediaSessionProfile profile,
                         Timeout timeout = Timeout{2000});
    // PUBLIC_INTERFACE
    /** Retire/close; outstanding MediaFrame tokens retain their own mappings. */
    ~MediaConsumerSession();
    MediaConsumerSession(const MediaConsumerSession&) = delete;
    MediaConsumerSession& operator=(const MediaConsumerSession&) = delete;
    // PUBLIC_INTERFACE
    /** Process at most one event, or nullopt on ordinary idle timeout.
     * Lease/phase expiry, malformed records and I/O errors still retire/throw.
     * Call frequently on the worker and schedule ping() at < lease/2 intervals.
     */
    std::optional<MediaEvent> poll(Timeout timeout = Timeout{0});
    // PUBLIC_INTERFACE
    /** Receive/validate one event; pool import precedes automatic POOL_ACCEPT.
     * Timeout/failure retires the session; caller must clear affected output.
     * On Flush, stop/clear backend, release all leases, then acknowledgeFlush().
     */
    MediaEvent receive(Timeout timeout = Timeout{1000});
    // PUBLIC_INTERFACE
    /** Send exact RELEASE after final access; rejects foreign/duplicate tokens.
     * Also allowed during flush. On failure token keeps mappings but no credit
     * can be assumed. Destruction of an unreleased token cannot restore credit.
     */
    void release(MediaFrame& frame, bool dropped = false, Timeout timeout = Timeout{100});
    // PUBLIC_INTERFACE
    /** Confirm all backend access/content is gone; requires all leases released.
     * Then receive Detached. No reattachment on this connection.
     */
    void acknowledgeFlush(Timeout timeout = Timeout{100});
    // PUBLIC_INTERFACE
    /** Request terminal detach; keep receiving through Flush and Detached. */
    void detach(Timeout timeout = Timeout{100});
    // PUBLIC_INTERFACE
    /** Send heartbeat without renewing the peer lease. Receive processes Pong. */
    void ping(Timeout timeout = Timeout{100});
    // PUBLIC_INTERFACE
    /** Expire permanently on missed peer progress; caller clears its own output. */
    void checkLease();
    // PUBLIC_INTERFACE
    /** Return the negotiated lease, possibly shorter than requested limits. */
    Timeout lease() const noexcept;
    // PUBLIC_INTERFACE
    /** Return the immutable negotiated layout. */
    MediaFormat format() const noexcept;
    // PUBLIC_INTERFACE
    /** True after graceful detach or failure. */
    bool closed() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace rdk::compositeinput_ipc
