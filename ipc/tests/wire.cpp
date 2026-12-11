#include <rdk/compositeinput_ipc/ipc.h>
#include <rdk/compositeinput_ipc/shared_pool.h>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <sys/mman.h>
#include <unistd.h>

using namespace rdk::compositeinput_ipc;
#define CHECK(x) do { if (!(x)) throw std::runtime_error("check failed: " #x); } while (0)
struct Temp {
    std::string root;
    Temp() {
        char pattern[] = "/tmp/composite-wire-XXXXXX";
        auto* value = mkdtemp(pattern); CHECK(value); root = value;
    }
    ~Temp() { std::filesystem::remove_all(root); }
};
int main(int argc, char**) {
    try {
        // Explicit identity yields identical v1 bytes in both libraries,
        // irrespective of their intentionally different default source kind.
        Header h; h.source = SourceKind::Composite; h.port = 0;
        h.type = MessageType::StatusSnapshot; h.revision = 7;
        Status status; status.source = SourceKind::Composite;
        status.instance[0] = 42;
        auto bytes = encode(h, statusPayload(status));
        auto packet = decode(bytes);
        CHECK(parseStatus(packet).source == SourceKind::Composite);
        if (argc > 1) {
            for (auto byte : bytes)
                std::cout << std::hex << std::setfill('0') << std::setw(2) << unsigned(byte);
            std::cout << '\n'; return 0;
        }
        // Read-only fd access alone is insufficient: same-UID peers can reopen it.
        auto pool = SharedPool::create(1, 1, 3, 16, 4096);
        auto fds = pool.exportFds();
        CHECK(fcntl(fds[0], F_GET_SEALS) & F_SEAL_FUTURE_WRITE);
        CHECK(!(fcntl(fds[1], F_GET_SEALS) & F_SEAL_FUTURE_WRITE));
        const auto payloadPath = "/proc/self/fd/" + std::to_string(fds[0]);
        UniqueFd reopened(open(payloadPath.c_str(), O_RDWR | O_CLOEXEC));
        CHECK(reopened.get() >= 0);
        const char byte = 99;
        CHECK(pwrite(reopened.get(), &byte, 1, 0) == -1 && errno == EPERM);
        void* writable = mmap(nullptr, 16, PROT_READ | PROT_WRITE, MAP_SHARED, reopened.get(), 0);
        CHECK(writable == MAP_FAILED && errno == EPERM);
        const auto description = pool.description();
        void* control = mmap(nullptr, description.controlBytes, PROT_READ | PROT_WRITE,
                             MAP_SHARED, fds[1], 0);
        CHECK(control != MAP_FAILED);
        CHECK(munmap(control, description.controlBytes) == 0);
        auto imported = SharedPool::import(description, UniqueFd(dup(fds[0])),
                                            UniqueFd(dup(fds[1])), 4096);
        auto frame = pool.publish(0, 1, {11, 22}, 0, 1, 0, 0);
        CHECK(imported.acquire(frame).data[0] == 11);
        CHECK(pool.release(frame));
        frame = pool.publish(0, 2, {33, 44}, 1, 1, 0, 0);
        CHECK(imported.acquire(frame).data[0] == 33);
        CHECK(pool.release(frame));
        UniqueFd unsafe(memfd_create("unprotected-payload", MFD_CLOEXEC | MFD_ALLOW_SEALING));
        CHECK(unsafe.get() >= 0);
        CHECK(ftruncate(unsafe.get(), description.payloadBytes) == 0);
        CHECK(fcntl(unsafe.get(), F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) == 0);
        const auto unsafePath = "/proc/self/fd/" + std::to_string(unsafe.get());
        bool unsafeRejected = false;
        try {
            auto invalid = SharedPool::import(description,
                UniqueFd(open(unsafePath.c_str(), O_RDONLY | O_CLOEXEC)),
                UniqueFd(dup(fds[1])), 4096);
        } catch (const std::invalid_argument&) { unsafeRejected = true; }
        CHECK(unsafeRejected);
        Temp temp;
        Status hdmi; hdmi.source = SourceKind::Hdmi;
        auto composite = std::make_shared<StatusSource>(status);
        auto reference = std::make_shared<StatusSource>(hdmi);
        StatusService service(temp.root + "/status.sock", getuid(), getuid(), {composite, reference});
        auto client = StatusClient::connect(temp.root + "/status.sock", getuid(),
            SourceKind::Composite, 0, MediaKind::Video, Timeout{1000});
        auto first = client.getStatus();
        CHECK(first.source == SourceKind::Composite && first.port == 0);
        auto hdmiClient = StatusClient::connect(temp.root + "/status.sock", getuid(),
            SourceKind::Hdmi, 0, MediaKind::Video, Timeout{1000});
        CHECK(hdmiClient.getStatus().source == SourceKind::Hdmi);
        bool rejected = false;
        try {
            auto unknown = StatusClient::connect(temp.root + "/status.sock", getuid(),
                SourceKind::Composite, 1, MediaKind::Video, Timeout{200});
            unknown.getStatus(Timeout{200});
        } catch (const std::exception&) { rejected = true; }
        CHECK(rejected);
        auto watching = client.subscribeStatus();
        status.connected = true;
        composite->update(status);
        auto changed = client.receiveStatus(Timeout{1000});
        CHECK(changed.source == SourceKind::Composite && changed.connected &&
              changed.revision > watching.revision);
        CHECK(!hdmiClient.getStatus().connected);
        std::cout << "authenticated status and source isolation: passed\n";
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
