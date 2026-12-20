#include "editor.h"

#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "public.sdk/source/main/pluginfactory.h"
#include "public.sdk/source/vst/vstaudioeffect.h"
#include "vstgui/plugin-bindings/vst3editor.h"
#include "vstgui/uidescription/uicontentprovider.h"
#include "vstgui/uidescription/uidescription.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace rtla {
using namespace Steinberg;
using namespace Steinberg::Vst;

static const FUID processorId(0x7B5987F1, 0xFFA4490D, 0xA6BA9E55, 0xBB896DDC);
static const FUID controllerId(0x850FCCE3, 0x56E64A24, 0x9A6B0D66, 0x67F049CE);
static constexpr ParamID bypassId = 0;
static constexpr char configId[] = "rtla.config", errorId[] = "rtla.error", pollId[] = "rtla.poll", statusId[] = "rtla.status";
static constexpr char clearCountersId[] = "rtla.clear-counters";
static constexpr unsigned stateBytes = configBytes + 1;

static bool readState(IBStream* stream, Config& cfg, bool& bypass) {
    std::array<uint8_t, stateBytes> bytes{};
    int32 got = 0;
    if (!stream || stream->read(bytes.data(), 4, &got) != kResultOk || got != 4) {
        log("WARN", "invalid VST3 state header bytes=%d", got); return false;
    }
    const unsigned size = !std::memcmp(bytes.data(), "RTL1", 4) ? legacyConfigBytes : configBytes;
    const int32 remaining = int32(size + 1 - 4);
    if (stream->read(bytes.data() + 4, remaining, &got) != kResultOk || got != remaining ||
        bytes[size] > 1 || !loadConfig(bytes.data(), size, cfg)) {
        log("WARN", "invalid VST3 state body bytes=%d expected=%d", got, remaining); return false;
    }
    bypass = bytes[size] != 0;
    return true;
}

static tresult sendBinary(const ComponentBase& from, const char* id, const void* data, uint32 size) {
    auto message = owned(from.allocateMessage());
    if (!message || !message->getAttributes()) return kResultFalse;
    message->setMessageID(id);
    if (message->getAttributes()->setBinary("data", data, size) != kResultOk) return kResultFalse;
    return from.sendMessage(message);
}

static bool getBinary(IMessage* message, const void*& data, uint32& size) {
    const auto attrs = message->getAttributes();
    return attrs && attrs->getBinary("data", data, size) == kResultOk;
}

static UiSnapshot makeSnapshot(const AudioStatus& audio, const Discovered& discovery) {
    UiSnapshot data;
    data.listen = UiEndpoint::pack(audio.listen);
    data.listenState = uint32_t(audio.listenState); data.listenError = uint32_t(audio.listenError);
    data.discoveryError = uint32_t(discovery.error);
    data.block = audio.hostBlock; data.rate = audio.rate; data.channels = audio.channels; data.packet = audio.packetFrames;
    data.live = audio.live; data.maxBelowBlock = audio.maxBelowBlock;
    data.counterReset = audio.counterReset;
    const auto us = [](double ms) { return uint32_t(std::clamp(ms * 1000., 0., double(UINT32_MAX))); };
    for (unsigned i = 0; i < data.source.size(); ++i) {
        const auto& s = audio.sources[i];
        data.source[i] = {UiEndpoint::pack(s.peer), us(s.averageMs), us(s.minimumMs), us(s.maximumMs), us(s.jitterMs),
            s.underruns, s.recovered, s.lost, s.underrunning ? 2u : s.playing ? 1u : 0u,
            uint32_t(std::lround(1000. * (1. - s.peakDbfs / meterFloorDbfs))), s.session, s.name};
    }
    for (unsigned i = 0; i < data.found.size(); ++i)
        data.found[i] = {UiEndpoint::pack(discovery.listeners[i].endpoint), discovery.listeners[i].name};
    return data;
}

class Processor final : public AudioEffect {
public:
    Processor() { setControllerClass(controllerId); }
    static FUnknown* make(void*) { return static_cast<IAudioProcessor*>(new Processor); }

    tresult PLUGIN_API initialize(FUnknown* context) override {
        const auto result = AudioEffect::initialize(context);
        if (result != kResultOk) return result;
        addAudioInput(STR16("Input"), SpeakerArr::kStereo);
        addAudioOutput(STR16("Output"), SpeakerArr::kStereo);
        return kResultOk;
    }

    tresult PLUGIN_API setBusArrangements(SpeakerArrangement* in, int32 nIn, SpeakerArrangement* out, int32 nOut) override {
        if (nIn != 1 || nOut != 1 || !in || !out || in[0] != out[0]) return kResultFalse;
        const int ch = SpeakerArr::getChannelCount(in[0]);
        if (ch < 1 || ch > int(maxChannels)) return kResultFalse;
        return AudioEffect::setBusArrangements(in, nIn, out, nOut);
    }

    tresult PLUGIN_API canProcessSampleSize(int32 size) override { return size == kSample32 ? kResultTrue : kResultFalse; }
    uint32 PLUGIN_API getTailSamples() override { return kInfiniteTail; } // RX может играть при пустом входе.

    tresult PLUGIN_API setActive(TBool on) override {
        if (!on) { engine.stop(); return AudioEffect::setActive(on); }
        SpeakerArrangement layout{};
        if (getBusArrangement(kOutput, 0, layout) != kResultOk || !std::isfinite(processSetup.sampleRate) ||
            processSetup.sampleRate < 1 || processSetup.sampleRate > 10000000 || processSetup.maxSamplesPerBlock < 0) {
            log("ERROR", "invalid VST3 activation sr=%.2f block=%d", processSetup.sampleRate, processSetup.maxSamplesPerBlock);
            return kResultFalse;
        }
        channels = unsigned(SpeakerArr::getChannelCount(layout));
        if (!engine.start(unsigned(std::lround(processSetup.sampleRate)), channels, unsigned(processSetup.maxSamplesPerBlock))) return kResultFalse;
        auto result = AudioEffect::setActive(on);
        if (result != kResultOk) engine.stop();
        return result;
    }

    tresult PLUGIN_API setProcessing(TBool on) override { engine.setProcessing(on != 0); return kResultOk; }

    tresult PLUGIN_API process(ProcessData& data) override {
        if (auto* change = data.inputParameterChanges) for (int32 i = 0; i < change->getParameterCount(); ++i) {
            auto* queue = change->getParameterData(i);
            if (!queue || queue->getParameterId() != bypassId || !queue->getPointCount()) continue;
            int32 offset; ParamValue value;
            if (queue->getPoint(queue->getPointCount() - 1, offset, value) == kResultTrue) bypass.store(value >= 0.5, std::memory_order_relaxed);
        }
        if (data.numSamples <= 0 || data.numOutputs != 1 || !data.outputs || unsigned(data.outputs[0].numChannels) != channels) return kResultOk;
        if (data.symbolicSampleSize != kSample32) return kResultFalse;
        auto& out = data.outputs[0];
        const auto* in = data.numInputs == 1 && data.inputs && unsigned(data.inputs[0].numChannels) == channels ? data.inputs : nullptr;
        out.silenceFlags = engine.process(in ? in->channelBuffers32 : nullptr, in ? in->silenceFlags : ~uint64_t(0), out.channelBuffers32,
            unsigned(data.numSamples), data.processMode == kRealtime, bypass.load(std::memory_order_relaxed));
        return kResultOk;
    }

    tresult PLUGIN_API setState(IBStream* stream) override {
        Config cfg; bool value;
        if (!readState(stream, cfg, value) || !engine.setConfig(cfg, false).empty()) return kResultFalse;
        bypass.store(value, std::memory_order_relaxed);
        return kResultOk;
    }

    tresult PLUGIN_API getState(IBStream* stream) override {
        if (!stream) { log("WARN", "cannot write VST3 state: no stream"); return kInvalidArgument; }
        auto data = saveConfig(engine.config()); int32 written = 0;
        uint8_t value = uint8_t(bypass.load(std::memory_order_relaxed));
        if (stream->write(data.data(), int32(data.size()), &written) != kResultOk || written != int32(data.size()) ||
            stream->write(&value, 1, &written) != kResultOk || written != 1) {
            log("WARN", "could not write VST3 state bytes=%d", written); return kResultFalse;
        }
        return kResultOk;
    }

    tresult PLUGIN_API notify(IMessage* message) override {
        if (!message || !message->getMessageID()) return kInvalidArgument;
        const std::string_view id(message->getMessageID());
        if (id == clearCountersId) { engine.clearCounters(); return kResultOk; }
        if (id == pollId) {
            const auto s = makeSnapshot(engine.audioStatus(), engine.discovered());
            return sendBinary(*this, statusId, &s, sizeof(s));
        }
        if (id == configId) {
            const void* data = nullptr; uint32 size = 0; Config cfg;
            if (!getBinary(message, data, size) || !loadConfig(data, size, cfg)) {
                log("WARN", "invalid editor config bytes=%u", size); return kResultFalse;
            }
            const auto error = engine.setConfig(cfg);
            if (!error.empty()) return sendBinary(*this, errorId, error.data(), uint32(error.size()));
            if (std::getenv("RTLA_TRACE"))
                log("TRACE", "VST3 config listen=%s smp=%u mute_mask=%u local=%d min_ms=%u max_ms=%u destinations=[%s,%s,%s]",
                    endpointText(cfg.listen).c_str(), cfg.frames, cfg.sendMuted, int(cfg.passthru), cfg.minMs, cfg.maxMs,
                    endpointText(cfg.to[0]).c_str(), endpointText(cfg.to[1]).c_str(), endpointText(cfg.to[2]).c_str());
            auto bytes = saveConfig(cfg); return sendBinary(*this, configId, bytes.data(), uint32(bytes.size()));
        }
        return AudioEffect::notify(message);
    }

private:
    Engine engine;
    std::atomic<bool> bypass{false};
    unsigned channels{};
};

class Controller final : public EditControllerEx1, public VSTGUI::VST3EditorDelegate, public EditorModel {
public:
    static FUnknown* make(void*) { return static_cast<IEditController*>(new Controller); }
    tresult PLUGIN_API initialize(FUnknown* context) override {
        const auto result = EditControllerEx1::initialize(context);
        if (result != kResultOk) return result;
        parameters.addParameter(STR16("Bypass"), nullptr, 1, 0., ParameterInfo::kCanAutomate | ParameterInfo::kIsBypass, bypassId);
        return kResultOk;
    }

    tresult PLUGIN_API setComponentState(IBStream* stream) override {
        bool bypass; Config cfg;
        if (!readState(stream, cfg, bypass)) return kResultFalse;
        {
            const std::lock_guard<std::mutex> guard(lock);
            confirmed = desired = cfg; busy = false; result.clear();
        }
        return setParamNormalized(bypassId, bypass ? 1. : 0.);
    }

    IPlugView* PLUGIN_API createView(FIDString name) override;

    VSTGUI::CView* createCustomView(VSTGUI::UTF8StringPtr name, const VSTGUI::UIAttributes&, const VSTGUI::IUIDescription*,
        VSTGUI::VST3Editor*) override;

    tresult PLUGIN_API notify(IMessage* message) override {
        if (!message || !message->getMessageID()) return kInvalidArgument;
        const std::string_view id(message->getMessageID());
        const void* data = nullptr; uint32 size = 0;
        if (id == statusId) {
            if (!getBinary(message, data, size) || size != sizeof(status)) return kResultFalse;
            const std::lock_guard<std::mutex> guard(lock);
            std::memcpy(&status, data, size);
            return kResultOk;
        }
        if (id == errorId) {
            if (!getBinary(message, data, size) || !size || size > 512) return kResultFalse;
            const std::lock_guard<std::mutex> guard(lock);
            if (saveConfig(desired) == inFlight) desired = confirmed;
            busy = false;
            result.assign(static_cast<const char*>(data), size);
            return kResultOk;
        }
        if (id == configId) {
            Config cfg;
            if (!getBinary(message, data, size) || !loadConfig(data, size, cfg)) return kResultFalse;
            {
                const std::lock_guard<std::mutex> guard(lock);
                confirmed = cfg; busy = false; result.clear();
            }
            if (FUnknownPtr<IComponentHandler2> handler{componentHandler}) handler->setDirty(true);
            return kResultOk;
        }
        return EditControllerEx1::notify(message);
    }

    Config editorConfig() const override { const std::lock_guard<std::mutex> guard(lock); return desired; }
    UiSnapshot editorSnapshot() const override { const std::lock_guard<std::mutex> guard(lock); return status; }
    std::string editorError() const override { const std::lock_guard<std::mutex> guard(lock); return result; }

    void submit(const Config& cfg) override {
        const auto validation = validate(cfg, 0);
        {
            const std::lock_guard<std::mutex> guard(lock);
            result = validation;
            if (!validation.empty()) { log("WARN", "editor settings: %s", validation.c_str()); return; }
            desired = cfg;
        }
        sendPending();
    }

    void pollEditor() override { sendPending(); sendMessageID(pollId); }
    void clearCounters() override {
        if (sendMessageID(clearCountersId) == kResultOk) return;
        const std::lock_guard<std::mutex> guard(lock);
        result = "Host could not clear RTLA counters";
        log("WARN", "%s", result.c_str());
    }

private:
    void sendPending() {
        ConfigBytes data;
        {
            const std::lock_guard<std::mutex> guard(lock);
            if (busy) return;
            data = saveConfig(desired);
            if (data == saveConfig(confirmed)) return;
            inFlight = data; busy = true;
        }
        if (sendBinary(*this, configId, data.data(), uint32(data.size())) == kResultOk) return;
        const std::lock_guard<std::mutex> guard(lock);
        if (busy && data == inFlight) {
            if (saveConfig(desired) == data) desired = confirmed;
            busy = false; result = "Host could not send RTLA settings";
            log("WARN", "%s", result.c_str());
        }
    }

    mutable std::mutex lock;
    Config confirmed, desired;
    ConfigBytes inFlight{};
    bool busy{};
    UiSnapshot status{};
    std::string result;
};

namespace vg = VSTGUI;

// Внешних ресурсов у панели нет. Хост может загрузить как bundle, так и одиночный Win64-модуль.
class EditorLayout final : public vg::UIDescription {
public:
    EditorLayout() : UIDescription(static_cast<vg::IContentProvider*>(nullptr)) {}

    bool load() {
        static constexpr char xml[] = R"xml(<?xml version="1.0" encoding="UTF-8"?>
<vstgui-ui-description version="1">
    <template name="RTLA" class="CViewContainer" size="570, 450" origin="0, 0" custom-view-name="RTLAPanel"/>
</vstgui-ui-description>)xml";
        vg::MemoryContentProvider data(xml, sizeof(xml) - 1);
        setContentProvider(&data);
        const bool ok = parse();
        setContentProvider(nullptr);
        return ok;
    }
};

IPlugView* PLUGIN_API Controller::createView(FIDString name) {
    if (!name || std::strcmp(name, ViewType::kEditor) != 0) return nullptr;
    auto layout = vg::owned(new EditorLayout);
    if (!layout->load()) { log("ERROR", "could not load embedded RTLA editor layout"); return nullptr; }
    return new vg::VST3Editor(layout, this, "RTLA");
}

vg::CView* Controller::createCustomView(vg::UTF8StringPtr name, const vg::UIAttributes&, const vg::IUIDescription*, vg::VST3Editor*) {
    return std::strcmp(name, "RTLAPanel") == 0 ? makePanel(*this) : nullptr;
}

} // namespace rtla

using namespace Steinberg;
using namespace Steinberg::Vst;

BEGIN_FACTORY_DEF("uTun", "", "")
DEF_CLASS2(INLINE_UID_FROM_FUID(rtla::processorId), PClassInfo::kManyInstances, kVstAudioEffectClass,
    "RTLA", 0, "Fx|Tools|NoOfflineProcess", RTLA_VERSION, kVstVersionString, rtla::Processor::make)
DEF_CLASS2(INLINE_UID_FROM_FUID(rtla::controllerId), PClassInfo::kManyInstances, kVstComponentControllerClass,
    "RTLA Controller", 0, "", RTLA_VERSION, kVstVersionString, rtla::Controller::make)
END_FACTORY
