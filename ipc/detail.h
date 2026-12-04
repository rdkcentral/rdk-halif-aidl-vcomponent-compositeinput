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
 * @file detail.h
 * @brief Internal IPC socket, deadline, and protocol helpers.
 */

#include <rdk/compositeinput_ipc/ipc.h>
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstring>
#include <poll.h>
#include <stdexcept>
#include <system_error>
#include <sys/socket.h>
#include <sys/un.h>

namespace rdk::compositeinput_ipc::detail
{

using Clock = std::chrono::steady_clock;

// Internal status handshake schema; all scalars are required u64 TLVs.
std::vector<std::uint8_t> statusHello(MediaKind media, const InstanceNonce* nonce = nullptr);
InstanceNonce parseStatusHello(const Packet& packet, bool acknowledgement);

inline Timeout remaining(Clock::time_point until)
{
    const auto left = until - Clock::now();
    if (left <= Clock::duration::zero())
        return Timeout{0};
    return std::chrono::duration_cast<Timeout>(left) + Timeout{1};
}

inline void fail(const char* operation)
{
    throw std::system_error(errno, std::generic_category(), operation);
}

inline Clock::time_point deadline(Timeout timeout)
{
    if (timeout.count() < 0 || timeout.count() > INT_MAX)
        throw std::invalid_argument("timeout must be in [0, INT_MAX] milliseconds");
    return Clock::now() + timeout;
}

inline void wait(int fd, short events, Clock::time_point until)
{
    for (;;)
    {
        const auto remaining = until - Clock::now();
        const auto ms = std::chrono::duration_cast<Timeout>(remaining);
        // Round up positive sub-millisecond waits, without extending the deadline.
        const int timeout = remaining <= Clock::duration::zero()
                                ? 0
                                : static_cast<int>(std::min<std::int64_t>(INT_MAX, ms.count() + 1));
        pollfd pfd{fd, events, 0};
        const int result = ::poll(&pfd, 1, timeout);
        if (result > 0)
        {
            if (pfd.revents & POLLNVAL)
            {
                errno = EBADF;
                fail("poll");
            }
            if (pfd.revents & (events | POLLERR | POLLHUP))
                return; // Let the actual syscall report EOF / socket error.
        }
        else if (result == 0)
        {
            throw std::system_error(ETIMEDOUT, std::generic_category(), "IPC deadline");
        }
        else if (errno != EINTR)
        {
            fail("poll");
        }
        if (Clock::now() >= until)
            throw std::system_error(ETIMEDOUT, std::generic_category(), "IPC deadline");
    }
}

inline sockaddr_un address(const std::string& path)
{
    sockaddr_un addr{};
    if (path.empty() || path.front() != '/' || path.find('\0') != std::string::npos ||
        path.size() >= sizeof(addr.sun_path))
        throw std::invalid_argument("IPC requires an absolute, bounded filesystem path");
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    return addr;
}

inline socklen_t addressSize(const sockaddr_un& addr)
{
    return static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + std::strlen(addr.sun_path) + 1);
}

inline void put(std::vector<std::uint8_t>& bytes, std::size_t at, std::uint64_t value,
                std::size_t width)
{
    for (std::size_t i = 0; i < width; ++i)
        bytes.at(at + i) = static_cast<std::uint8_t>(value >> (8 * i));
}

inline std::uint64_t get(const std::vector<std::uint8_t>& bytes, std::size_t at, std::size_t width)
{
    std::uint64_t result = 0;
    for (std::size_t i = 0; i < width; ++i)
        result |= std::uint64_t{bytes.at(at + i)} << (8 * i);
    return result;
}

} // namespace rdk::compositeinput_ipc::detail
