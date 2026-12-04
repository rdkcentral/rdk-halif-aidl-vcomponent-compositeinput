#pragma once
#include <rdk/compositeinput_ipc/playback.h>
#include <ut_kvp.h>
#include <functional>

namespace com::rdk::hal::compositeinput {
using AvPlaybackProfile = ::rdk::playback::Profile;
struct AvProfilePolicy {
    std::function<bool(std::int32_t)> portExists;
    // Optional deployment restriction beyond the tight-I420 simulation limits.
    std::function<bool(std::int32_t, const ::rdk::playback::Video&)> videoSupported;
};
// Caller serializes UT instance access. No media I/O; failure preserves output.
bool parseCompositeInputAvProfile(ut_kvp_instance_t*, const AvProfilePolicy&,
                                 AvPlaybackProfile*, std::string* error = nullptr);
}
