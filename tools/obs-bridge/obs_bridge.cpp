#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/bmem.h>
#include <util/platform.h>
#include "ipc_native.h"
#include <array>
#include <atomic>
#include <chrono>
#include <new>
#include <system_error>
#include <thread>

OBS_DECLARE_MODULE()
MODULE_EXPORT const char* obs_module_description(void) { return "Local raw Program video and audio output for VibeChat"; }

namespace {
using namespace obsipc;
using Clock = std::chrono::steady_clock;
constexpr char OutputId[] = "vibechat_raw_output";
enum SlotState : uint8_t { Free, Ready, Sent };

class Bridge {
    struct Video { std::atomic<SlotState> state{Free}; uint64_t pts = 0; };
    struct Audio { std::array<uint8_t, MaxAudioFrames * 4> pcm; uint64_t pts; unsigned bytes; };
    std::array<Video, Slots> video;
    std::array<Audio, 8> audio;
    std::atomic<unsigned> audioHead{0}, audioTail{0};
    std::atomic<unsigned> dropVideo{0}, dropAudio{0}, invalid{0};
    std::atomic<bool> stopping{false}, accepting{false};
    std::thread worker;
    Socket socket;
    Mapping mapping;
    obs_output_t* output = nullptr;
    uint64_t session = 0, nextVideo = 0; // nextVideo принадлежит raw_video до остановки callbacks.
    unsigned width = 0, height = 0, mixer = 0;
    bool capFps = false;

    bool send(Type type, uint64_t id, const void* data = nullptr, unsigned size = 0) {
        std::array<uint8_t, Header + MaxBody> packet;
        header(packet.data(), type, id, size);
        if (size) std::memcpy(packet.data() + Header, data, size);
        return socket.write(packet.data(), Header + size);
    }
    bool error(uint64_t id, const char* reason) {
        blog(LOG_WARNING, "[vibechat-obs] capture refused session=%llu: %s", (unsigned long long)id, reason);
        return send(Error, id, reason, unsigned(std::strlen(reason)));
    }
    bool start(uint64_t id, const std::string& name) {
        obs_video_info vi{};
        if (!obs_get_video_info(&vi) || !obs_get_audio() || !vi.output_width || !vi.output_height || !vi.fps_den)
            return error(id, "OBS Program output is not ready.");
        if (vi.colorspace == VIDEO_CS_2100_PQ || vi.colorspace == VIDEO_CS_2100_HLG)
            return error(id, "VibeChat capture requires SDR Program output.");
        const auto fit = std::min({1., double(MaxWidth) / std::max(vi.output_width, vi.output_height),
            double(MaxHeight) / std::min(vi.output_width, vi.output_height)});
        width = unsigned(vi.output_width * fit) & ~1u; height = unsigned(vi.output_height * fit) & ~1u;
        if (!validSize(width, height)) return error(id, "Invalid OBS Program output size.");
        if (!mapping.open(name)) return error(id, "Could not open the VibeChat frame mapping.");
        output = obs_output_create(OutputId, "VibeChat Program copy", nullptr, nullptr);
        if (!output) { mapping.close(); return error(id, "Could not create the OBS raw output."); }
        session = id; nextVideo = 0; capFps = uint64_t(vi.fps_num) > 60ull * vi.fps_den;
        for (auto& slot : video) slot.state.store(Free, std::memory_order_relaxed);
        audioHead = audioTail = 0; dropAudio = dropVideo = invalid = 0;
        obs_output_set_media(output, obs_get_video(), obs_get_audio());
        obs_output_set_mixer(output, mixer);
        video_scale_info scale{}; scale.format = VIDEO_FORMAT_NV12; scale.width = width; scale.height = height;
        scale.range = VIDEO_RANGE_PARTIAL; scale.colorspace = VIDEO_CS_709;
        obs_output_set_video_conversion(output, &scale);
        audio_convert_info pcm{}; pcm.samples_per_sec = 48000; pcm.format = AUDIO_FORMAT_16BIT; pcm.speakers = SPEAKERS_STEREO;
        obs_output_set_audio_conversion(output, &pcm);
        accepting.store(true, std::memory_order_release);
        if (!obs_output_start(output)) { stop(); return error(id, "OBS could not start the raw Program copy."); }
        uint8_t format[8]; put(format, width, 4); put(format + 4, height, 4);
        blog(LOG_INFO, "[vibechat-obs] capture started session=%llu NV12=%ux%u source_fps=%u/%u audio=track%u S16/48000/2",
            (unsigned long long)id, width, height, vi.fps_num, vi.fps_den, mixer + 1);
        return send(Format, session, format, sizeof(format));
    }
    void stop() {
        accepting.store(false, std::memory_order_release);
        if (output) {
            obs_output_force_stop(output); obs_output_release(output); output = nullptr;
            blog(LOG_INFO, "[vibechat-obs] capture stopped session=%llu video_dropped=%u audio_dropped=%u invalid=%u",
                (unsigned long long)session, dropVideo.exchange(0), dropAudio.exchange(0), invalid.exchange(0));
        }
        mapping.close(); session = 0;
    }
    bool command(const uint8_t* p, unsigned n) {
        const auto id = get(p + 5, 8); const auto type = p[4]; p += Header; n -= Header;
        if (!id) return false;
        if (type == Start && n && n <= 1024 && !session) return start(id, std::string(reinterpret_cast<const char*>(p), n));
        if (type == Stop && !n) { if (id == session) stop(); return true; }
        if (type == Ack && n == 1 && p[0] < Slots) {
            if (id != session) return true;
            if (video[p[0]].state.load(std::memory_order_relaxed) != Sent) return false;
            video[p[0]].state.store(Free, std::memory_order_release); return true;
        }
        return false;
    }
    bool flush() {
        auto tail = audioTail.load(std::memory_order_relaxed);
        if (tail != audioHead.load(std::memory_order_acquire)) {
            const auto& a = audio[tail % audio.size()];
            std::array<uint8_t, 8 + MaxAudioFrames * 4> payload;
            put(payload.data(), a.pts, 8); std::memcpy(payload.data() + 8, a.pcm.data(), a.bytes);
            if (!send(Pcm, session, payload.data(), 8 + a.bytes)) return false;
            audioTail.store(tail + 1, std::memory_order_release);
        }
        unsigned slot = Slots;
        for (unsigned i = 0; i < Slots; ++i)
            if (video[i].state.load(std::memory_order_acquire) == Ready && (slot == Slots || video[i].pts < video[slot].pts)) slot = i;
        if (slot != Slots) {
            video[slot].state.store(Sent, std::memory_order_relaxed);
            uint8_t payload[9]{uint8_t(slot)}; put(payload + 1, video[slot].pts, 8);
            if (!send(Frame, session, payload, sizeof(payload))) return false;
        }
        return true;
    }
    void connected() {
        uint8_t version[4]; put(version, Version, 4);
        if (!send(Hello, 0, version, sizeof(version))) return;
        blog(LOG_INFO, "[vibechat-obs] local VibeChat peer connected protocol=%u", Version);
        std::array<uint8_t, MaxBody + 4> pending;
        unsigned got = 0, need = 4;
        auto report = Clock::now();
        while (!stopping.load()) {
            const auto n = socket.read(pending.data() + got, need - got);
            if (n < 0) break;
            got += unsigned(n);
            if (got == need) {
                if (need == 4) {
                    const auto body = get(pending.data(), 4);
                    if (body < Header - 4 || body > MaxBody) { blog(LOG_WARNING, "[vibechat-obs] invalid local message size"); break; }
                    need = unsigned(body + 4);
                } else {
                    if (!command(pending.data(), got)) { blog(LOG_WARNING, "[vibechat-obs] local command failed type=%u", pending[4]); break; }
                    got = 0; need = 4;
                }
            }
            if (session && !flush()) { blog(LOG_WARNING, "[vibechat-obs] media write failed"); break; }
            if (session && Clock::now() - report >= std::chrono::seconds(1)) {
                const auto v = dropVideo.exchange(0), a = dropAudio.exchange(0), bad = invalid.exchange(0);
                if (v || a || bad) blog(LOG_WARNING, "[vibechat-obs] local drop video=%u audio=%u invalid=%u session=%llu",
                    v, a, bad, (unsigned long long)session);
                report = Clock::now();
            }
            if (!n) std::this_thread::sleep_for(std::chrono::milliseconds(session ? 2 : 25));
        }
        stop(); socket.close(); blog(LOG_INFO, "[vibechat-obs] local VibeChat peer disconnected");
    }
    void run() {
        char* path = obs_module_config_path("config.json");
        if (path && os_file_exists(path)) {
            if (auto* settings = obs_data_create_from_json_file(path)) {
                auto track = obs_data_get_int(settings, "audio_track");
                if (track >= 1 && track <= MAX_AUDIO_MIXES) mixer = unsigned(track - 1);
                else blog(LOG_WARNING, "[vibechat-obs] invalid audio_track; using track 1");
                obs_data_release(settings);
            } else blog(LOG_WARNING, "[vibechat-obs] invalid config.json; using track 1");
        }
        bfree(path);
        while (!stopping.load()) {
            if (socket.connect()) connected();
            for (int i = 0; i < 10 && !stopping.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
public:
    bool launch() {
        try { worker = std::thread([this] { run(); }); }
        catch (const std::system_error& e) { blog(LOG_ERROR, "[vibechat-obs] worker start failed: %s", e.what()); return false; }
        return true;
    }
    void shutdown() { stopping = true; if (worker.joinable()) worker.join(); }
    void rawVideo(const video_data& frame) {
        if (!accepting.load(std::memory_order_acquire)) return;
        if (capFps) {
            if (frame.timestamp < nextVideo) return;
            constexpr uint64_t period = 1000000000 / 60;
            if (!nextVideo || frame.timestamp - nextVideo > period) nextVideo = frame.timestamp;
            nextVideo += period;
        }
        if (!frame.data[0] || !frame.data[1] || frame.linesize[0] < width || frame.linesize[1] < width) { ++invalid; return; }
        for (unsigned i = 0; i < Slots; ++i) {
            if (video[i].state.load(std::memory_order_acquire) != Free) continue;
            auto* dst = mapping.data() + i * MaxFrame;
            for (unsigned plane = 0; plane < 2; ++plane) {
                const auto* src = frame.data[plane];
                for (unsigned y = 0; y < (height >> plane); ++y, src += frame.linesize[plane], dst += width) std::memcpy(dst, src, width);
            }
            video[i].pts = frame.timestamp; video[i].state.store(Ready, std::memory_order_release); return;
        }
        ++dropVideo;
    }
    void rawAudio(const audio_data& frame) {
        if (!accepting.load(std::memory_order_acquire)) return;
        if (!frame.data[0] || !frame.frames || frame.frames > MaxAudioFrames) { ++invalid; return; }
        const auto head = audioHead.load(std::memory_order_relaxed);
        if (head - audioTail.load(std::memory_order_acquire) == audio.size()) { ++dropAudio; return; }
        auto& dst = audio[head % audio.size()]; dst.pts = frame.timestamp; dst.bytes = frame.frames * 4;
        std::memcpy(dst.pcm.data(), frame.data[0], dst.bytes); audioHead.store(head + 1, std::memory_order_release);
    }
};

Bridge bridge;
void frontendEvent(enum obs_frontend_event event, void*) {
    if (event == OBS_FRONTEND_EVENT_EXIT) bridge.shutdown();
}
}

bool obs_module_load(void) {
    obs_output_info info{}; info.id = OutputId; info.flags = OBS_OUTPUT_AV;
    info.get_name = [](void*) { return "VibeChat Program copy"; };
    struct Capture { obs_output_t* output; };
    info.create = [](obs_data_t*, obs_output_t* output) -> void* { return new (std::nothrow) Capture{output}; };
    info.destroy = [](void* data) { delete static_cast<Capture*>(data); };
    info.start = [](void* data) {
        auto* output = static_cast<Capture*>(data)->output;
        return obs_output_can_begin_data_capture(output, 0) && obs_output_begin_data_capture(output, 0);
    };
    info.stop = [](void* data, uint64_t) { obs_output_end_data_capture(static_cast<Capture*>(data)->output); };
    info.raw_video = [](void*, video_data* frame) { bridge.rawVideo(*frame); };
    info.raw_audio = [](void*, audio_data* frame) { bridge.rawAudio(*frame); };
    obs_register_output(&info);
    return bridge.launch();
}

void obs_module_post_load(void) { obs_frontend_add_event_callback(frontendEvent, nullptr); }
void obs_module_unload(void) { bridge.shutdown(); }
