/* Выбор крупного плана по реально сыгранной речи. Время — монотонные микросекунды.
 * Вызывается с одним снимком всех источников; номера положительны, 0 означает ожидание речи. */
#pragma once
#include "../../../src/stream/stream_playback_audio.h"
#include <vector>

struct StreamSpeakerCandidate {
    int number;
    stream_speech_activity speech;
};

inline int streamChooseSpeaker(const std::vector<StreamSpeakerCandidate>& sources, int current, uint64_t now, uint64_t previousPoll) {
    const StreamSpeakerCandidate *held = nullptr, *best = nullptr;
    for (const auto& s : sources) {
        if (s.number == current) held = &s;
        // Учитываем реплику, которая целиком уместилась между двумя проходами GUI.
        if (!s.speech.active && (!previousPoll || s.speech.last_us <= previousPoll)) continue;
        if (!best || s.speech.active > best->speech.active ||
            (s.speech.active == best->speech.active && (s.speech.duration_us > best->speech.duration_us ||
             (s.speech.duration_us == best->speech.duration_us && s.number < best->number)))) best = &s;
    }
    if (held && held->speech.last_us) {
        const uint64_t age = now >= held->speech.last_us ? now - held->speech.last_us : 0;
        if (held->speech.active || age < (best ? 2000000u : 15000000u)) return current;
    }
    return best ? best->number : 0;
}
