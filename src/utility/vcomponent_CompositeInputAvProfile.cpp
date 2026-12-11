#include "utility/vcomponent_CompositeInputAvProfile.h"
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <stdexcept>
#include <string>

// Parses the "stream_playback" control command using only the public ut_kvp
// API (path lookups). Values are read as raw scalar text and validated here, so
// numbers must be plain decimals and booleans must be literal true/false.
// ut_kvp cannot enumerate mapping keys, so unrecognised fields are ignored;
// fields that are forbidden in a given state (disabled profile/audio) are
// rejected explicitly.
namespace com::rdk::hal::compositeinput {
namespace {
constexpr std::size_t kMaxCommandBytes = 65536;
constexpr std::size_t kMaxScalarBytes = 4095;

void require(bool ok, const std::string& why) { if (!ok) throw std::runtime_error(why); }

class Fields {
public:
    Fields(ut_kvp_instance_t* instance, std::string prefix)
        : m_instance(instance), m_prefix(std::move(prefix)) {}

    std::string path(const char* key) const { return m_prefix + "." + key; }
    bool has(const char* key) const { return ut_kvp_fieldPresent(m_instance, path(key).c_str()); }

    std::string text(const char* key) const {
        const auto full = path(key);
        require(ut_kvp_fieldPresent(m_instance, full.c_str()), std::string(key) + ": required field missing");
        // strncpy-based copy: a value of kMaxScalarBytes + 1 or more fills the buffer completely.
        char buffer[kMaxScalarBytes + 2] = {};
        const auto status = ut_kvp_getStringField(m_instance, full.c_str(), buffer, kMaxScalarBytes + 1);
        require(status == UT_KVP_STATUS_SUCCESS, std::string(key) + ": scalar required");
        std::string s(buffer);
        require(!s.empty() && s.size() <= kMaxScalarBytes, std::string(key) + ": empty/oversized scalar");
        for (unsigned char c : s) require(c >= 32 && c != 127, std::string(key) + ": control character forbidden");
        return s;
    }

    bool boolean(const char* key) const {
        auto s = text(key);
        require(s == "true" || s == "false", std::string(key) + ": expected true/false");
        return s == "true";
    }

    std::uint64_t number(const char* key, std::uint64_t maximum = UINT32_MAX) const {
        auto s = text(key);
        require(s.size() == 1 || s.front() != '0', std::string(key) + ": leading zero");
        std::uint64_t value = 0;
        for (unsigned char c : s) {
            require(c >= '0' && c <= '9' && std::uint64_t(c - '0') <= maximum &&
                    value <= (maximum - (c - '0')) / 10, std::string(key) + ": invalid/out-of-range decimal");
            value = value * 10 + c - '0';
        }
        return value;
    }

    void forbid(std::initializer_list<const char*> keys, const char* why) const {
        for (auto* key : keys) require(!has(key), std::string(why) + " (" + key + ")");
    }

private:
    ut_kvp_instance_t* m_instance;
    std::string m_prefix;
};
}

bool parseCompositeInputAvProfile(ut_kvp_instance_t* instance, const AvProfilePolicy& policy,
                                  AvPlaybackProfile* output, std::string* error) {
    try {
        require(instance && output, "profile: null instance/output");
        {
            std::unique_ptr<char, decltype(&std::free)> data(ut_kvp_getData(instance), &std::free);
            require(data != nullptr, "profile: serialization failed");
            auto size = strnlen(data.get(), kMaxCommandBytes + 1);
            require(size && size <= kMaxCommandBytes, "profile: serialized command exceeds 64 KiB");
        }
        Fields command(instance, "compositeinput");
        require(command.text("command") == "stream_playback", "command: expected stream_playback");
        Fields params(instance, "compositeinput.params");
        AvPlaybackProfile p;
        p.identity = {::rdk::compositeinput_ipc::SourceKind::Composite,
                      static_cast<std::int32_t>(params.number("port", INT32_MAX))};
        p.schemaVersion = params.number("schemaVersion");
        p.enabled = params.boolean("enabled");
        require(policy.portExists && policy.portExists(p.identity.port), "port: not configured");
        if (!p.enabled) {
            params.forbid({"mode", "loop", "video", "audio"}, "disabled: only schemaVersion/port/enabled allowed");
        } else {
            p.mode = params.text("mode"); p.loop = params.boolean("loop");
            Fields video(instance, "compositeinput.params.video");
            ::rdk::playback::Video v;
            v.path = video.text("path"); v.pixelFormat = video.text("pixelFormat");
            v.width = video.number("width"); v.height = video.number("height"); v.stride = video.number("stride");
            v.frameCount = video.number("frameCount", UINT64_MAX);
            v.fpsNumerator = video.number("fpsNumerator"); v.fpsDenominator = video.number("fpsDenominator");
            p.video = std::move(v);
            if (params.has("audio")) {
                Fields audio(instance, "compositeinput.params.audio");
                if (!audio.boolean("enabled")) {
                    audio.forbid({"path", "sampleFormat", "sampleRate", "channels", "blockFrames"},
                                 "audio: disabled fields forbidden");
                } else {
                    ::rdk::playback::Audio a;
                    a.path = audio.text("path"); a.sampleFormat = audio.text("sampleFormat");
                    a.sampleRate = audio.number("sampleRate"); a.channels = audio.number("channels");
                    a.blockFrames = audio.number("blockFrames"); p.audio = std::move(a);
                }
            }
        }
        std::string why;
        require(::rdk::playback::validate(&p, &why), why);
        if (p.enabled && policy.videoSupported)
            require(policy.videoSupported(p.identity.port, *p.video), "video: rejected by Composite mode policy");
        *output = std::move(p);
        if (error) error->clear();
        return true;
    } catch (const std::exception& e) {
        if (error) *error = std::string(e.what()).substr(0, 256);
    } catch (...) {
        if (error) *error = "profile: resource or policy failure";
    }
    return false;
}
}
