#pragma once

#include <rdk/compositeinput_ipc/playback.h>

namespace rdk::playback {

// One immutable started profile, two independently authenticated listeners and
// one shared steady-clock epoch. Construction/stop/destruction must take place
// outside the Binder state lock. No HDMI service or endpoint dependencies.
class ProducerRun final {
public:
    ProducerRun(std::shared_ptr<const Prepared> prepared, Configuration configuration);
    ~ProducerRun();
    ProducerRun(const ProducerRun&) = delete;
    ProducerRun& operator=(const ProducerRun&) = delete;

    // No socket I/O, callbacks or joins. Every edge invalidates the preceding
    // generation, including loss/recovery between worker iterations.
    void setEligible(bool eligible) noexcept;
    // Signal both workers before joining either. Idempotent; serialize callers.
    void stop() noexcept;
    const Prepared& prepared() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace rdk::playback
