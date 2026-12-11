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
 * @file shared_pool.cpp
 * @brief Shared-memory allocation, synchronization, and frame lifetime handling.
 */

#include <rdk/compositeinput_ipc/shared_pool.h>
#include "detail.h"

#include <array>
#include <fcntl.h>
#include <limits>
#include <new>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace rdk::compositeinput_ipc
{
namespace
{

constexpr std::size_t MaxSlots = 32;
constexpr std::uint64_t ControlMagic = 0x314c525443504948ULL;
constexpr int SizeSeals = F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;

struct Publication
{
    std::uint64_t sequence;
    std::uint64_t bytes;
};

struct Control
{
    std::uint64_t magic;
    std::uint64_t abi;
    std::uint64_t generation;
    std::uint64_t pool;
    std::uint64_t slots;
    std::uint64_t slotBytes;
    pthread_mutex_t mutex;
    Publication records[MaxSlots];
};

void checkDescription(const PoolDescription& p, std::uint64_t maxBytes)
{
    if (!p.id || !p.generation || p.slots == 0 || p.slots > MaxSlots || !p.slotBytes ||
        p.slotBytes > std::numeric_limits<std::size_t>::max() / p.slots ||
        p.payloadBytes != p.slotBytes * p.slots ||
        p.payloadBytes > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max()) ||
        p.controlBytes != sizeof(Control) || p.controlAbi != controlAbiId() ||
        p.controlBytes > maxBytes || p.payloadBytes > maxBytes - p.controlBytes)
        throw std::invalid_argument("unsupported ABI, layout or pool memory limit");
}

UniqueFd allocate(const char* name, std::uint64_t bytes, int seals = SizeSeals)
{
    UniqueFd fd(
        static_cast<int>(::syscall(SYS_memfd_create, name, MFD_CLOEXEC | MFD_ALLOW_SEALING)));
    if (fd.get() < 0)
        detail::fail("memfd_create");
    if (::ftruncate(fd.get(), static_cast<off_t>(bytes)) < 0)
        detail::fail("ftruncate memfd");
    if (::fcntl(fd.get(), F_ADD_SEALS, seals) < 0)
        detail::fail("F_ADD_SEALS");
    return fd;
}

void validateFd(int fd, std::uint64_t bytes, int access)
{
    struct stat info
    {
    };
    if (::fstat(fd, &info) < 0)
        detail::fail("fstat memfd");
    const int mode = ::fcntl(fd, F_GETFL);
    const int seals = ::fcntl(fd, F_GET_SEALS);
    if (!S_ISREG(info.st_mode) || info.st_size < 0 ||
        static_cast<std::uint64_t>(info.st_size) != bytes || mode < 0 ||
        (mode & O_ACCMODE) != access || seals < 0 || (seals & SizeSeals) != SizeSeals ||
        (seals & F_SEAL_WRITE) ||
        ((seals & F_SEAL_FUTURE_WRITE) != (access == O_RDONLY ? F_SEAL_FUTURE_WRITE : 0)))
        throw std::invalid_argument("pool fd has wrong type, access, size or seals");
}

void* mapFd(int fd, std::size_t size, int protection)
{
    void* result = ::mmap(nullptr, size, protection, MAP_SHARED, fd, 0);
    if (result == MAP_FAILED)
        detail::fail("mmap pool");
    return result;
}

std::vector<Tlv> requiredFields(const Packet& packet, MessageType type, std::uint16_t count)
{
    if (packet.header.type != type)
        throw std::invalid_argument("unexpected pool message type");
    std::vector<std::uint16_t> tags;
    for (std::uint16_t i = 1; i <= count; ++i)
        tags.push_back(i);
    auto fields = decodeTlvs(packet.payload, tags);
    if (fields.size() != count)
        throw std::invalid_argument("missing pool/frame field");
    std::sort(fields.begin(), fields.end(),
              [](const Tlv& a, const Tlv& b) { return a.tag < b.tag; });
    for (const auto& field : fields)
        (void)asU64(field);
    return fields;
}

std::uint32_t asU32(const Tlv& field)
{
    const auto value = asU64(field);
    if (value > UINT32_MAX)
        throw std::invalid_argument("out of range u32 field");
    return static_cast<std::uint32_t>(value);
}

} // namespace

std::uint64_t controlAbiId()
{
    // Fingerprint all ABI-dependent offsets plus architecture/libc identifiers.
    // The wire encoding is independent of this native shared control-page ABI.
    std::string abi = "rdk-ipc-control-v1:";
#if defined(__x86_64__)
    abi += "x86_64:";
#elif defined(__aarch64__)
    abi += "aarch64:";
#elif defined(__arm__)
    abi += "arm:";
#elif defined(__i386__)
    abi += "i386:";
#else
#error "Define and review the IPC control ABI for this architecture"
#endif
#if defined(__GLIBC__)
    abi += "glibc:" + std::to_string(__GLIBC__) + ":" + std::to_string(__GLIBC_MINOR__);
#else
#error "Define and review the IPC control ABI for this libc"
#endif
    const std::uint16_t endian = 1;
    const auto* endianByte = reinterpret_cast<const unsigned char*>(&endian);
    const std::array<std::size_t, 9> layout{sizeof(Control),
                                            alignof(Control),
                                            sizeof(pthread_mutex_t),
                                            alignof(pthread_mutex_t),
                                            offsetof(Control, mutex),
                                            offsetof(Control, records),
                                            sizeof(Publication),
                                            sizeof(void*),
                                            endianByte[0]};
    for (const auto value : layout)
        abi += ":" + std::to_string(value);
    std::uint64_t hash = 14695981039346656037ULL;
    for (const unsigned char c : abi)
    {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    return hash;
}

std::vector<std::uint8_t> poolPayload(const PoolDescription& p)
{
    return encodeTlvs({u64Field(1, p.id), u64Field(2, p.payloadBytes), u64Field(3, p.controlBytes),
                       u64Field(4, p.slots), u64Field(5, p.slotBytes), u64Field(6, p.controlAbi)});
}

PoolDescription parsePool(const Packet& packet)
{
    const auto fields = requiredFields(packet, MessageType::PoolOffer, 6);
    return {asU64(fields[0]), packet.header.generation, asU64(fields[1]), asU64(fields[2]),
            asU64(fields[5]), asU32(fields[3]),         asU64(fields[4])};
}

std::vector<std::uint8_t> framePayload(const Frame& f)
{
    return encodeTlvs({u64Field(1, f.pool), u64Field(2, f.slot), u64Field(3, f.sequence),
                       u64Field(4, f.offset), u64Field(5, f.bytes), u64Field(6, f.ptsNs),
                       u64Field(7, f.durationNs), u64Field(8, f.flags),
                       u64Field(9, f.sampleCount)});
}

Frame parseFrame(const Packet& packet)
{
    const auto fields = requiredFields(packet, MessageType::FrameReady, 9);
    return {packet.header.generation, asU64(fields[0]), asU32(fields[1]), asU64(fields[2]),
            asU64(fields[3]),         asU64(fields[4]), asU64(fields[5]), asU64(fields[6]),
            asU64(fields[7]),         asU64(fields[8])};
}

std::vector<std::uint8_t> releasePayload(const Frame& f, bool dropped)
{
    return encodeTlvs({u64Field(1, f.pool), u64Field(2, f.slot), u64Field(3, f.sequence),
                       u64Field(4, dropped ? 1 : 0)});
}

Frame parseRelease(const Packet& packet)
{
    const auto fields = requiredFields(packet, MessageType::Release, 4);
    if (asU64(fields[3]) > 1)
        throw std::invalid_argument("invalid release disposition");
    Frame frame;
    frame.generation = packet.header.generation;
    frame.pool = asU64(fields[0]);
    frame.slot = asU32(fields[1]);
    frame.sequence = asU64(fields[2]);
    return frame;
}

struct SharedPool::Impl
{
    PoolDescription description;
    UniqueFd payload;
    UniqueFd exportedPayload;
    UniqueFd control;
    void* mapping = MAP_FAILED;
    Control* page = nullptr;
    bool producer = false;
    bool retired = false;
    Timeout lockTimeout{100};
    std::uint64_t lastSequence = 0;
    std::array<std::uint64_t, MaxSlots> outstanding{};

    ~Impl()
    {
        if (mapping != MAP_FAILED)
            ::munmap(mapping, static_cast<std::size_t>(description.payloadBytes));
        if (page)
            ::munmap(page, sizeof(Control));
        // Do not destroy a mutex that a remote process might still access.
    }

    void lock()
    {
        const auto until = detail::deadline(lockTimeout);
        for (;;)
        {
            const int error = ::pthread_mutex_trylock(&page->mutex);
            if (error == 0)
                return;
            if (error == EOWNERDEAD)
            {
                // Leave it non-recoverable. Publication may have been interrupted.
                ::pthread_mutex_unlock(&page->mutex);
            }
            if (error != EBUSY || detail::Clock::now() >= until)
            {
                retired = true;
                throw std::system_error(error == EBUSY ? ETIMEDOUT : error, std::generic_category(),
                                        "pool mutex retired");
            }
            ::poll(nullptr, 0, 1);
        }
    }

    void unlock()
    {
        const int error = ::pthread_mutex_unlock(&page->mutex);
        if (error)
        {
            retired = true;
            throw std::system_error(error, std::generic_category(), "pool mutex unlock");
        }
    }
};

SharedPool::SharedPool(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
SharedPool::~SharedPool() = default;
SharedPool::SharedPool(SharedPool&&) noexcept = default;
SharedPool& SharedPool::operator=(SharedPool&&) noexcept = default;

SharedPool SharedPool::create(std::uint64_t generation, std::uint64_t id, std::uint32_t slots,
                              std::uint64_t slotBytes, std::uint64_t maxBytes, Timeout lockTimeout)
{
    (void)detail::deadline(lockTimeout);
    if (slots == 0 || slots > MaxSlots || slotBytes > UINT64_MAX / slots)
        throw std::invalid_argument("pool allocation overflow/slot count");
    auto impl = std::make_unique<Impl>();
    impl->description = {id,    generation, slotBytes * slots, sizeof(Control), controlAbiId(),
                         slots, slotBytes};
    checkDescription(impl->description, maxBytes);
    impl->producer = true;
    impl->lockTimeout = lockTimeout;
    impl->payload = allocate("rdk-ipc-payload", impl->description.payloadBytes,
                             SizeSeals & ~F_SEAL_SEAL);
    impl->control = allocate("rdk-ipc-control", sizeof(Control));
    // dup() is not sufficient: it would preserve O_RDWR.
    const auto path = "/proc/self/fd/" + std::to_string(impl->payload.get());
    impl->exportedPayload.reset(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    if (impl->exportedPayload.get() < 0)
        detail::fail("open read-only memfd view");
    impl->mapping =
        mapFd(impl->payload.get(), static_cast<std::size_t>(impl->description.payloadBytes),
              PROT_READ | PROT_WRITE);
    // Preserve only the producer's existing writable mapping. Reopening the
    // exported read-only fd must not allow writes or new writable mappings.
    if (::fcntl(impl->payload.get(), F_ADD_SEALS, F_SEAL_FUTURE_WRITE | F_SEAL_SEAL) < 0)
        detail::fail("F_ADD_SEALS payload write protection");
    impl->page =
        new (mapFd(impl->control.get(), sizeof(Control), PROT_READ | PROT_WRITE)) Control{};
    auto& page = *impl->page;
    page.magic = ControlMagic;
    page.abi = controlAbiId();
    page.generation = generation;
    page.pool = id;
    page.slots = slots;
    page.slotBytes = slotBytes;
    pthread_mutexattr_t attributes;
    int error = ::pthread_mutexattr_init(&attributes);
    if (error)
        throw std::system_error(error, std::generic_category(), "mutexattr_init");
    error = ::pthread_mutexattr_setpshared(&attributes, PTHREAD_PROCESS_SHARED);
    if (!error)
        error = ::pthread_mutexattr_setrobust(&attributes, PTHREAD_MUTEX_ROBUST);
    if (!error)
        error = ::pthread_mutex_init(&page.mutex, &attributes);
    ::pthread_mutexattr_destroy(&attributes);
    if (error)
        throw std::system_error(error, std::generic_category(), "initialize shared mutex");
    return SharedPool(std::move(impl));
}

SharedPool SharedPool::import(const PoolDescription& description, UniqueFd payload,
                              UniqueFd control, std::uint64_t maxBytes, Timeout lockTimeout)
{
    (void)detail::deadline(lockTimeout);
    checkDescription(description, maxBytes);
    validateFd(payload.get(), description.payloadBytes, O_RDONLY);
    validateFd(control.get(), sizeof(Control), O_RDWR);
    auto impl = std::make_unique<Impl>();
    impl->description = description;
    impl->lockTimeout = lockTimeout;
    impl->payload = std::move(payload);
    impl->control = std::move(control);
    impl->mapping =
        mapFd(impl->payload.get(), static_cast<std::size_t>(description.payloadBytes), PROT_READ);
    impl->page =
        static_cast<Control*>(mapFd(impl->control.get(), sizeof(Control), PROT_READ | PROT_WRITE));
    const auto& page = *impl->page;
    if (page.magic != ControlMagic || page.abi != description.controlAbi ||
        page.generation != description.generation || page.pool != description.id ||
        page.slots != description.slots || page.slotBytes != description.slotBytes)
        throw std::invalid_argument("control page does not match pool offer");
    // Also test synchronization before accepting the pool.
    impl->lock();
    impl->unlock();
    return SharedPool(std::move(impl));
}

PoolDescription SharedPool::description() const
{
    return impl_->description;
}

std::vector<int> SharedPool::exportFds() const
{
    if (!impl_->producer || impl_->retired)
        throw std::logic_error("only a live producer can export a pool");
    return {impl_->exportedPayload.get(), impl_->control.get()};
}

Frame SharedPool::publish(std::uint32_t slot, std::uint64_t sequence,
                          const std::vector<std::uint8_t>& bytes, std::uint64_t ptsNs,
                          std::uint64_t durationNs, std::uint64_t flags, std::uint64_t sampleCount)
{
    auto& p = *impl_;
    const auto& d = p.description;
    if (!p.producer || !available(slot) || sequence <= p.lastSequence || bytes.empty() ||
        bytes.size() > d.slotBytes)
        throw std::invalid_argument("invalid publication/held slot/retired pool");
    const auto offset = slot * d.slotBytes;
    std::memcpy(static_cast<std::uint8_t*>(p.mapping) + offset, bytes.data(), bytes.size());
    p.lock();
    p.page->records[slot] = {sequence, bytes.size()};
    p.unlock();
    p.outstanding[slot] = sequence;
    p.lastSequence = sequence;
    return {d.generation, d.id,  slot,       sequence, offset,
            bytes.size(), ptsNs, durationNs, flags,    sampleCount};
}

FrameView SharedPool::acquire(const Frame& frame)
{
    auto& p = *impl_;
    const auto& d = p.description;
    if (p.producer || p.retired || frame.generation != d.generation || frame.pool != d.id ||
        frame.slot >= d.slots || !frame.bytes || frame.sequence <= p.lastSequence ||
        frame.offset > d.payloadBytes || frame.bytes > d.payloadBytes - frame.offset ||
        frame.offset != frame.slot * d.slotBytes || frame.bytes > d.slotBytes)
        throw std::invalid_argument("invalid/stale frame identity or bounds");
    p.lock();
    const auto record = p.page->records[frame.slot];
    p.unlock();
    if (record.sequence != frame.sequence || record.bytes != frame.bytes)
    {
        p.retired = true;
        throw std::invalid_argument("frame does not match synchronized publication");
    }
    p.lastSequence = frame.sequence;
    return {static_cast<const std::uint8_t*>(p.mapping) + frame.offset,
            static_cast<std::size_t>(frame.bytes)};
}

bool SharedPool::release(const Frame& frame)
{
    auto& p = *impl_;
    const auto& d = p.description;
    if (!p.producer || p.retired || frame.generation != d.generation || frame.pool != d.id ||
        frame.slot >= d.slots || !frame.sequence || p.outstanding[frame.slot] != frame.sequence)
        return false;
    p.outstanding[frame.slot] = 0;
    return true;
}

bool SharedPool::available(std::uint32_t slot) const
{
    const auto& p = *impl_;
    return p.producer && !p.retired && slot < p.description.slots && p.outstanding[slot] == 0;
}

void SharedPool::retire() noexcept
{
    if (impl_)
        impl_->retired = true;
}

} // namespace rdk::compositeinput_ipc
