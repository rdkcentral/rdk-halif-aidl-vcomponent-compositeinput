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
 * @file status.cpp
 * @brief Status serialization and source-state storage implementation.
 */

#include <rdk/compositeinput_ipc/ipc.h>
#include "detail.h"

#include <deque>
#include <limits>
#include <mutex>

namespace rdk::compositeinput_ipc
{
namespace
{

void validateState(const Status& s)
{
    static const std::vector<std::string> states{"CLOSED",  "OPENING",  "READY",   "STARTING",
                                                 "STARTED", "STOPPING", "CLOSING", "ERROR"};
    if (s.port < 0 || (s.source != SourceKind::Hdmi && s.source != SourceKind::Composite) ||
        std::find(states.begin(), states.end(), s.lifecycle) == states.end() ||
        static_cast<std::uint64_t>(s.signal) > 4 || static_cast<std::uint64_t>(s.profile) > 4 ||
        s.formats.size() > 3 || (s.hdmiVic && (s.source != SourceKind::Hdmi || *s.hdmiVic > 255)))
        throw std::invalid_argument("invalid status state/identity");
    std::vector<std::uint64_t> seen;
    for (auto format : s.formats)
    {
        if ((format != 1 && format != 2 && format != 3) ||
            std::find(seen.begin(), seen.end(), format) != seen.end())
            throw std::invalid_argument("invalid/duplicate status format");
        seen.push_back(format);
    }
    if (s.sourceReady &&
        (!s.connected || s.lifecycle != "STARTED" || s.signal != StatusSignal::Locked ||
         s.profile != ProfileState::Ready || s.formats.empty() || !s.generation))
        throw std::invalid_argument("ready status violates source eligibility");
}

const Tlv& required(const std::vector<Tlv>& fields, std::uint16_t tag)
{
    const auto it =
        std::find_if(fields.begin(), fields.end(), [tag](const Tlv& f) { return f.tag == tag; });
    if (it == fields.end())
        throw std::invalid_argument("missing required status/hello field");
    return *it;
}

} // namespace

std::vector<std::uint8_t> statusPayload(const Status& s)
{
    validateState(s);
    std::vector<std::uint8_t> formats;
    for (auto value : s.formats)
    {
        const auto at = formats.size();
        formats.resize(at + 8);
        detail::put(formats, at, value, 8);
    }
    std::vector<Tlv> fields{{1, true, {s.lifecycle.begin(), s.lifecycle.end()}},
                            u64Field(2, s.connected),
                            u64Field(3, static_cast<std::uint64_t>(s.signal)),
                            u64Field(4, static_cast<std::uint64_t>(s.profile)),
                            u64Field(5, s.sourceReady),
                            {6, true, {s.instance.begin(), s.instance.end()}},
                            {7, true, std::move(formats)},
                            u64Field(8, s.lastError)};
    if (s.hdmiVic)
        fields.push_back(u64Field(9, *s.hdmiVic, false));
    return encodeTlvs(fields);
}

Status parseStatus(const Packet& packet)
{
    const auto& h = packet.header;
    if ((h.type != MessageType::StatusSnapshot && h.type != MessageType::StatusChanged) ||
        h.session || !h.revision || !packet.fds.empty() ||
        (h.media != MediaKind::Video && h.media != MediaKind::Audio))
        throw std::invalid_argument("invalid status header");
    const auto fields = decodeTlvs(packet.payload, {1, 2, 3, 4, 5, 6, 7, 8, 9});
    Status s;
    s.source = h.source;
    s.port = h.port;
    s.generation = h.generation;
    s.revision = h.revision;
    const auto& lifecycle = required(fields, 1).value;
    if (lifecycle.size() > 16)
        throw std::invalid_argument("oversized lifecycle");
    s.lifecycle.assign(lifecycle.begin(), lifecycle.end());
    const auto connected = asU64(required(fields, 2));
    const auto signal = asU64(required(fields, 3));
    const auto profile = asU64(required(fields, 4));
    const auto ready = asU64(required(fields, 5));
    if (connected > 1 || ready > 1 || signal > 4 || profile > 4)
        throw std::invalid_argument("invalid status enum/boolean");
    s.connected = connected != 0;
    s.signal = static_cast<StatusSignal>(signal);
    s.profile = static_cast<ProfileState>(profile);
    s.sourceReady = ready != 0;
    const auto& nonce = required(fields, 6).value;
    if (nonce.size() != s.instance.size() ||
        std::all_of(nonce.begin(), nonce.end(), [](auto byte) { return byte == 0; }))
        throw std::invalid_argument("invalid service nonce");
    std::copy(nonce.begin(), nonce.end(), s.instance.begin());
    const auto& formats = required(fields, 7).value;
    if (formats.size() > 24 || formats.size() % 8)
        throw std::invalid_argument("invalid format list width");
    for (std::size_t at = 0; at < formats.size(); at += 8)
        s.formats.push_back(detail::get(formats, at, 8));
    s.lastError = asU64(required(fields, 8));
    for (const auto& field : fields)
    {
        if (field.tag == 9)
        {
            const auto vic = asU64(field);
            if (vic > 255)
                throw std::invalid_argument("invalid HDMI VIC");
            s.hdmiVic = static_cast<std::uint32_t>(vic);
        }
    }
    validateState(s);
    return s;
}

namespace detail
{

std::vector<std::uint8_t> statusHello(MediaKind media, const InstanceNonce* nonce)
{
    std::vector<Tlv> fields{u64Field(1, 1),
                            u64Field(2, 1),
                            u64Field(3, 0),
                            u64Field(4, media == MediaKind::Video ? 1 : 2),
                            u64Field(5, MaxPacketBytes),
                            u64Field(6, 1)};
    if (nonce)
        fields.push_back({7, true, {nonce->begin(), nonce->end()}});
    return encodeTlvs(fields);
}

InstanceNonce parseStatusHello(const Packet& packet, bool ack)
{
    const auto& h = packet.header;
    if (h.type != (ack ? MessageType::HelloAck : MessageType::Hello) || h.session || h.generation ||
        h.revision || !h.messageId || !packet.fds.empty())
        throw std::invalid_argument("invalid status HELLO header");
    const auto fields =
        decodeTlvs(packet.payload, ack ? std::vector<std::uint16_t>{1, 2, 3, 4, 5, 6, 7}
                                       : std::vector<std::uint16_t>{1, 2, 3, 4, 5, 6});
    if (asU64(required(fields, 1)) != 1 || asU64(required(fields, 2)) != 1 ||
        asU64(required(fields, 3)) != 0 ||
        asU64(required(fields, 4)) != (h.media == MediaKind::Video ? 1u : 2u) ||
        asU64(required(fields, 5)) != MaxPacketBytes || asU64(required(fields, 6)) != 1)
        throw std::invalid_argument("unsupported status version/role/limits/transport");
    InstanceNonce nonce{};
    if (ack)
    {
        const auto& bytes = required(fields, 7).value;
        if (bytes.size() != nonce.size() ||
            std::all_of(bytes.begin(), bytes.end(), [](auto byte) { return byte == 0; }))
            throw std::invalid_argument("invalid HELLO_ACK nonce");
        std::copy(bytes.begin(), bytes.end(), nonce.begin());
    }
    return nonce;
}

} // namespace detail

struct StatusWatch::Queue
{
    std::mutex mutex;
    std::deque<Status> pending;
    bool overflow = false;
};

struct StatusSource::Impl
{
    mutable std::mutex mutex;
    Status current;
    std::vector<std::weak_ptr<StatusWatch::Queue>> watchers;
};

StatusWatch::StatusWatch(std::shared_ptr<Queue> queue) : queue_(std::move(queue)) {}

std::optional<Status> StatusWatch::pop()
{
    std::lock_guard<std::mutex> lock(queue_->mutex);
    if (queue_->overflow)
        throw std::overflow_error("status watch overflow; reconnect/resnapshot required");
    if (queue_->pending.empty())
        return std::nullopt;
    auto result = std::move(queue_->pending.front());
    queue_->pending.pop_front();
    return result;
}

StatusSource::StatusSource(Status initial) : impl_(std::make_unique<Impl>())
{
    validateState(initial);
    initial.revision = 1;
    initial.instance = {};
    impl_->current = std::move(initial);
}
StatusSource::~StatusSource() = default;

Status StatusSource::snapshot() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->current;
}

StatusWatch StatusSource::watch()
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto& watchers = impl_->watchers;
    watchers.erase(
        std::remove_if(watchers.begin(), watchers.end(), [](const auto& w) { return w.expired(); }),
        watchers.end());
    if (watchers.size() >= 64)
        throw std::overflow_error("status watcher limit");
    auto queue = std::make_shared<StatusWatch::Queue>();
    queue->pending.push_back(impl_->current);
    watchers.push_back(queue);
    return StatusWatch(std::move(queue));
}

void StatusSource::update(Status status)
{
    validateState(status);
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto& current = impl_->current;
    if (status.source != current.source || status.port != current.port)
        throw std::invalid_argument("source identity cannot change");
    status.instance = current.instance;
    status.revision = current.revision;
    if (status.generation < current.generation)
        throw std::invalid_argument("playback generation cannot regress");
    if (statusPayload(status) == statusPayload(current) && status.generation == current.generation)
        return;
    if (current.revision == std::numeric_limits<std::uint64_t>::max())
        throw std::overflow_error("status revision exhausted");
    status.revision++;
    // Lock order is source -> queue. pop() never acquires the source mutex.
    for (auto& weak : impl_->watchers)
    {
        if (auto queue = weak.lock())
        {
            std::lock_guard<std::mutex> queueLock(queue->mutex);
            if (!queue->overflow)
            {
                if (queue->pending.size() >= 64)
                {
                    queue->pending.clear();
                    queue->overflow = true;
                }
                else
                {
                    queue->pending.push_back(status);
                }
            }
        }
    }
    impl_->current = std::move(status);
}

} // namespace rdk::compositeinput_ipc
