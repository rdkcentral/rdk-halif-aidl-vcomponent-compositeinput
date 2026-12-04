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
 * @file server.cpp
 * @brief Unix-domain listener and status-server implementation.
 */

#include <rdk/compositeinput_ipc/ipc.h>
#include "detail.h"

#include <sys/stat.h>
#include <unistd.h>
#include <sys/random.h>
#include <atomic>
#include <thread>

namespace rdk::compositeinput_ipc
{

Server::Server(const std::string& path, mode_t mode, int backlog) : path_(path)
{
    const auto addr = detail::address(path);
    if ((mode != 0600 && mode != 0660) || backlog < 1 || backlog > 128)
        throw std::invalid_argument("socket mode must be 0600/0660; backlog must be 1..128");
    fd_.reset(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (fd_.get() < 0)
        detail::fail("socket");
    // bind itself excludes both live and stale instances. Never blindly unlink.
    if (::bind(fd_.get(), reinterpret_cast<const sockaddr*>(&addr), detail::addressSize(addr)) < 0)
        detail::fail("bind (existing socket paths are not removed)");
    try
    {
        struct stat info
        {
        };
        if (::lstat(path_.c_str(), &info) < 0)
            detail::fail("lstat bound socket");
        device_ = info.st_dev;
        inode_ = info.st_ino;
        if (::chmod(path_.c_str(), mode) < 0)
            detail::fail("chmod socket");
        if (::listen(fd_.get(), backlog) < 0)
            detail::fail("listen");
    }
    catch (...)
    {
        cleanup();
        throw;
    }
}

Server::~Server()
{
    cleanup();
}

void Server::cleanup() noexcept
{
    const int saved = errno;
    fd_.reset();
    struct stat info
    {
    };
    if (inode_ != 0 && ::lstat(path_.c_str(), &info) == 0 && S_ISSOCK(info.st_mode) &&
        info.st_dev == device_ && info.st_ino == inode_)
        ::unlink(path_.c_str());
    inode_ = 0;
    errno = saved;
}

Connection Server::accept(uid_t consumerUid, Timeout timeout)
{
    return accept(std::vector<uid_t>{consumerUid}, timeout);
}

Connection Server::accept(const std::vector<uid_t>& consumerUids, Timeout timeout)
{
    if (consumerUids.empty() || consumerUids.size() > 64)
        throw std::invalid_argument("expected 1..64 authorized UIDs");
    const auto until = detail::deadline(timeout);
    for (;;)
    {
        detail::wait(fd_.get(), POLLIN, until);
        UniqueFd client(::accept4(fd_.get(), nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK));
        if (client.get() >= 0)
        {
            ucred credentials{};
            socklen_t size = sizeof(credentials);
            if (::getsockopt(client.get(), SOL_SOCKET, SO_PEERCRED, &credentials, &size) < 0)
                detail::fail("accepted SO_PEERCRED");
            if (size != sizeof(credentials) || std::find(consumerUids.begin(), consumerUids.end(),
                                                         credentials.uid) == consumerUids.end())
                throw std::system_error(EACCES, std::generic_category(),
                                        "unauthorized IPC peer UID");
            return Connection(std::move(client), credentials.uid);
        }
        if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
            detail::fail("accept4");
        if (detail::Clock::now() >= until)
            throw std::system_error(ETIMEDOUT, std::generic_category(), "accept deadline");
    }
}

int Server::nativeHandle() const noexcept
{
    return fd_.get();
}

struct StatusService::Impl
{
    struct Peer
    {
        Connection connection;
        detail::Clock::time_point expires = detail::Clock::now() + Timeout{2000};
        std::shared_ptr<StatusSource> source;
        std::optional<StatusWatch> watch;
        Header identity;
        std::uint64_t lastRequest = 0;
        explicit Peer(Connection c) : connection(std::move(c)) {}
    };

    Server listener;
    uid_t videoUid;
    uid_t audioUid;
    std::vector<std::shared_ptr<StatusSource>> sources;
    InstanceNonce nonce{};
    std::vector<Peer> peers;
    std::atomic<bool> stopping{false};
    std::thread worker;

    Impl(const std::string& path, uid_t video, uid_t audio,
         std::vector<std::shared_ptr<StatusSource>> inventory, mode_t mode)
        : listener(path, mode), videoUid(video), audioUid(audio), sources(std::move(inventory))
    {
        if (sources.empty() || sources.size() > 256)
            throw std::invalid_argument("status source inventory must contain 1..256 entries");
        for (std::size_t i = 0; i < sources.size(); ++i)
        {
            if (!sources[i])
                throw std::invalid_argument("null status source");
            const auto s = sources[i]->snapshot();
            for (std::size_t j = 0; j < i; ++j)
            {
                const auto other = sources[j]->snapshot();
                if (s.source == other.source && s.port == other.port)
                    throw std::invalid_argument("duplicate status source");
            }
        }
        // getrandom may return short reads or EINTR.
        std::size_t at = 0;
        while (at < nonce.size())
        {
            const auto n = ::getrandom(nonce.data() + at, nonce.size() - at, 0);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                detail::fail("status service nonce");
            at += static_cast<std::size_t>(n);
        }
        if (std::all_of(nonce.begin(), nonce.end(), [](auto b) { return b == 0; }))
            throw std::runtime_error("zero status service nonce");
        worker = std::thread([this] { run(); });
    }

    ~Impl()
    {
        stopping = true;
        if (worker.joinable())
            worker.join();
    }

    void sendStatus(Peer& peer, Status status, MessageType type, std::uint64_t request)
    {
        auto h = peer.identity;
        h.type = type;
        h.messageId = request;
        h.revision = status.revision;
        h.generation = status.generation;
        status.instance = nonce;
        // Fail closed on backpressure: no blocking send or unbounded socket queue.
        peer.connection.send(h, statusPayload(status), {}, Timeout{0});
    }

    void handle(Peer& peer, const Packet& packet)
    {
        const auto& h = packet.header;
        if (!peer.source)
        {
            (void)detail::parseStatusHello(packet, false);
            const uid_t allowed = h.media == MediaKind::Video ? videoUid : audioUid;
            if (peer.connection.peer().uid != allowed)
                throw std::invalid_argument("consumer UID not authorized for requested media role");
            for (const auto& source : sources)
            {
                const auto s = source->snapshot();
                if (s.source == h.source && s.port == h.port)
                    peer.source = source;
            }
            if (!peer.source)
                throw std::invalid_argument("unknown status source");
            peer.identity = h;
            peer.identity.messageId = 0;
            auto ack = h;
            ack.type = MessageType::HelloAck;
            peer.connection.send(ack, detail::statusHello(h.media, &nonce), {}, Timeout{0});
        }
        else
        {
            if (h.source != peer.identity.source || h.port != peer.identity.port ||
                h.media != peer.identity.media || h.session || h.generation || h.revision ||
                !h.messageId || h.messageId <= peer.lastRequest ||
                !decodeTlvs(packet.payload, {}).empty())
                throw std::invalid_argument("invalid status request identity/sequence");
            if (h.type == MessageType::SubscribeStatus)
            {
                if (peer.watch)
                    throw std::invalid_argument("duplicate status subscription");
                for (const auto& other : peers)
                {
                    if (&other != &peer && other.watch && other.source == peer.source &&
                        other.identity.media == h.media)
                        throw std::invalid_argument("source/media subscription busy");
                }
                peer.watch.emplace(peer.source->watch());
                // Snapshot was queued atomically with registration.
                sendStatus(peer, *peer.watch->pop(), MessageType::StatusSnapshot, h.messageId);
            }
            else if (h.type == MessageType::GetStatus)
            {
                sendStatus(peer, peer.source->snapshot(), MessageType::StatusSnapshot, h.messageId);
            }
            else
            {
                throw std::invalid_argument("unsupported status service request");
            }
        }
        peer.lastRequest = h.messageId;
    }

    void run() noexcept
    {
        while (!stopping)
        {
            try
            {
                std::vector<pollfd> fds{{listener.nativeHandle(), POLLIN, 0}};
                for (const auto& peer : peers)
                    fds.push_back({peer.connection.nativeHandle(), POLLIN, 0});
                const int result = ::poll(fds.data(), fds.size(), 10);
                if (result < 0)
                {
                    if (errno == EINTR)
                        continue;
                    break;
                }
                // Reverse removal preserves the poll index of every remaining peer.
                for (std::size_t i = peers.size(); i-- > 0;)
                {
                    try
                    {
                        auto& peer = peers[i];
                        if (fds[i + 1].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))
                            handle(peer, peer.connection.receive(Timeout{0}));
                        if (!peer.source && detail::Clock::now() >= peer.expires)
                            throw std::runtime_error("status HELLO timeout");
                        if (peer.watch)
                        {
                            // Bound per-peer work; a hot publisher cannot starve others.
                            for (int n = 0; n < 8; ++n)
                            {
                                auto changed = peer.watch->pop();
                                if (!changed)
                                    break;
                                sendStatus(peer, std::move(*changed), MessageType::StatusChanged,
                                           0);
                            }
                        }
                    }
                    catch (...)
                    {
                        // Closing the socket is the fatal protocol/overflow response.
                        peers.erase(peers.begin() + i);
                    }
                }
                if (fds[0].revents & POLLIN)
                {
                    try
                    {
                        auto connection =
                            listener.accept(std::vector<uid_t>{videoUid, audioUid}, Timeout{0});
                        if (peers.size() < 64)
                            peers.emplace_back(std::move(connection));
                    }
                    catch (...)
                    {
                        // Unauthorized/disconnected peers do not terminate the service.
                    }
                }
            }
            catch (...)
            {
                // Allocation/resource failure must not escape a thread or retain peers.
                break;
            }
        }
        peers.clear();
    }
};

StatusService::StatusService(const std::string& path, uid_t videoUid, uid_t audioUid,
                             std::vector<std::shared_ptr<StatusSource>> sources, mode_t mode)
    : impl_(std::make_unique<Impl>(path, videoUid, audioUid, std::move(sources), mode))
{
}
StatusService::~StatusService() = default;

} // namespace rdk::compositeinput_ipc
