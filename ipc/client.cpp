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
 * @file client.cpp
 * @brief Unix-domain connection and status client implementation.
 */

#include <rdk/compositeinput_ipc/ipc.h>
#include "detail.h"

namespace rdk::compositeinput_ipc
{

Connection Client::connect(const std::string& path, uid_t producerUid, Timeout timeout)
{
    const auto addr = detail::address(path);
    const auto until = detail::deadline(timeout);
    UniqueFd fd(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (fd.get() < 0)
        detail::fail("socket");
    if (::connect(fd.get(), reinterpret_cast<const sockaddr*>(&addr), detail::addressSize(addr)) <
        0)
    {
        // AF_UNIX EAGAIN (full listener queue) is not a pending connection.
        // Return it to the caller's bounded reconnect/backoff policy.
        if (errno != EINPROGRESS)
            detail::fail("connect");
        detail::wait(fd.get(), POLLOUT, until);
        int error = 0;
        socklen_t length = sizeof(error);
        if (::getsockopt(fd.get(), SOL_SOCKET, SO_ERROR, &error, &length) < 0)
            detail::fail("connect SO_ERROR");
        if (error)
        {
            errno = error;
            detail::fail("connect");
        }
    }
    return Connection(std::move(fd), producerUid);
}

StatusClient::StatusClient(Connection connection, Header identity, InstanceNonce nonce)
    : connection_(std::move(connection)), identity_(identity), nonce_(nonce)
{
}

StatusClient StatusClient::connect(const std::string& path, uid_t producerUid, SourceKind source,
                                   std::int32_t port, MediaKind media, Timeout timeout)
{
    const auto until = detail::deadline(timeout);
    Header h;
    h.source = source;
    h.port = port;
    h.media = media;
    h.type = MessageType::Hello;
    h.messageId = 1;
    // Validate identity before opening a socket.
    const auto payload = detail::statusHello(media);
    (void)encode(h, payload);
    auto connection = Client::connect(path, producerUid, detail::remaining(until));
    connection.send(h, payload, {}, detail::remaining(until));
    const auto ack = connection.receive(detail::remaining(until));
    if (ack.header.messageId != h.messageId || ack.header.source != source ||
        ack.header.port != port || ack.header.media != media)
        throw std::invalid_argument("status HELLO_ACK identity/correlation mismatch");
    const auto nonce = detail::parseStatusHello(ack, true);
    return StatusClient(std::move(connection), h, nonce);
}

Status StatusClient::checked(const Packet& packet) const
{
    if (packet.header.source != identity_.source || packet.header.port != identity_.port ||
        packet.header.media != identity_.media)
        throw std::invalid_argument("status source/media mismatch");
    auto status = parseStatus(packet);
    if (status.instance != nonce_)
        throw std::invalid_argument("status service instance changed");
    return status;
}

Status StatusClient::request(MessageType type, Timeout timeout)
{
    const auto until = detail::deadline(timeout);
    synchronized_ = false;
    if (!nextRequest_ || nextRequest_ == UINT64_MAX)
        throw std::overflow_error("status request IDs exhausted");
    auto h = identity_;
    h.type = type;
    h.messageId = nextRequest_++;
    // A failed in-flight request leaves reply/subscription state ambiguous.
    // Never retry it on this connection or accept an unrelated late snapshot.
    struct RequestGuard
    {
        Connection& connection;
        bool complete = false;
        ~RequestGuard()
        {
            if (!complete)
                ::shutdown(connection.nativeHandle(), SHUT_RDWR);
        }
    } guard{connection_};
    connection_.send(h, {}, {}, detail::remaining(until));
    for (;;)
    {
        const auto packet = connection_.receive(detail::remaining(until));
        if (packet.header.type == MessageType::Error)
            throw std::runtime_error("status request rejected by producer");
        const auto status = checked(packet);
        if (packet.header.type == MessageType::StatusChanged && subscribed_ &&
            packet.header.messageId == 0)
        {
            // The reply must cover every change observed before it. Ignoring
            // these revisions could incorrectly synchronize to an older state.
            revision_ = std::max(revision_, status.revision);
            if (detail::Clock::now() >= until)
                throw std::system_error(ETIMEDOUT, std::generic_category(),
                                        "status snapshot deadline");
            continue;
        }
        if (packet.header.type != MessageType::StatusSnapshot ||
            packet.header.messageId != h.messageId || status.revision < revision_)
            throw std::invalid_argument("invalid status snapshot correlation/revision");
        revision_ = status.revision;
        synchronized_ = true;
        guard.complete = true;
        return status;
    }
}

Status StatusClient::getStatus(Timeout timeout)
{
    return request(MessageType::GetStatus, timeout);
}

Status StatusClient::subscribeStatus(Timeout timeout)
{
    if (subscribed_)
        throw std::logic_error("status already subscribed");
    auto status = request(MessageType::SubscribeStatus, timeout);
    subscribed_ = true;
    return status;
}

Status StatusClient::receiveStatus(Timeout timeout)
{
    if (!subscribed_)
        throw std::logic_error("subscribeStatus must complete before receiveStatus");
    const auto until = detail::deadline(timeout);
    try
    {
        // After an interrupted recovery, queued notifications are not sufficient
        // proof of synchronization; first acquire a correlated snapshot.
        if (!synchronized_)
            return getStatus(detail::remaining(until));
        for (;;)
        {
            const auto packet = connection_.receive(detail::remaining(until));
            const auto status = checked(packet);
            if (packet.header.type != MessageType::StatusChanged || packet.header.messageId)
                throw std::invalid_argument("expected unsolicited STATUS_CHANGED");
            if (status.revision > revision_)
            {
                if (status.revision - revision_ != 1)
                {
                    synchronized_ = false;
                    // Even though this change cannot be applied contiguously,
                    // recovery must not accept a snapshot older than it.
                    revision_ = status.revision;
                    return getStatus(detail::remaining(until));
                }
                revision_ = status.revision;
                return status;
            }
            if (detail::Clock::now() >= until)
                throw std::system_error(ETIMEDOUT, std::generic_category(),
                                        "status change deadline");
        }
    }
    catch (const std::system_error& error)
    {
        synchronized_ = false;
        if (error.code().value() != ETIMEDOUT)
            ::shutdown(connection_.nativeHandle(), SHUT_RDWR);
        throw;
    }
    catch (...)
    {
        synchronized_ = false;
        ::shutdown(connection_.nativeHandle(), SHUT_RDWR);
        throw;
    }
}

bool StatusClient::synchronized() const noexcept
{
    return synchronized_;
}

} // namespace rdk::compositeinput_ipc
