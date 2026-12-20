#pragma once
#include "voice_dsp/mumble_echo.h"

namespace aec_test {
using voice_dsp::MumbleFrame;
using voice_dsp::MumbleMicFrame;
using voice_dsp::MumbleResynchronizer;
enum class AecProfile { legacy, mumbleMixed, mumbleStereo, webrtc, localvqe };

inline const char* profileName(AecProfile profile) {
    switch (profile) {
        case AecProfile::legacy: return "legacy";
        case AecProfile::mumbleMixed: return "mumble-mixed";
        case AecProfile::mumbleStereo: return "mumble-stereo";
        case AecProfile::webrtc: return "webrtc";
        case AecProfile::localvqe: return "localvqe";
    }
    return "unknown";
}

class MumbleEcho : public voice_dsp::MumbleEcho {
public:
    explicit MumbleEcho(AecProfile profile, bool agc = true) : voice_dsp::MumbleEcho(profile == AecProfile::mumbleStereo ? 2 : 1, agc) {}
};

} // namespace aec_test
