/* Между VST3 processor/controller передаются только целые значения и IPv4; файл не зависит от VSTGUI. */
#pragma once

#include "engine.h"

namespace VSTGUI { class CView; }

namespace rtla {

struct UiEndpoint {
    uint32_t ip{}, port{};
    Endpoint unpack() const {
        return {{uint8_t(ip >> 24), uint8_t(ip >> 16), uint8_t(ip >> 8), uint8_t(ip)}, uint16_t(port)};
    }
    static UiEndpoint pack(Endpoint ep) {
        return {uint32_t(ep.ip[0]) << 24 | uint32_t(ep.ip[1]) << 16 | uint32_t(ep.ip[2]) << 8 | ep.ip[3], ep.port};
    }
};

struct UiSource {
    UiEndpoint peer;
    uint32_t average{}, low{}, high{}, jitter{}; // Микросекунды.
    uint32_t underruns{}, recovered{}, lost{}, state{}; // 0 = buffering, 1 = playing, 2 = starved.
    uint32_t level{}; // 0–1000 по шкале от meterFloorDbfs до 0 dBFS.
    uint32_t session{};
    Name name{};
};

struct UiListener { UiEndpoint address; Name name{}; };

struct UiSnapshot {
    UiEndpoint listen;
    uint32_t listenState{}, listenError{}, discoveryError{}, block{}, rate{}, channels{}, packet{}, live{}, maxBelowBlock{};
    uint32_t counterReset{};
    std::array<UiSource, maxSources> source{};
    std::array<UiListener, maxListeners> found{};
};
static_assert(sizeof(UiSnapshot) == 12 * sizeof(uint32_t) +
    (12 * sizeof(uint32_t) + maxNameBytes) * maxSources + (2 * sizeof(uint32_t) + maxNameBytes) * maxListeners);

class EditorModel {
public:
    virtual Config editorConfig() const = 0;
    virtual UiSnapshot editorSnapshot() const = 0;
    virtual std::string editorError() const = 0;
    virtual void submit(const Config& cfg) = 0;
    virtual void pollEditor() = 0;
    virtual void clearCounters() = 0;

protected:
    ~EditorModel() = default;
};

constexpr int editorWidth = 570, editorHeight = 450;
VSTGUI::CView* makePanel(EditorModel& model);

} // namespace rtla
