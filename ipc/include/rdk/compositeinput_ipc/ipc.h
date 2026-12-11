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
 * @file ipc.h
 * @brief Public IPC protocol, descriptor ownership, connection, and status API.
 */

#include <chrono>
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <sys/types.h>
#include <vector>

namespace rdk::compositeinput_ipc
{

constexpr std::size_t HeaderBytes = 64;
constexpr std::size_t MaxPacketBytes = 65536;
using Timeout = std::chrono::milliseconds;

// PUBLIC_INTERFACE
/** Move-only owner of a Linux descriptor. Never closes a borrowed descriptor. */
class UniqueFd
{
public:
    // PUBLIC_INTERFACE
    /** Adopt fd (or -1); ownership transfers to this object. */
    explicit UniqueFd(int fd = -1) noexcept;
    // PUBLIC_INTERFACE
    /** Close the owned descriptor, if any. */
    ~UniqueFd();
    // PUBLIC_INTERFACE
    /** Transfer ownership from other. */
    UniqueFd(UniqueFd&& other) noexcept;
    // PUBLIC_INTERFACE
    /** Close the old descriptor and transfer ownership from other. */
    UniqueFd& operator=(UniqueFd&& other) noexcept;
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    // PUBLIC_INTERFACE
    /** Return a borrowed descriptor; do not close it. */
    int get() const noexcept;
    // PUBLIC_INTERFACE
    /** Relinquish ownership and return the descriptor. */
    int release() noexcept;
    // PUBLIC_INTERFACE
    /** Close the previous descriptor and adopt fd. */
    void reset(int fd = -1) noexcept;

private:
    int fd_ = -1;
};

/** Stable message IDs from the private HDMI/Composite IPC design. */
enum class MessageType : std::uint16_t
{
    Hello = 1,
    HelloAck,
    SubscribeStatus,
    StatusSnapshot,
    StatusChanged,
    GetStatus,
    AttachStream,
    Waiting,
    PoolOffer,
    PoolAccept,
    PoolReject,
    FrameReady,
    Release,
    Flush,
    Flushed,
    DetachStream,
    Detached,
    Ping,
    Pong,
    Error,
    PresentationState,
    EndOfStream,
    Drained
};
enum class SourceKind : std::uint16_t
{
    Hdmi = 1,
    Composite = 2
};
enum class MediaKind : std::uint16_t
{
    Video = 1,
    Audio = 2
};

/** Logical header; never memcpy this native structure onto the wire. */
struct Header
{
    MessageType type = MessageType::Hello;
    SourceKind source = SourceKind::Composite;
    MediaKind media = MediaKind::Video;
    std::int32_t port = 0;
    std::uint64_t session = 0;
    std::uint64_t generation = 0;
    std::uint64_t messageId = 0;
    std::uint64_t revision = 0;
};

/** A singleton TLV. Only flag bit 0 (mandatory) is supported. */
struct Tlv
{
    std::uint16_t tag = 0;
    bool mandatory = false;
    std::vector<std::uint8_t> value;
};

/** Owned received packet. Descriptors close automatically on destruction. */
struct Packet
{
    Header header;
    std::vector<std::uint8_t> payload;
    std::vector<UniqueFd> fds;
};

/** Authenticated kernel credentials, not a peer-supplied role string. */
struct PeerCredentials
{
    pid_t pid;
    uid_t uid;
    gid_t gid;
};

// PUBLIC_INTERFACE
/** Encode v1.0 HCIP header and structurally valid TLVs; throws on invalid input. */
std::vector<std::uint8_t> encode(const Header& header, const std::vector<std::uint8_t>& payload);
// PUBLIC_INTERFACE
/** Decode an exact v1.0 record, rejecting reserved bits, sizes and invalid TLVs. */
Packet decode(const std::vector<std::uint8_t>& bytes);
// PUBLIC_INTERFACE
/** Encode singleton TLVs without native layout/padding; rejects duplicates. */
std::vector<std::uint8_t> encodeTlvs(const std::vector<Tlv>& fields);
// PUBLIC_INTERFACE
/** Decode TLVs; reject unknown mandatory tags, skip unknown optional tags.
 * The embedding service must additionally enforce each message's required
 * fields, numeric widths, formats, roles and legal state transitions.
 */
std::vector<Tlv> decodeTlvs(const std::vector<std::uint8_t>& payload,
                            const std::vector<std::uint16_t>& knownTags);
// PUBLIC_INTERFACE
/** Construct a fixed-width little-endian u64 field. */
Tlv u64Field(std::uint16_t tag, std::uint64_t value, bool mandatory = true);
// PUBLIC_INTERFACE
/** Read an exactly eight-byte little-endian scalar or throw invalid_argument. */
std::uint64_t asU64(const Tlv& field);

// PUBLIC_INTERFACE
/** Move-only authenticated seqpacket connection.
 * Operations throw system_error for I/O/timeouts and invalid_argument for
 * malformed records. A malformed received record aborts the connection.
 * Serialize sends, serialize receives, and never close/move during I/O.
 * One sender and one receiver may run concurrently.
 * Aborting shuts down both directions; the descriptor remains owned until
 * destruction or move assignment, which must wait for all I/O to finish.
 */
class Connection
{
public:
    // PUBLIC_INTERFACE
    /** Transfer an authenticated connection. */
    Connection(Connection&&) noexcept = default;
    // PUBLIC_INTERFACE
    /** Close the old connection and transfer ownership. */
    Connection& operator=(Connection&&) noexcept = default;
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    // PUBLIC_INTERFACE
    /** Send one atomic record within timeout (>= 0).
     * Only PoolOffer may carry descriptors, exactly [payloadRO, controlRW].
     * The sender retains all passed descriptors. Success means enqueued,
     * not consumed; never release a shared slot based on send success alone.
     */
    void send(const Header& header, const std::vector<std::uint8_t>& payload,
              const std::vector<int>& fds = {}, Timeout timeout = Timeout{1000});
    // PUBLIC_INTERFACE
    /** Receive one record within timeout; CLOEXEC descriptors are owned by result.
     * Reject truncated records/ancillary data and unexpected descriptor counts.
     */
    Packet receive(Timeout timeout = Timeout{1000});
    // PUBLIC_INTERFACE
    /** Return the SO_PEERCRED credentials verified at connect/accept time. */
    PeerCredentials peer() const noexcept;
    // PUBLIC_INTERFACE
    /** Return a borrowed nonblocking CLOEXEC socket for poll integration. */
    int nativeHandle() const noexcept;

private:
    friend class Client;
    friend class Server;
    explicit Connection(UniqueFd fd, uid_t allowedUid);
    void abortIo() noexcept;
    UniqueFd fd_;
    PeerCredentials peer_{};
};

// PUBLIC_INTERFACE
/** Consumer-side factory; has no background threads or public HAL side effects. */
class Client
{
public:
    // PUBLIC_INTERFACE
    /** Connect to an absolute filesystem path and require producer UID.
     * The path/UID must come from deployment configuration, not remote input.
     */
    static Connection connect(const std::string& path, uid_t producerUid,
                              Timeout timeout = Timeout{2000});
};

// PUBLIC_INTERFACE
/** Producer listener; each accepted connection is independently owned.
 * The parent directory must be deployment-owned and non-world-writable.
 * Existing paths (including stale sockets) are never unlinked on startup.
 */
class Server
{
public:
    // PUBLIC_INTERFACE
    /** Bind/listen at path with socket mode 0600 or 0660 and bounded backlog. */
    explicit Server(const std::string& path, mode_t mode = 0600, int backlog = 8);
    // PUBLIC_INTERFACE
    /** Close listener and unlink only the socket inode created by this instance. */
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    // PUBLIC_INTERFACE
    /** Accept within timeout and authorize consumer UID before returning. */
    Connection accept(uid_t consumerUid, Timeout timeout = Timeout{1000});
    // PUBLIC_INTERFACE
    /** Accept a peer matching one of 1..64 explicitly authorized UIDs. */
    Connection accept(const std::vector<uid_t>& consumerUids, Timeout timeout = Timeout{1000});
    // PUBLIC_INTERFACE
    /** Return a borrowed nonblocking CLOEXEC listener for poll integration. */
    int nativeHandle() const noexcept;

private:
    void cleanup() noexcept;
    UniqueFd fd_;
    std::string path_;
    dev_t device_ = 0;
    ino_t inode_ = 0;
};

/** Private normalized values, independent of public HAL enum numbering. */
enum class StatusSignal : std::uint64_t
{
    Unknown = 0,
    NoSignal = 1,
    Unstable = 2,
    Unsupported = 3,
    Locked = 4
};
enum class ProfileState : std::uint64_t
{
    Unset = 0,
    Disabled = 1,
    Preparing = 2,
    Ready = 3,
    Failed = 4
};
using InstanceNonce = std::array<std::uint8_t, 16>;

/** Complete source snapshot. Formats are private IDs: 1 RGBA8888 bytes,
 * 2 interleaved S16LE PCM; an empty list advertises no media backend.
 * revision/nonce are assigned by the publisher/service, not HAL callers.
 */
struct Status
{
    SourceKind source = SourceKind::Composite;
    std::int32_t port = 0;
    std::string lifecycle = "CLOSED";
    bool connected = false;
    StatusSignal signal = StatusSignal::Unknown;
    ProfileState profile = ProfileState::Unset;
    bool sourceReady = false;
    InstanceNonce instance{};
    std::uint64_t generation = 0;
    std::uint64_t revision = 0;
    std::vector<std::uint64_t> formats;
    std::uint64_t lastError = 0;
    std::optional<std::uint32_t> hdmiVic;
};

// PUBLIC_INTERFACE
/** Encode the bounded v1 status TLV schema; rejects invalid semantics. */
std::vector<std::uint8_t> statusPayload(const Status& status);
// PUBLIC_INTERFACE
/** Parse SNAPSHOT/CHANGED, validating required fields, identity and widths. */
Status parseStatus(const Packet& packet);

// PUBLIC_INTERFACE
/** Move-only nonblocking watch. Overflow permanently invalidates this watch. */
class StatusWatch
{
public:
    // PUBLIC_INTERFACE
    /** Transfer a watch without changing its snapshot/change ordering. */
    StatusWatch(StatusWatch&&) noexcept = default;
    // PUBLIC_INTERFACE
    /** Release the previous watch and transfer another. */
    StatusWatch& operator=(StatusWatch&&) noexcept = default;
    // PUBLIC_INTERFACE
    /** Pop oldest snapshot/change, or nullopt; throws overflow_error on overflow. */
    std::optional<Status> pop();

private:
    friend class StatusSource;
    struct Queue;
    explicit StatusWatch(std::shared_ptr<Queue> queue);
    std::shared_ptr<Queue> queue_;
};

// PUBLIC_INTERFACE
/** Thread-safe source publisher. Never performs socket I/O or HAL callbacks. */
class StatusSource
{
public:
    // PUBLIC_INTERFACE
    /** Create source inventory entry; initial revision is 1. */
    explicit StatusSource(Status initial);
    // PUBLIC_INTERFACE
    /** Destroy publisher; outstanding watches remain safely owned. */
    ~StatusSource();
    StatusSource(const StatusSource&) = delete;
    StatusSource& operator=(const StatusSource&) = delete;
    // PUBLIC_INTERFACE
    /** Commit a full state atomically. Equivalent updates do not bump revision.
     * Identity is immutable; revision/instance supplied here are ignored.
     * Queue capacity is 64 changes; slow watchers are invalidated, never blocked.
     */
    void update(Status status);
    // PUBLIC_INTERFACE
    /** Copy the current snapshot under the source lock. */
    Status snapshot() const;
    // PUBLIC_INTERFACE
    /** Atomically install a watcher and enqueue its initial snapshot.
     * At most 64 live watches per source; throws on exhaustion.
     */
    StatusWatch watch();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// PUBLIC_INTERFACE
/** Synchronous, single-thread-owned status consumer. No HAL lifecycle effects.
 * One object is bound to one source/port/media. On EOF or nonce change destroy
 * it, fail closed, and reconnect using the caller's bounded backoff policy.
 */
class StatusClient
{
public:
    // PUBLIC_INTERFACE
    /** Authenticate and complete v1 status HELLO as PlaneControl/video or
     * AudioMixer/audio within a single overall timeout.
     */
    static StatusClient connect(const std::string& path, uid_t producerUid, SourceKind source,
                                std::int32_t port, MediaKind media,
                                Timeout timeout = Timeout{2000});
    // PUBLIC_INTERFACE
    /** Query a correlated current snapshot; does not install a watch.
     * Reject snapshots older than any revision already observed, including
     * notifications interleaved with this request.
     */
    Status getStatus(Timeout timeout = Timeout{1000});
    // PUBLIC_INTERFACE
    /** Install watch and return its atomic initial snapshot; only once. */
    Status subscribeStatus(Timeout timeout = Timeout{1000});
    // PUBLIC_INTERFACE
    /** Wait for a newer change. Discards stale/duplicate changes; a revision
     * gap suspends synchronized() and fetches a correlated fresh snapshot
     * within the original deadline before returning.
     */
    Status receiveStatus(Timeout timeout = Timeout{1000});
    // PUBLIC_INTERFACE
    /** True only after a validated snapshot or contiguous change. */
    bool synchronized() const noexcept;

private:
    StatusClient(Connection connection, Header identity, InstanceNonce nonce);
    Status request(MessageType type, Timeout timeout);
    Status checked(const Packet& packet) const;
    Connection connection_;
    Header identity_;
    InstanceNonce nonce_{};
    std::uint64_t nextRequest_ = 2;
    // Highest observed revision, including changes awaiting snapshot recovery.
    std::uint64_t revision_ = 0;
    bool subscribed_ = false;
    bool synchronized_ = false;
};

// PUBLIC_INTERFACE
/** Bounded status-only producer worker; owns listener, peers and service nonce.
 * Does not attach streams or mutate HAL state. Sources must outlive construction
 * and are retained by shared ownership. Socket work never holds source locks.
 */
class StatusService
{
public:
    // PUBLIC_INTERFACE
    /** Start worker using deployment path and authorized video/audio UIDs.
     * One watcher per source/media; up to 64 peers. Errors during startup throw.
     */
    StatusService(const std::string& path, uid_t videoUid, uid_t audioUid,
                  std::vector<std::shared_ptr<StatusSource>> sources, mode_t mode = 0600);
    // PUBLIC_INTERFACE
    /** Stop and join worker, close peers and remove this listener's inode. */
    ~StatusService();
    StatusService(const StatusService&) = delete;
    StatusService& operator=(const StatusService&) = delete;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace rdk::compositeinput_ipc
