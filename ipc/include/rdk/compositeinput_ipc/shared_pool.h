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
 * @file shared_pool.h
 * @brief Shared-memory pool ownership, frame publication, and release API.
 */

#include <rdk/compositeinput_ipc/ipc.h>
#include <memory>

namespace rdk::compositeinput_ipc
{

/** Immutable negotiated pool description. A pool belongs to one connection. */
struct PoolDescription
{
    std::uint64_t id = 0;
    std::uint64_t generation = 0;
    std::uint64_t payloadBytes = 0;
    std::uint64_t controlBytes = 0;
    std::uint64_t controlAbi = 0;
    std::uint32_t slots = 0;
    std::uint64_t slotBytes = 0;
};

/** Frame identity, byte bounds and timing. Offsets are relative to payload base. */
struct Frame
{
    std::uint64_t generation = 0;
    std::uint64_t pool = 0;
    std::uint32_t slot = 0;
    std::uint64_t sequence = 0;
    std::uint64_t offset = 0;
    std::uint64_t bytes = 0;
    std::uint64_t ptsNs = 0;
    std::uint64_t durationNs = 0;
    std::uint64_t flags = 0;
    std::uint64_t sampleCount = 0;
};

/** Borrowed immutable bytes. Valid only while pool lives and before RELEASE. */
struct FrameView
{
    const std::uint8_t* data;
    std::size_t size;
};

// PUBLIC_INTERFACE
/** Return the local Linux/pthread control ABI fingerprint (not a wire ABI). */
std::uint64_t controlAbiId();
// PUBLIC_INTERFACE
/** Encode the frozen v1 pool-offer TLV registry; formats remain app-negotiated. */
std::vector<std::uint8_t> poolPayload(const PoolDescription& pool);
// PUBLIC_INTERFACE
/** Read all required pool-offer fields and reject unsupported mandatory tags. */
PoolDescription parsePool(const Packet& packet);
// PUBLIC_INTERFACE
/** Encode FRAME_READY fields using the frozen registry documented in README. */
std::vector<std::uint8_t> framePayload(const Frame& frame);
// PUBLIC_INTERFACE
/** Decode FRAME_READY; this does not replace pool/session/format validation. */
Frame parseFrame(const Packet& packet);
// PUBLIC_INTERFACE
/** Encode exact RELEASE identity and disposition (0=consumed, 1=dropped). */
std::vector<std::uint8_t> releasePayload(const Frame& frame, bool dropped = false);
// PUBLIC_INTERFACE
/** Decode RELEASE identity; other frame metadata is intentionally absent. */
Frame parseRelease(const Packet& packet);

// PUBLIC_INTERFACE
/** Single-stream shared memory pool with a producer-local ownership ledger.
 * Serialize all calls per instance. Never move/destroy while a backend retains
 * FrameView pointers. Imported control state is not authoritative for credits.
 * Any synchronization failure retires the local pool permanently.
 */
class SharedPool
{
public:
    // PUBLIC_INTERFACE
    /** Create bounded, sealed-size payload/control memfds.
     * Nonzero generation/id, 1..32 slots, bytes > 0, checked total <= maxBytes.
     * maxBytes limits payload + control memory; choose it from deployment limits.
     */
    static SharedPool create(std::uint64_t generation, std::uint64_t id, std::uint32_t slots,
                             std::uint64_t slotBytes, std::uint64_t maxBytes,
                             Timeout lockTimeout = Timeout{100});
    // PUBLIC_INTERFACE
    /** Adopt two received descriptors, validate sizes/seals/access/ABI and map.
     * Payload must be read-only and control read-write, in this exact order.
     * maxBytes must be the consumer's configured hard cap, not the peer's limit.
     */
    static SharedPool import(const PoolDescription& description, UniqueFd payload, UniqueFd control,
                             std::uint64_t maxBytes, Timeout lockTimeout = Timeout{100});
    // PUBLIC_INTERFACE
    /** Unmap and close local resources; never destroys a remotely held mutex. */
    ~SharedPool();
    // PUBLIC_INTERFACE
    /** Transfer local mappings and ownership ledger. */
    SharedPool(SharedPool&&) noexcept;
    // PUBLIC_INTERFACE
    /** Release old local resources and transfer this pool. */
    SharedPool& operator=(SharedPool&&) noexcept;
    SharedPool(const SharedPool&) = delete;
    SharedPool& operator=(const SharedPool&) = delete;
    // PUBLIC_INTERFACE
    /** Return the immutable cached description. */
    PoolDescription description() const;
    // PUBLIC_INTERFACE
    /** Borrow [payloadRO, controlRW] for POOL_OFFER; producer-only. */
    std::vector<int> exportFds() const;
    // PUBLIC_INTERFACE
    /** Copy bytes into a free slot and publish under the process-shared mutex.
     * Marks slot outstanding before returning. Sequence must strictly increase.
     * On send failure retire this pool; do not republish or recycle its slot.
     * Throws if held, retired, invalid, or called on an imported pool.
     */
    Frame publish(std::uint32_t slot, std::uint64_t sequence,
                  const std::vector<std::uint8_t>& bytes, std::uint64_t ptsNs = 0,
                  std::uint64_t durationNs = 0, std::uint64_t flags = 0,
                  std::uint64_t sampleCount = 0);
    // PUBLIC_INTERFACE
    /** Acquire immutable bytes after validating generation, bounds and publication.
     * Imported-pool only. Rejects duplicate/reordered sequences. Caller must finish
     * all CPU/backend access before sending exactly one RELEASE.
     */
    FrameView acquire(const Frame& frame);
    // PUBLIC_INTERFACE
    /** Restore one credit only for an exact outstanding release.
     * Returns false for duplicate, foreign, stale or retired-pool releases.
     * The owning service must first validate the connection/session identity.
     */
    bool release(const Frame& frame);
    // PUBLIC_INTERFACE
    /** Return free-slot availability; false for retired pools or invalid slots. */
    bool available(std::uint32_t slot) const;
    // PUBLIC_INTERFACE
    /** Permanently stop publishing/acquiring; never reuses held allocations. */
    void retire() noexcept;

private:
    struct Impl;
    explicit SharedPool(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace rdk::compositeinput_ipc
