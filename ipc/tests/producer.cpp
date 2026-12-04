#include "producer_fixture.h"
#include <sys/stat.h>

using namespace fixture;

void timing() {
    Temp t; auto retained = prepared(t); auto c = config(t);
    ProducerRun run(retained, c);
    auto video = consumer(c.video->socket, 0);
    CHECK(video->receive().type == MediaEventType::Waiting);
    run.setEligible(true);
    auto audio = consumer(c.audio->socket, 0, MediaKind::Audio);
    auto v = sample(*video), a = sample(*audio);
    CHECK(v.frame.flags == 1 && a.frame.flags == 1);
    CHECK(v.bytes.size() == 6 && a.bytes.size() == 960 && a.frame.sampleCount == 480);
    // Video=40 ms, PCM=10 ms, and one absolute origin, not thread start times.
    CHECK((v.frame.ptsNs > a.frame.ptsNs ? v.frame.ptsNs - a.frame.ptsNs
                                      : a.frame.ptsNs - v.frame.ptsNs) % 10000000 == 0);
    CHECK(v.frame.generation == a.frame.generation);
    auto previous = v;
    for (int i = 0; i < 5; ++i) {
        auto next = sample(*video);
        auto units = (next.frame.ptsNs - previous.frame.ptsNs) / 40000000;
        CHECK(units > 0 && next.frame.durationNs == 40000000);
        CHECK(next.bytes[0] == ((previous.bytes[0] / 11 - 1 + units) % 3 + 1) * 11);
        previous = next;
    }
    // PCM continues to follow the same timeline even after credit starvation.
    auto previousAudio = a;
    for (int i = 0; i < 8; ++i) {
        auto next = sample(*audio);
        auto units = (next.frame.ptsNs - previousAudio.frame.ptsNs) / 10000000;
        CHECK(units > 0 && next.frame.durationNs == 10000000);
        CHECK(next.bytes[0] == (((previousAudio.bytes[0] == 55) + units) % 2 ? 55 : 44));
        previousAudio = next;
    }
    stop(run, video.get(), audio.get());
    CHECK(!std::filesystem::exists(c.video->socket) && !std::filesystem::exists(c.audio->socket));
    run.stop();
}

void recovery() {
    Temp t; auto c = config(t, 1);
    ProducerRun run(prepared(t, 1), c); run.setEligible(true);
    auto video = consumer(c.video->socket, 1);
    auto audio = consumer(c.audio->socket, 1, MediaKind::Audio);
    auto oldVideo = sample(*video), oldAudio = sample(*audio);
    // No sleeps between loss/recovery: workers must not miss the invalidation.
    run.setEligible(false); run.setEligible(true);
    retired(*video); retired(*audio); video.reset(); audio.reset();
    video = consumer(c.video->socket, 1);
    audio = consumer(c.audio->socket, 1, MediaKind::Audio);
    auto newVideo = sample(*video), newAudio = sample(*audio);
    CHECK(newVideo.frame.generation > oldVideo.frame.generation);
    CHECK(newAudio.frame.generation == newVideo.frame.generation);
    CHECK(newAudio.frame.generation > oldAudio.frame.generation);
    CHECK(newVideo.frame.flags == 1 && newAudio.frame.flags == 1);
    CHECK(newVideo.frame.ptsNs > oldVideo.frame.ptsNs);
    stop(run, video.get(), audio.get());
}

void backpressure() {
    Temp t; auto c = config(t, 2);
    ProducerRun run(prepared(t, 2, false, 30000, 1001), c); run.setEligible(true);
    auto video = consumer(c.video->socket, 2);
    auto first = sample(*video), previous = first;
    for (int i = 0; i < 6; ++i) {
        auto next = sample(*video);
        CHECK(next.frame.ptsNs > previous.frame.ptsNs);
        CHECK(next.frame.durationNs == 33366666 || next.frame.durationNs == 33366667);
        // Exact rational cadence, bounded to integer-nanosecond rounding.
        auto delta = next.frame.ptsNs - first.frame.ptsNs;
        auto n = (delta * 3 + 50050000) / 100100000;
        auto expected = n * 100100000 / 3;
        CHECK(delta >= expected ? delta - expected <= 1 : expected - delta <= 1);
        previous = next;
    }
    std::vector<MediaFrame> held;
    while (held.size() < 3) {
        auto e = video->receive();
        if (e.type == MediaEventType::Frame) held.push_back(std::move(*e.frame));
    }
    // Keep pumping to preserve the peer lease while intentionally withholding credits.
    const auto until = Clock::now() + 220ms;
    while (Clock::now() < until) {
        auto event = video->poll(Timeout{10});
        CHECK(!event || event->type != MediaEventType::Frame);
    }
    auto oldPts = held.back().metadata().ptsNs;
    for (auto& frame : held) video->release(frame);
    held.clear();
    auto resumed = sample(*video);
    CHECK(resumed.frame.ptsNs > oldPts + 100000000 && resumed.frame.flags == 1);
    stop(run, video.get());
}

void isolation() {
    Temp t; auto c = config(t, 3);
    {
        ProducerRun run(prepared(t, 3, false), c);
        bool rejected = false;
        try { consumer(c.video->socket, 3, MediaKind::Video, SourceKind::Hdmi); }
        catch (const std::exception&) { rejected = true; }
        CHECK(rejected);
        run.setEligible(true);
        auto video = consumer(c.video->socket, 3); sample(*video); stop(run, video.get());
    }
    // A partial pair failure removes only its own newly created listener.
    Server occupied(c.audio->socket);
    bool rejected = false;
    try { ProducerRun run(prepared(t, 3), c); }
    catch (const std::exception&) { rejected = true; }
    CHECK(rejected && !std::filesystem::exists(c.video->socket));
    CHECK(std::filesystem::exists(c.audio->socket));
    // No consumer must not prevent start, and idle stop is bounded.
    ProducerRun run(prepared(t, 3, false), c);
    stop(run);
}

void quarantine() {
    Temp t; auto c = config(t, 4); auto p = prepared(t, 4, false);
    {
        ProducerRun run(p, c); run.setEligible(true);
        auto video = consumer(c.video->socket, 4);
        auto first = sample(*video);
        // Consumer deliberately does not pump or acknowledge the stop flush.
        auto begin = Clock::now(); run.stop();
        CHECK(Clock::now() - begin < 1500ms);
        CHECK(first.bytes.size() == 6);
    }
    {
        ProducerRun run(p, c); run.setEligible(true);
        bool rejected = false;
        try { auto video = consumer(c.video->socket, 4); sample(*video); }
        catch (const std::exception&) { rejected = true; }
        CHECK(rejected); run.stop();
    }
}

int main(int argc, char** argv) {
    try {
        CHECK(argc == 2); const std::string suite = argv[1];
        if (suite == "timing") timing();
        else if (suite == "recovery") recovery();
        else if (suite == "backpressure") backpressure();
        else if (suite == "isolation") isolation();
        else if (suite == "quarantine") quarantine();
        else CHECK(false);
        std::cout << "Composite producer " << suite << ": passed\n";
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
