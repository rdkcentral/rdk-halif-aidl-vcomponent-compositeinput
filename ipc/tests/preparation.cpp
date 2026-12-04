#include <rdk/compositeinput_ipc/playback.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdlib>
#include <fcntl.h>
#include <atomic>

using namespace rdk::playback;
namespace fs = std::filesystem;
#define CHECK(x) do { if (!(x)) throw std::runtime_error("check failed line " + std::to_string(__LINE__) + ": " #x); } while (0)
struct Temp {
    std::string root;
    Temp() { char pattern[] = "/tmp/composite-preparation-XXXXXX";
        auto* p = mkdtemp(pattern); CHECK(p); root = p; }
    ~Temp() { fs::remove_all(root); }
    void file(const std::string& name, std::size_t bytes, unsigned char value = 7) {
        std::ofstream out(root + "/" + name, std::ios::binary);
        std::string block(65536, static_cast<char>(value));
        while (bytes) { auto n = std::min(bytes, block.size()); out.write(block.data(), n); bytes -= n; }
        CHECK(out.good());
    }
    void sparse(const std::string& name, std::uint64_t bytes) {
        int fd = open((root + "/" + name).c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600);
        CHECK(fd >= 0); auto rc = ftruncate(fd, bytes); close(fd); CHECK(rc == 0);
    }
};
Profile profile(const Temp& t) {
    Profile p;
    p.enabled = p.loop = true; p.mode = "raw_loop";
    Video v; v.path = t.root + "/video"; v.width = v.height = v.stride = 2;
    v.frameCount = 1; v.fpsNumerator = 50; v.fpsDenominator = 2; p.video = v;
    std::string error; CHECK(validate(&p, &error)); return p;
}
void security() {
    Temp t; t.file("video", 6);
    auto p = profile(t);
    std::shared_ptr<const Prepared> good, output;
    std::string error;
    CHECK(prepare(p, t.root, &good, &error));
    CHECK(good->video.size() == 6 && good->profile.video->fpsNumerator == 25);
    output = good;
    auto rejects = [&](Profile bad, std::string root) {
        const auto prior = output;
        CHECK(!prepare(bad, root, &output, &error)); CHECK(output == prior); CHECK(!error.empty());
    };
    auto bad = p; bad.video->path = t.root + "/../video"; rejects(bad, t.root);
    rejects(p, t.root + "suffix");
    fs::create_symlink(t.root + "/video", t.root + "/link");
    bad = p; bad.video->path = t.root + "/link"; rejects(bad, t.root);
    fs::create_directory(t.root + "/dir");
    fs::create_directory_symlink(t.root + "/dir", t.root + "/dirlink");
    bad = p; bad.video->path = t.root + "/dirlink/video"; rejects(bad, t.root);
    fs::create_directory_symlink(t.root, t.root + "-link");
    rejects(p, t.root + "-link"); fs::remove(t.root + "-link");
    CHECK(mkfifo((t.root + "/fifo").c_str(), 0600) == 0);
    bad = p; bad.video->path = t.root + "/fifo"; rejects(bad, t.root);
    bad.video->path = t.root + "/dir"; rejects(bad, t.root);
    t.file("video", 5); rejects(p, t.root);
    t.file("video", 7); rejects(p, t.root);
    t.file("video", 6, 11);
    CHECK(good->video[0] == 7);
    CHECK(prepare(p, t.root, &output, &error) && output->video[0] == 11);
    bad = p; bad.video->frameCount = UINT64_MAX; rejects(bad, t.root);
    bad = p; bad.video->width = bad.video->height = bad.video->stride = 8192; rejects(bad, t.root);
    Audio a; a.path = t.root + "/audio"; a.sampleRate = 48000; a.channels = 2; a.blockFrames = 480;
    p.audio = a;
    t.file("audio", 1920); CHECK(prepare(p, t.root, &output, &error)); CHECK(output->audioSampleFrames == 480);
    output = good;
    t.file("audio", 1919); rejects(p, t.root);
    t.file("audio", 1924); rejects(p, t.root);
    bad = p; bad.audio->sampleRate = 192000; rejects(bad, t.root);
    bad = p; bad.audio->blockFrames = 100; rejects(bad, t.root);
    bad = p; bad.audio->blockFrames = 4097; rejects(bad, t.root);
    bad = p; bad.audio->sampleFormat = "FLOAT"; rejects(bad, t.root);
    // Recheck file metadata after concurrent truncation while loading a large asset.
    auto large = profile(t); large.video->width = large.video->stride = 2048;
    large.video->height = 1024; large.video->frameCount = 40;
    CHECK(validate(&large, &error)); t.sparse("video", large.video->assetBytes);
    std::atomic<bool> stop{false}, writerFailed{false}, writerStarted{false};
    std::thread writer([&] {
        int fd = open((t.root + "/video").c_str(), O_WRONLY);
        if (fd < 0) { writerFailed = true; writerStarted = true; return; }
        while (!stop.load()) {
            if (ftruncate(fd, large.video->assetBytes - 1) != 0 ||
                ftruncate(fd, large.video->assetBytes) != 0) {
                writerFailed = true; break;
            }
            writerStarted = true;
        }
        writerStarted = true;
        close(fd);
    });
    while (!writerStarted.load()) std::this_thread::yield();
    bool accepted = prepare(large, t.root, &output, &error);
    stop = true; writer.join();
    CHECK(!writerFailed && !accepted);
}
void budgets() {
    Temp t; std::string error;
    auto p = profile(t); p.video->width = p.video->stride = 2048; p.video->height = 1024;
    p.video->frameCount = 46; CHECK(validate(&p, &error)); // 138 MiB
    t.sparse("video", p.video->assetBytes);
    std::shared_ptr<const Prepared> first, second, third;
    CHECK(prepare(p, t.root, &first, &error));
    CHECK(prepare(p, t.root, &second, &error));
    CHECK(!prepare(p, t.root, &third, &error));
    CHECK(error.find("384") != std::string::npos && !third);
    first.reset(); CHECK(prepare(p, t.root, &third, &error));
    second.reset(); third.reset();
    Audio a; a.path = t.root + "/audio"; a.sampleRate = 48000; a.channels = 2; a.blockFrames = 480;
    p.audio = a; t.sparse("audio", 24000ULL * 1920); // combined over 160 MiB
    CHECK(!prepare(p, t.root, &first, &error));
    CHECK(error.find("160") != std::string::npos);
}
void revisions() {
    Temp t; t.file("video", 6);
    auto p = profile(t);
    std::vector<std::string> reports;
    Store* pointer = nullptr;
    Store store(t.root, [&](const std::string& s) {
        pointer->snapshot(); // Reporter must be reentrant.
        reports.push_back(s);
        throw std::runtime_error("diagnostic exception must be contained");
    });
    pointer = &store;
    auto r1 = store.submit(p); store.waitIdle();
    auto active = store.snapshot(); CHECK(active && active->revision == r1);
    auto bad = p; bad.video->path = t.root + "/missing";
    auto r2 = store.submit(bad); store.waitIdle();
    CHECK(store.snapshot() == active);
    CHECK(reports.back().find("requested_revision=" + std::to_string(r2)) != std::string::npos);
    CHECK(reports.back().find("retained_revision=" + std::to_string(r1)) != std::string::npos);
    t.file("video", 6, 9);
    auto r3 = store.submit(p); store.waitIdle();
    CHECK(store.snapshot()->revision == r3 && store.snapshot()->video[0] == 9);
    CHECK(active->video[0] == 7);
    Profile disabled;
    for (int i = 0; i < 100; ++i) { store.submit(p); store.submit(disabled); }
    store.waitIdle(); bool requested = true;
    CHECK(!store.snapshot(&requested) && !requested && active->video[0] == 7);
    for (int i = 0; i < 100; ++i) store.submit(bad);
    auto last = store.submit(p); store.waitIdle();
    CHECK(store.snapshot()->revision == last);
}
void configuration() {
    const std::string prefix = "COMPOSITEINPUT_PORT_0";
    for (auto suffix : {"_VIDEO_SOCKET","_VIDEO_CONSUMER_UID","_PCM_SOCKET","_PCM_CONSUMER_UID"})
        unsetenv((prefix + suffix).c_str());
    Configuration c; std::string error;
    CHECK(compositeConfiguration(0, &c, &error) && !c.video && !c.audio);
    setenv("HDMIINPUT_PORT_0_RGBA_SOCKET", "/tmp/ignored", 1);
    CHECK(compositeConfiguration(0, &c, &error) && !c.video);
    setenv("COMPOSITEINPUT_PORT_0_VIDEO_SOCKET", "/run/compositeinput/video.sock", 1);
    CHECK(!compositeConfiguration(0, &c, &error));
    setenv("COMPOSITEINPUT_PORT_0_VIDEO_CONSUMER_UID", "1000", 1);
    CHECK(compositeConfiguration(0, &c, &error) && c.video->consumerUid == 1000);
    CHECK(c.identity.source == rdk::compositeinput_ipc::SourceKind::Composite);
    setenv("COMPOSITEINPUT_PORT_0_PCM_SOCKET", "/run/compositeinput/video.sock", 1);
    setenv("COMPOSITEINPUT_PORT_0_PCM_CONSUMER_UID", "1000", 1);
    CHECK(!compositeConfiguration(0, &c, &error));
    setenv("COMPOSITEINPUT_PORT_0_PCM_SOCKET", "/run/compositeinput/pcm.sock", 1);
    CHECK(compositeConfiguration(0, &c, &error));
    setenv("COMPOSITEINPUT_PORT_0_PCM_CONSUMER_UID", "-1", 1);
    CHECK(!compositeConfiguration(0, &c, &error));
    namespace wire = rdk::compositeinput_ipc;
    wire::Header h;
    auto decoded = wire::decode(wire::encode(h, {}));
    CHECK(decoded.header.source == wire::SourceKind::Composite);
    wire::Status status;
    CHECK(status.source == wire::SourceKind::Composite);
    h.type = wire::MessageType::StatusSnapshot;
    h.revision = 1; status.instance[0] = 1;
    wire::Packet packet; packet.header = h; packet.payload = wire::statusPayload(status);
    CHECK(wire::parseStatus(packet).source == wire::SourceKind::Composite);
    wire::StatusSource source(status);
    status.source = wire::SourceKind::Hdmi;
    bool rejected = false;
    try { source.update(status); } catch (...) { rejected = true; }
    CHECK(rejected);
}
int main(int argc, char** argv) {
    try {
        std::string which = argc > 1 ? argv[1] : "security";
        if (which == "security") security();
        else if (which == "budgets") budgets();
        else if (which == "revisions") revisions();
        else if (which == "configuration") configuration();
        else CHECK(false);
        std::cout << which << ": passed\n";
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
