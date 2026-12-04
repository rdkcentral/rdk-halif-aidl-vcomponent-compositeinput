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
 * @file protocol.cpp
 * @brief IPC wire encoding, validation, and descriptor-transfer implementation.
 */

#include <rdk/compositeinput_ipc/ipc.h>
#include "detail.h"

#include <array>
#include <set>
#include <unistd.h>

namespace rdk::compositeinput_ipc
{
namespace
{

std::vector<Tlv> parseTlvs(const std::vector<std::uint8_t>& bytes)
{
    if (bytes.size() > MaxPacketBytes - HeaderBytes)
        throw std::invalid_argument("TLV payload exceeds packet cap");
    std::vector<Tlv> result;
    std::set<std::uint16_t> seen;
    std::size_t at = 0;
    while (at < bytes.size())
    {
        if (bytes.size() - at < 8)
            throw std::invalid_argument("truncated TLV header");
        const auto tag = static_cast<std::uint16_t>(detail::get(bytes, at, 2));
        const auto flags = detail::get(bytes, at + 2, 2);
        const auto length = detail::get(bytes, at + 4, 4);
        at += 8;
        if (!tag || flags > 1 || !seen.insert(tag).second || length > bytes.size() - at)
            throw std::invalid_argument("invalid or duplicate TLV");
        result.push_back({tag, flags != 0, {bytes.begin() + at, bytes.begin() + at + length}});
        at += static_cast<std::size_t>(length);
    }
    return result;
}

void validateHeader(const Header& h)
{
    const auto type = static_cast<std::uint16_t>(h.type);
    if (type < 1 || type > 23 || h.port < 0 ||
        (h.source != SourceKind::Hdmi && h.source != SourceKind::Composite) ||
        (h.media != MediaKind::Video && h.media != MediaKind::Audio))
        throw std::invalid_argument("invalid IPC header identity/type");
}

void validateFdCount(MessageType type, std::size_t count)
{
    if (count != (type == MessageType::PoolOffer ? 2u : 0u))
        throw std::invalid_argument("only POOL_OFFER carries exactly two fds");
}

} // namespace

UniqueFd::UniqueFd(int fd) noexcept : fd_(fd) {}
UniqueFd::~UniqueFd()
{
    reset();
}
UniqueFd::UniqueFd(UniqueFd&& other) noexcept : fd_(other.release()) {}
UniqueFd& UniqueFd::operator=(UniqueFd&& other) noexcept
{
    if (this != &other)
        reset(other.release());
    return *this;
}
int UniqueFd::get() const noexcept
{
    return fd_;
}
int UniqueFd::release() noexcept
{
    const int fd = fd_;
    fd_ = -1;
    return fd;
}
void UniqueFd::reset(int fd) noexcept
{
    // On Linux close() must not be retried after EINTR: the number may be reused.
    const int saved = errno;
    if (fd_ >= 0 && fd_ != fd)
        ::close(fd_);
    fd_ = fd;
    errno = saved;
}

std::vector<std::uint8_t> encodeTlvs(const std::vector<Tlv>& fields)
{
    std::vector<std::uint8_t> bytes;
    for (const auto& field : fields)
    {
        if (field.value.size() > MaxPacketBytes - HeaderBytes - 8 ||
            bytes.size() > MaxPacketBytes - HeaderBytes - 8 - field.value.size())
            throw std::invalid_argument("TLV payload exceeds packet cap");
        const auto at = bytes.size();
        bytes.resize(at + 8 + field.value.size());
        detail::put(bytes, at, field.tag, 2);
        detail::put(bytes, at + 2, field.mandatory ? 1 : 0, 2);
        detail::put(bytes, at + 4, field.value.size(), 4);
        std::copy(field.value.begin(), field.value.end(), bytes.begin() + at + 8);
    }
    (void)parseTlvs(bytes);
    return bytes;
}

std::vector<Tlv> decodeTlvs(const std::vector<std::uint8_t>& payload,
                            const std::vector<std::uint16_t>& knownTags)
{
    auto fields = parseTlvs(payload);
    std::vector<Tlv> result;
    for (auto& field : fields)
    {
        if (std::find(knownTags.begin(), knownTags.end(), field.tag) != knownTags.end())
            result.push_back(std::move(field));
        else if (field.mandatory)
            throw std::invalid_argument("unknown mandatory TLV tag");
    }
    return result;
}

Tlv u64Field(std::uint16_t tag, std::uint64_t value, bool mandatory)
{
    Tlv field{tag, mandatory, std::vector<std::uint8_t>(8)};
    detail::put(field.value, 0, value, 8);
    return field;
}
std::uint64_t asU64(const Tlv& field)
{
    if (field.value.size() != 8)
        throw std::invalid_argument("expected an eight-byte TLV scalar");
    return detail::get(field.value, 0, 8);
}

std::vector<std::uint8_t> encode(const Header& h, const std::vector<std::uint8_t>& payload)
{
    validateHeader(h);
    (void)parseTlvs(payload);
    std::vector<std::uint8_t> bytes(HeaderBytes + payload.size(), 0);
    bytes[0] = 'H';
    bytes[1] = 'C';
    bytes[2] = 'I';
    bytes[3] = 'P';
    detail::put(bytes, 4, 1, 2); // Major 1, minor 0.
    detail::put(bytes, 8, static_cast<std::uint16_t>(h.type), 2);
    detail::put(bytes, 12, HeaderBytes, 4);
    detail::put(bytes, 16, payload.size(), 4);
    detail::put(bytes, 20, static_cast<std::uint16_t>(h.source), 2);
    detail::put(bytes, 22, static_cast<std::uint16_t>(h.media), 2);
    detail::put(bytes, 24, static_cast<std::uint32_t>(h.port), 4);
    detail::put(bytes, 32, h.session, 8);
    detail::put(bytes, 40, h.generation, 8);
    detail::put(bytes, 48, h.messageId, 8);
    detail::put(bytes, 56, h.revision, 8);
    std::copy(payload.begin(), payload.end(), bytes.begin() + HeaderBytes);
    return bytes;
}

Packet decode(const std::vector<std::uint8_t>& bytes)
{
    if (bytes.size() < HeaderBytes || bytes.size() > MaxPacketBytes || bytes[0] != 'H' ||
        bytes[1] != 'C' || bytes[2] != 'I' || bytes[3] != 'P' || detail::get(bytes, 4, 2) != 1 ||
        detail::get(bytes, 6, 2) != 0 || detail::get(bytes, 10, 2) != 0 ||
        detail::get(bytes, 12, 4) != HeaderBytes ||
        detail::get(bytes, 16, 4) != bytes.size() - HeaderBytes ||
        detail::get(bytes, 24, 4) > INT32_MAX || detail::get(bytes, 28, 4) != 0)
        throw std::invalid_argument("malformed or unsupported HCIP v1.0 packet");
    Packet packet;
    auto& h = packet.header;
    h.type = static_cast<MessageType>(detail::get(bytes, 8, 2));
    h.source = static_cast<SourceKind>(detail::get(bytes, 20, 2));
    h.media = static_cast<MediaKind>(detail::get(bytes, 22, 2));
    h.port = static_cast<std::int32_t>(detail::get(bytes, 24, 4));
    h.session = detail::get(bytes, 32, 8);
    h.generation = detail::get(bytes, 40, 8);
    h.messageId = detail::get(bytes, 48, 8);
    h.revision = detail::get(bytes, 56, 8);
    validateHeader(h);
    packet.payload.assign(bytes.begin() + HeaderBytes, bytes.end());
    (void)parseTlvs(packet.payload);
    return packet;
}

Connection::Connection(UniqueFd fd, uid_t allowedUid) : fd_(std::move(fd))
{
    ucred credentials{};
    socklen_t size = sizeof(credentials);
    if (::getsockopt(fd_.get(), SOL_SOCKET, SO_PEERCRED, &credentials, &size) < 0)
        detail::fail("SO_PEERCRED");
    if (size != sizeof(credentials) || credentials.uid != allowedUid)
        throw std::system_error(EACCES, std::generic_category(), "unauthorized IPC peer UID");
    peer_ = {credentials.pid, credentials.uid, credentials.gid};
}
PeerCredentials Connection::peer() const noexcept
{
    return peer_;
}
int Connection::nativeHandle() const noexcept
{
    return fd_.get();
}

void Connection::abortIo() noexcept
{
    // Keep the descriptor owned and stable until all I/O has quiesced.
    // shutdown wakes the other direction without allowing descriptor reuse.
    const int saved = errno;
    (void)::shutdown(fd_.get(), SHUT_RDWR);
    errno = saved;
}

void Connection::send(const Header& header, const std::vector<std::uint8_t>& payload,
                      const std::vector<int>& fds, Timeout timeout)
{
    const auto until = detail::deadline(timeout);
    const auto bytes = encode(header, payload);
    validateFdCount(header.type, fds.size());
    for (const int fd : fds)
        if (fd < 0)
            throw std::invalid_argument("negative descriptor");
    iovec io{const_cast<std::uint8_t*>(bytes.data()), bytes.size()};
    alignas(cmsghdr) std::array<unsigned char, CMSG_SPACE(2 * sizeof(int))> control{};
    msghdr message{};
    message.msg_iov = &io;
    message.msg_iovlen = 1;
    if (!fds.empty())
    {
        message.msg_control = control.data();
        message.msg_controllen = control.size();
        auto* ancillary = CMSG_FIRSTHDR(&message);
        ancillary->cmsg_level = SOL_SOCKET;
        ancillary->cmsg_type = SCM_RIGHTS;
        ancillary->cmsg_len = CMSG_LEN(2 * sizeof(int));
        std::memcpy(CMSG_DATA(ancillary), fds.data(), 2 * sizeof(int));
    }
    for (;;)
    {
        detail::wait(fd_.get(), POLLOUT, until);
        const auto sent = ::sendmsg(fd_.get(), &message, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (sent >= 0)
        {
            if (static_cast<std::size_t>(sent) != bytes.size())
            {
                abortIo();
                throw std::runtime_error("partial seqpacket send");
            }
            return;
        }
        if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
            detail::fail("sendmsg");
        if (detail::Clock::now() >= until)
            throw std::system_error(ETIMEDOUT, std::generic_category(), "send deadline");
    }
}

Packet Connection::receive(Timeout timeout)
{
    const auto until = detail::deadline(timeout);
    std::vector<std::uint8_t> bytes(MaxPacketBytes);
    // More than Linux's maximum of 253 SCM_RIGHTS fds: collect and close even
    // malicious extras, rather than leaking them on a protocol rejection.
    alignas(cmsghdr) std::array<unsigned char, CMSG_SPACE(256 * sizeof(int))> control{};
    std::vector<UniqueFd> received;
    received.reserve(256); // No allocation failure between recvmsg and fd adoption.
    msghdr message{};
    ssize_t count;
    for (;;)
    {
        detail::wait(fd_.get(), POLLIN, until);
        iovec io{bytes.data(), bytes.size()};
        message = {};
        message.msg_iov = &io;
        message.msg_iovlen = 1;
        message.msg_control = control.data();
        message.msg_controllen = control.size();
        count = ::recvmsg(fd_.get(), &message, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
        if (count >= 0)
            break;
        if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
            detail::fail("recvmsg");
        if (detail::Clock::now() >= until)
            throw std::system_error(ETIMEDOUT, std::generic_category(), "receive deadline");
    }
    bool badAncillary = false;
    for (auto* cmsg = CMSG_FIRSTHDR(&message); cmsg; cmsg = CMSG_NXTHDR(&message, cmsg))
    {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS ||
            cmsg->cmsg_len < CMSG_LEN(0))
        {
            badAncillary = true;
            continue;
        }
        const auto size = cmsg->cmsg_len - CMSG_LEN(0);
        if (size % sizeof(int))
            badAncillary = true;
        for (std::size_t at = 0; at + sizeof(int) <= size; at += sizeof(int))
        {
            int fd;
            std::memcpy(&fd, CMSG_DATA(cmsg) + at, sizeof(fd));
            received.emplace_back(fd);
        }
    }
    try
    {
        if (count == 0)
            throw std::system_error(ECONNRESET, std::generic_category(), "IPC peer closed");
        if (badAncillary || (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)))
            throw std::invalid_argument("truncated packet or invalid ancillary data");
        bytes.resize(static_cast<std::size_t>(count));
        auto packet = decode(bytes);
        validateFdCount(packet.header.type, received.size());
        packet.fds = std::move(received);
        return packet;
    }
    catch (...)
    {
        abortIo();
        throw;
    }
}

} // namespace rdk::compositeinput_ipc
