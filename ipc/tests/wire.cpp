#include <rdk/compositeinput_ipc/ipc.h>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <stdexcept>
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
