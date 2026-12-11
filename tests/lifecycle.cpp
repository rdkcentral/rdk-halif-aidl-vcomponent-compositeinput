#include "aidl/vcomponent_CompositeInputPort.h"
#include "../ipc/tests/producer_fixture.h"
#include <com/rdk/hal/compositeinput/BnCompositeInputControllerListener.h>
#include <com/rdk/hal/compositeinput/BnCompositeInputEventListener.h>
#include <functional>

namespace com::rdk::hal::compositeinput {
struct CompositeInputPortTestAccess {
    static void idle(CompositeInputPort& p) { p.m_preparation.waitIdle(); }
    static std::uint64_t epoch(CompositeInputPort& p) {
        std::lock_guard<std::mutex> lock(p.m_mutex); return p.m_sessionEpoch;
    }
    static void death(CompositeInputPort& p, std::uint64_t epoch) {
        p.cleanupAfterControllerDeath(epoch);
    }
    static bool eligible(CompositeInputPort& p) {
        std::lock_guard<std::mutex> lock(p.m_mutex); return p.m_mediaEligible;
    }
    static std::uint64_t activeRevision(CompositeInputPort& p) {
        std::lock_guard<std::mutex> lock(p.m_mutex);
        return p.m_playback ? p.m_playback->prepared().revision : 0;
    }
};
}
using namespace com::rdk::hal::compositeinput;
using namespace fixture;
using Access = CompositeInputPortTestAccess;
using BinderStatus = android::binder::Status;

struct Listener final : BnCompositeInputControllerListener {
    int connections = 0, signals = 0, modes = 0;
    std::function<void()> onSignal;
    BinderStatus onConnectionChanged(bool) override { ++connections; return BinderStatus::ok(); }
    BinderStatus onSignalStatusChanged(SignalStatus) override {
        ++signals; if (onSignal) onSignal(); return BinderStatus::ok();
    }
    BinderStatus onVideoModeChanged(const VideoResolution&) override { ++modes; return BinderStatus::ok(); }
};
struct Events final : BnCompositeInputEventListener {
    std::vector<State> states;
    std::function<void(State)> callback;
    BinderStatus onStateChanged(State, State next) override {
        states.push_back(next); if (callback) callback(next); return BinderStatus::ok();
    }
    BinderStatus onPropertyChanged(PortProperty, const com::rdk::hal::PropertyValue&) override {
        return BinderStatus::ok();
    }
};
struct PortFixture {
    android::sp<CompositeInputPort> p;
    android::sp<Listener> listener = new Listener;
    android::sp<Events> events = new Events;
    android::sp<ICompositeInputController> controller;
    explicit PortFixture(int id) : p(new CompositeInputPort(id)) {
        CHECK(p->registerEventListener(events).isOk());
        CHECK(p->open(listener, &controller).isOk());
        CHECK(listener->connections == 1 && listener->signals == 0);
    }
    State state() { State s; CHECK(p->getState(&s).isOk()); return s; }
    void close() {
        bool closed = false; CHECK(p->close(controller, &closed).isOk() && closed);
    }
};
void environment(const Temp& t, int port) {
    const auto prefix = "COMPOSITEINPUT_PORT_" + std::to_string(port);
    setenv("COMPOSITEINPUT_AV_ASSET_ROOT", t.root.c_str(), 1);
    setenv((prefix + "_VIDEO_SOCKET").c_str(), (t.root + "/video.sock").c_str(), 1);
    setenv((prefix + "_VIDEO_CONSUMER_UID").c_str(), std::to_string(getuid()).c_str(), 1);
    setenv((prefix + "_PCM_SOCKET").c_str(), (t.root + "/audio.sock").c_str(), 1);
    setenv((prefix + "_PCM_CONSUMER_UID").c_str(), std::to_string(getuid()).c_str(), 1);
}
void ut(CompositeInputPort& p, const std::string& command, const std::string& params = "") {
    std::string text = "compositeinput: {command: " + command + ", params: {port: " +
        std::to_string(p.id()) + (params.empty() ? "" : ", " + params) + "}}";
    auto* kvp = ut_kvp_createInstance(); CHECK(kvp);
    CHECK(ut_kvp_openMemory(kvp, text.data(), text.size()) == UT_KVP_STATUS_SUCCESS);
    p.handleUTControlPlaneMessage(kvp); ut_kvp_destroyInstance(kvp);
}
void mode(CompositeInputPort& p, int width = 2, bool interlaced = false, float rate = 25) {
    ut(p, "video_mode", "pixelWidth: " + std::to_string(width) +
        ", pixelHeight: 2, interlaced: " + (interlaced ? "true" : "false") +
        ", frameRateInHz: " + std::to_string(rate));
}
void accounting() {
    Temp t; environment(t, 10); CompositeInputPort::setMaxConcurrentStartedPorts(1);
    PortFixture a(10), b(11);
    auto bad = profile(t, 10, false); bad.video->path = t.root + "/missing";
    a.p->preparePlayback(bad); Access::idle(*a.p);
    CHECK(!a.controller->start().isOk() && a.state() == State::READY);
    CHECK(a.listener->signals == 1);
    CHECK((a.events->states == std::vector<State>{
        State::OPENING, State::READY, State::STARTING, State::READY}));
    CHECK(b.controller->start().isOk());
    CHECK(!a.controller->start().isOk()); CHECK(b.controller->stop().isOk());
    auto good = profile(t, 10);
    a.p->preparePlayback(good); Access::idle(*a.p);
    {
        Server occupied(t.root + "/audio.sock");
        CHECK(!a.controller->start().isOk() && a.state() == State::READY);
        CHECK(!std::filesystem::exists(t.root + "/video.sock"));
        CHECK(b.controller->start().isOk()); CHECK(b.controller->stop().isOk());
    }
    CHECK(a.controller->start().isOk());
    CHECK(!b.controller->start().isOk());
    auto stop = std::async(std::launch::async, [&] { return a.controller->stop().isOk(); });
    CHECK(stop.wait_for(1500ms) == std::future_status::ready && stop.get());
    CHECK(b.controller->start().isOk()); CHECK(b.controller->stop().isOk());
    a.close(); b.close();
}
void gating() {
    Temp t; environment(t, 12); PortFixture p(12);
    PortStatus readyStatus;
    CHECK(p.state() == State::READY);
    CHECK(p.p->getStatus(&readyStatus).isOk() && !readyStatus.connected);
    ut(*p.p, "connection_status", "connected: true");
    ut(*p.p, "signal_status", "signalStatus: STABLE");
    mode(*p.p);
    // PlaneControl checks connection after open(), before it calls start().
    CHECK(p.p->getStatus(&readyStatus).isOk() && readyStatus.connected);
    CHECK(!readyStatus.active && readyStatus.signalStatus == SignalStatus::NO_SIGNAL);
    CHECK(!readyStatus.detectedResolution);
    ut(*p.p, "connection_status", "connected: false");
    CHECK(p.p->getStatus(&readyStatus).isOk() && !readyStatus.connected);
    ut(*p.p, "signal_status", "signalStatus: NO_SIGNAL");
    auto profile1 = profile(t, 12, false);
    const auto revision1 = p.p->preparePlayback(profile1); Access::idle(*p.p);
    CHECK(p.controller->start().isOk() && !Access::eligible(*p.p));
    auto video = consumer(t.root + "/video.sock", 12);
    CHECK(video->receive().type == MediaEventType::Waiting);
    ut(*p.p, "connection_status", "connected: true");
    ut(*p.p, "signal_status", "signalStatus: STABLE");
    CHECK(!Access::eligible(*p.p)); // Stable is not a substitute for a detected mode.
    mode(*p.p, 4); CHECK(!Access::eligible(*p.p));
    mode(*p.p, 2, true); CHECK(!Access::eligible(*p.p));
    mode(*p.p, 2, false, 30); CHECK(!Access::eligible(*p.p));
    mode(*p.p); CHECK(Access::eligible(*p.p)); sample(*video);
    const auto signals = p.listener->signals;
    ut(*p.p, "clear_video_mode"); CHECK(!Access::eligible(*p.p));
    CHECK(p.listener->signals == signals);
    PortStatus status; CHECK(p.p->getStatus(&status).isOk());
    CHECK(status.signalStatus == SignalStatus::STABLE && !status.detectedResolution);
    mode(*p.p); retired(*video); video.reset();
    video = consumer(t.root + "/video.sock", 12); sample(*video);
    // Disconnect does not synthesize a signal; reconnect alone cannot restore mode.
    ut(*p.p, "connection_status", "connected: false");
    CHECK(!Access::eligible(*p.p) && p.listener->signals == signals);
    ut(*p.p, "connection_status", "connected: true"); CHECK(!Access::eligible(*p.p));
    mode(*p.p); retired(*video); video.reset();
    video = consumer(t.root + "/video.sock", 12); sample(*video);
    ut(*p.p, "signal_status", "signalStatus: UNSTABLE"); CHECK(!Access::eligible(*p.p));
    ut(*p.p, "signal_status", "signalStatus: STABLE"); CHECK(!Access::eligible(*p.p));
    mode(*p.p); retired(*video); video.reset();
    video = consumer(t.root + "/video.sock", 12); sample(*video);
    // Replacements and disable affect only the next Binder start.
    auto profile2 = profile1; profile2.video->fpsNumerator = 50;
    auto revision2 = p.p->preparePlayback(profile2); Access::idle(*p.p);
    CHECK(revision2 > revision1 && Access::activeRevision(*p.p) == revision1);
    CHECK(Access::eligible(*p.p));
    Profile disable; disable.identity.port = 12;
    p.p->preparePlayback(disable); Access::idle(*p.p);
    CHECK(Access::activeRevision(*p.p) == revision1 && Access::eligible(*p.p));
    auto stopping = std::async(std::launch::async, [&] { return p.controller->stop().isOk(); });
    retired(*video); CHECK(stopping.get());
    CHECK(p.state() == State::READY);
    CHECK(p.p->getStatus(&readyStatus).isOk() && readyStatus.connected);
    CHECK(!readyStatus.active);
    CHECK(p.controller->start().isOk()); // Disabled => original control-only behavior.
    CHECK(!std::filesystem::exists(t.root + "/video.sock"));
    CHECK(p.controller->stop().isOk()); p.close();
}
void death() {
    Temp t; environment(t, 13); CompositeInputPort::setMaxConcurrentStartedPorts(1);
    PortFixture p(13), other(14);
    p.p->preparePlayback(profile(t, 13, false)); Access::idle(*p.p);
    const auto oldEpoch = Access::epoch(*p.p);
    p.listener->onSignal = [&] {
        State s; CHECK(p.p->getState(&s).isOk() && s == State::STARTING);
        CHECK(!p.controller->stop().isOk()); // Re-entry must reject, not deadlock.
        Access::death(*p.p, oldEpoch);
    };
    CHECK(p.controller->start().isOk()); CHECK(p.state() == State::CLOSED);
    CHECK(!std::filesystem::exists(t.root + "/video.sock"));
    CHECK((p.events->states == std::vector<State>{State::OPENING, State::READY,
        State::STARTING, State::STARTED, State::STOPPING, State::READY,
        State::CLOSING, State::CLOSED}));
    CHECK(other.controller->start().isOk()); CHECK(other.controller->stop().isOk());
    p.listener->onSignal = {};
    CHECK(p.p->open(p.listener, &p.controller).isOk());
    Access::death(*p.p, oldEpoch); CHECK(p.state() == State::READY);
    CHECK(p.controller->start().isOk());
    // A death during STOPPING is deferred until READY callbacks have completed.
    p.events->callback = [&](State next) {
        if (next == State::STOPPING) Access::death(*p.p, Access::epoch(*p.p));
    };
    CHECK(p.controller->stop().isOk() && p.state() == State::CLOSED);
    CHECK(other.controller->start().isOk()); CHECK(other.controller->stop().isOk());
    other.close();
    // Destruction of a STARTED port also releases its slot.
    {
        PortFixture temporary(15); CHECK(temporary.controller->start().isOk());
    }
    PortFixture last(16); CHECK(last.controller->start().isOk());
    CHECK(last.controller->stop().isOk()); last.close();
}
int main(int argc, char** argv) {
    try {
        CHECK(argc == 2); const std::string suite = argv[1];
        if (suite == "accounting") accounting();
        else if (suite == "gating") gating();
        else if (suite == "death") death();
        else CHECK(false);
        std::cout << "Composite lifecycle " << suite << ": passed\n";
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
