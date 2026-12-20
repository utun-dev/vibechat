#include "wavert_pin.h"
#include "wavert_render_window.h"
#ifdef _WIN32
#include "wavert_audio.h"
#include "../../../lib/debug_config.h"
#include <devicetopology.h>
#include <winioctl.h>
#include <ks.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <vector>

namespace {
constexpr GUID rtAudio = {STATIC_KSPROPSETID_RtAudio};
constexpr GUID pinSet = {STATIC_KSPROPSETID_Pin};
constexpr GUID connectionSet = {STATIC_KSPROPSETID_Connection};
constexpr GUID audioSet = {STATIC_KSPROPSETID_Audio};
constexpr GUID streamInterface = {STATIC_KSINTERFACESETID_Standard};
constexpr GUID streamMedium = {STATIC_KSMEDIUMSETID_Standard};
constexpr GUID audioType = {STATIC_KSDATAFORMAT_TYPE_AUDIO};
constexpr GUID pcmSubtype = {STATIC_KSDATAFORMAT_SUBTYPE_PCM};
constexpr GUID waveSpecifier = {STATIC_KSDATAFORMAT_SPECIFIER_WAVEFORMATEX};

// ABI свойств KSPROPSETID_RtAudio. В MinGW ksmedia.h может содержать только свойство с ID 0.
enum RtProperty : ULONG { Buffer = 1, Latency = 2, PositionRegister = 3, BufferNotify = 5, RegisterEvent = 6, UnregisterEvent = 7,
                          PacketCount = 9, ReadPacket = 11, SetWritePacket = 12 };
struct CyclicRequest { KSPROPERTY property; void* address; ULONG bytes; };
struct BufferRequest { KSPROPERTY property; void* address; ULONG bytes, notifications; };
struct BufferResult { void* address; ULONG bytes; BOOL barrier; };
struct NotificationRequest { KSPROPERTY property; HANDLE event; };
struct HardwareLatency { ULONG fifo, chipset, codec; };
struct RegisterRequest { KSPROPERTY property; void* address; };
struct HardwareRegister { void* address; ULONG width; ULONGLONG numerator, denominator; ULONG accuracy; };
struct ReadPacketResult { ULONG packet, flags; ULONGLONG qpc; BOOL more; };
struct WritePacketRequest { ULONG packet, flags, eosLength; };

template<class T> struct ComRelease {
    void operator()(T* object) const { if (object) object->Release(); }
};
template<class T> using Com = std::unique_ptr<T, ComRelease<T>>;

bool property(HANDLE pin, const void* input, DWORD size, void* output, DWORD capacity, DWORD* length = nullptr) {
    DWORD bytes = 0;
    bool ok = DeviceIoControl(pin, IOCTL_KS_PROPERTY, const_cast<void*>(input), size, output, capacity, &bytes, nullptr);
    if (length) *length = bytes;
    return ok;
}
template<class T>
bool get(HANDLE pin, const GUID& set, ULONG id, T& result) {
    const KSPROPERTY request{set, id, KSPROPERTY_TYPE_GET};
    DWORD bytes;
    return property(pin, &request, sizeof(request), &result, sizeof(result), &bytes) && bytes == sizeof(result);
}
template<class T>
bool set(HANDLE pin, const GUID& group, ULONG id, T& value) {
    const KSPROPERTY request{group, id, KSPROPERTY_TYPE_SET};
    return property(pin, &request, sizeof(request), &value, sizeof(value));
}

template<class T> Com<T> activate(IMMDevice* device) {
    T* p = nullptr;
    device->Activate(__uuidof(T), CLSCTX_INPROC_SERVER, nullptr, reinterpret_cast<void**>(&p));
    return Com<T>(p);
}

Com<IMMDevice> getEndpoint(const wchar_t* id, bool capture) {
    IMMDeviceEnumerator* raw = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(&raw)))) return {};
    Com<IMMDeviceEnumerator> enumerator(raw);
    IMMDevice* device = nullptr;
    if (id && *id) enumerator->GetDevice(id, &device);
    else enumerator->GetDefaultAudioEndpoint(capture ? eCapture : eRender, eConsole, &device);
    return Com<IMMDevice>(device);
}

struct Target { std::wstring filter; unsigned pin; };
template<class Part>
auto topologyOf(Part* part, IDeviceTopology** result, int) -> decltype(part->GetTopologyObject(result)) {
    return part->GetTopologyObject(result);
}
template<class Part>
auto topologyOf(Part* part, IDeviceTopology** result, long) -> decltype(part->GetTopologyObjects(result)) {
    return part->GetTopologyObjects(result); // Имя метода в старых заголовках MinGW.
}
std::wstring filterId(IPart* part) {
    IDeviceTopology* t = nullptr;
    if (FAILED(topologyOf(part, &t, 0))) return {};
    Com<IDeviceTopology> topology(t);
    wchar_t* id = nullptr;
    if (FAILED(topology->GetDeviceId(&id))) return {};
    std::wstring path(id);
    CoTaskMemFree(id);
    return path;
}

std::vector<Target> findPins(IMMDevice* endpoint, bool capture) {
    auto topology = activate<IDeviceTopology>(endpoint);
    IConnector *local = nullptr, *remote = nullptr;
    if (!topology || FAILED(topology->GetConnector(0, &local))) return {};
    Com<IConnector> endpointConnector(local);
    if (FAILED(local->GetConnectedTo(&remote))) return {};
    Com<IConnector> adapterConnector(remote);
    IPart* first = nullptr;
    if (FAILED(remote->QueryInterface(__uuidof(IPart), reinterpret_cast<void**>(&first)))) return {};
    std::vector<Com<IPart>> pending;
    pending.emplace_back(first);
    std::vector<std::pair<std::wstring, unsigned>> seen;
    std::vector<Target> targets;
    for (size_t i = 0; i < pending.size() && i < 128; ++i) {
        IPart* part = pending[i].get();
        auto path = filterId(part);
        UINT localId = 0;
        if (path.empty() || FAILED(part->GetLocalId(&localId))) continue;
        auto key = std::make_pair(path, localId);
        if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue;
        seen.push_back(std::move(key));
        IConnector* raw = nullptr;
        if (SUCCEEDED(part->QueryInterface(__uuidof(IConnector), reinterpret_cast<void**>(&raw)))) {
            Com<IConnector> connector(raw);
            ConnectorType type{};
            HRESULT typeResult = raw->GetType(&type);
            DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "WaveRT: topology connector path=%ls local_id=%08x type=%d visit=%zu",
                        path.c_str(), localId, type, i);
            const auto prefix = path.find(L"\\\\?\\");
            if (SUCCEEDED(typeResult) && type == Software_IO && prefix != std::wstring::npos) {
                targets.push_back({path.substr(prefix), localId & 0xffff});
                continue;
            }
            // Переходим через межфильтровое соединение на стороне источника/приёмника.
            DataFlow flow{};
            IConnector* peer = nullptr;
            if (i && type == Software_Fixed && SUCCEEDED(raw->GetDataFlow(&flow)) && flow == (capture ? Out : In)
                && SUCCEEDED(raw->GetConnectedTo(&peer))) {
                Com<IConnector> connected(peer);
                IPart* other = nullptr;
                if (SUCCEEDED(peer->QueryInterface(__uuidof(IPart), reinterpret_cast<void**>(&other)))) pending.emplace_back(other);
            }
        }
        IPartsList* rawNeighbors = nullptr;
        if (FAILED(capture ? part->EnumPartsOutgoing(&rawNeighbors) : part->EnumPartsIncoming(&rawNeighbors))) continue;
        Com<IPartsList> neighbors(rawNeighbors);
        UINT count = 0;
        if (FAILED(neighbors->GetCount(&count))) continue;
        for (UINT n = 0; n < count; ++n) {
            IPart* next = nullptr;
            if (SUCCEEDED(neighbors->GetPart(n, &next))) pending.emplace_back(next);
        }
    }
    return targets;
}

struct PinConnect { KSPIN_CONNECT connection; KSDATAFORMAT format; WAVEFORMATEXTENSIBLE wave; };
DWORD createPin(HANDLE filter, unsigned pin, unsigned bits, unsigned validBits, HANDLE* output) {
    PinConnect request{};
    request.connection.Interface = {streamInterface, KSINTERFACE_STANDARD_LOOPED_STREAMING, 0};
    request.connection.Medium = {streamMedium, KSMEDIUM_TYPE_ANYINSTANCE, 0};
    request.connection.PinId = pin;
    request.connection.Priority = {KSPRIORITY_NORMAL, 1};
    request.format.FormatSize = sizeof(request.format) + sizeof(request.wave);
    request.format.SampleSize = bits / 4;
    request.format.MajorFormat = audioType;
    request.format.SubFormat = pcmSubtype;
    request.format.Specifier = waveSpecifier;
    request.wave.Format = {WAVE_FORMAT_EXTENSIBLE, 2, 48000, 48000 * bits / 4, WORD(bits / 4), WORD(bits), 22};
    request.wave.Samples.wValidBitsPerSample = WORD(validBits);
    request.wave.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    request.wave.SubFormat = pcmSubtype;
    return KsCreatePin(filter, &request.connection, GENERIC_READ | GENERIC_WRITE, output);
}
} // namespace

std::wstring wavert_endpoint(const wchar_t* id, bool capture) {
    auto device = getEndpoint(id, capture);
    wchar_t* endpoint = nullptr;
    if (!device || FAILED(device->GetId(&endpoint))) return {};
    std::wstring result(endpoint);
    CoTaskMemFree(endpoint);
    return result;
}

WaveRtPin::~WaveRtPin() { close(); }

bool WaveRtPin::open(const std::wstring& endpoint, bool capture, unsigned period, WaveRtOpenFailure* failure, bool cyclic) {
    if (failure) *failure = WaveRtOpenFailure::Unavailable;
    close();
    m_capture = capture;
    auto device = getEndpoint(endpoint.c_str(), capture);
    auto targets = device ? findPins(device.get(), capture) : std::vector<Target>{};
    if (targets.size() != 1) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: endpoint topology direction=%s stream_pins=%zu", capture ? "capture" : "render", targets.size());
        return false;
    }
    m_adapter = targets[0].filter.substr(0, targets[0].filter.find(L"#{"));
    HANDLE filter = CreateFileW(targets[0].filter.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, 0, nullptr);
    if (filter == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (failure && error == ERROR_ACCESS_DENIED) *failure = WaveRtOpenFailure::AccessDenied;
        if (failure && error == ERROR_SHARING_VIOLATION) *failure = WaveRtOpenFailure::Busy;
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: KS filter open direction=%d error=%lu", capture, error);
        return false;
    }
    DWORD error = ERROR_NOT_SUPPORTED;
    for (unsigned bits : {32u, 24u, 16u}) {
        error = createPin(filter, targets[0].pin, bits, bits, &m_pin);
        if (error != ERROR_SUCCESS && bits == 32) error = createPin(filter, targets[0].pin, bits, 24, &m_pin);
        if (error == ERROR_SUCCESS) { m_frameBytes = bits / 4; break; }
    }
    if (error != ERROR_SUCCESS) {
        KSPIN_CINSTANCES instances{};
        KSP_PIN count{{pinSet, KSPROPERTY_PIN_GLOBALCINSTANCES, KSPROPERTY_TYPE_GET}, targets[0].pin, 0};
        const bool known = property(filter, &count, sizeof(count), &instances, sizeof(instances));
        const bool busy = error == ERROR_BUSY || error == ERROR_SHARING_VIOLATION ||
            (known && instances.PossibleCount && instances.CurrentCount >= instances.PossibleCount);
        if (failure && busy) *failure = WaveRtOpenFailure::Busy;
        else if (failure && error == ERROR_ACCESS_DENIED) *failure = WaveRtOpenFailure::AccessDenied;
        CloseHandle(filter);
        m_pin = nullptr;
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: KS pin open direction=%d pin=%u error=%lu instances_known=%d instances=%lu/%lu busy=%d",
                   capture, targets[0].pin, error, known, instances.CurrentCount, instances.PossibleCount, busy);
        return false;
    }
    CloseHandle(filter);

    BufferRequest request{{rtAudio, BufferNotify, KSPROPERTY_TYPE_GET}, nullptr,
        (cyclic ? WaveRtRenderWindow::requestedRing : 2 * period) * m_frameBytes, 2};
    const bool polling = cyclic && capture;
    CyclicRequest input{{rtAudio, Buffer, KSPROPERTY_TYPE_GET}, nullptr, WaveRtCaptureDrain::requestedRing * m_frameBytes};
    BufferResult ring{};
    const auto mapped = polling ? property(m_pin, &input, sizeof(input), &ring, sizeof(ring)) :
                                  property(m_pin, &request, sizeof(request), &ring, sizeof(ring));
    const auto requested = polling ? input.bytes : request.bytes;
    if (!mapped || !ring.address || ring.bytes < requested ||
        ring.bytes % m_frameBytes || (!cyclic && ring.bytes != request.bytes)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: DMA mapping direction=%d requested_bytes=%lu actual_bytes=%lu error=%lu",
                   capture, requested, ring.bytes, GetLastError());
        close(); return false;
    }
    m_frames = period;
    m_ringFrames = ring.bytes / m_frameBytes;
    m_ring = static_cast<unsigned char*>(ring.address);
    m_barrier = ring.barrier;
    if (!polling) {
        m_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        NotificationRequest notification{{rtAudio, RegisterEvent, KSPROPERTY_TYPE_SET}, m_event};
        if (!m_event || !property(m_pin, &notification, sizeof(notification), &notification, sizeof(notification))) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: register event direction=%d error=%lu", capture, GetLastError());
            close(); return false;
        }
        m_registered = true;
    }
    HardwareLatency latency{};
    if (get(m_pin, rtAudio, Latency, latency)) m_fifoBytes = latency.fifo;
    ULONG count;
    m_packetCount = !capture && get(m_pin, rtAudio, PacketCount, count);
    m_submit = m_packetCount;
    unsigned play, transfer;
    if (cyclic && (m_packetCount || !position(play, transfer))) {
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "WaveRT: cyclic cursor unavailable capture=%d packet_count=%d", capture, m_packetCount);
        close(); return false;
    }
    m_cyclic = cyclic;
    if (!capture && cyclic && testedFastAdapter() && m_frameBytes == 8 && fifoFrames() == 32) mapPositionRegister();
    if (!capture) { std::memset(m_ring, 0, ring.bytes); barrier(); }
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "WaveRT: mapped direction=%s period=%u ring=%u fifo=%u barrier=%d packet_count=%d cyclic=%d",
               capture ? "capture" : "render", m_frames, m_ringFrames, fifoFrames(), m_barrier, m_packetCount, m_cyclic);
    if (failure) *failure = WaveRtOpenFailure::None;
    return true;
}

bool WaveRtPin::testedFastAdapter() const {
    return m_adapter.find(L"hdaudio#func_01&ven_10ec&dev_0b00") != std::wstring::npos;
}

bool WaveRtPin::state(unsigned value) {
    KSSTATE next = static_cast<KSSTATE>(value);
    if (set(m_pin, connectionSet, KSPROPERTY_CONNECTION_STATE, next)) return true;
    DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: pin state=%u direction=%d error=%lu", value, m_capture, GetLastError());
    return false;
}

bool WaveRtPin::run() {
    if (!state(KSSTATE_ACQUIRE)) return false;
    if (state(KSSTATE_PAUSE) && state(KSSTATE_RUN)) { m_running = true; return true; }
    state(KSSTATE_STOP);
    return false;
}

void WaveRtPin::close() {
    m_positionRegister = nullptr;
    m_probePlay = UINT_MAX;
    m_registerVerified = false;
    if (m_pin) {
        if (m_running) { state(KSSTATE_PAUSE); state(KSSTATE_STOP); }
        if (m_registered) {
            NotificationRequest notification{{rtAudio, UnregisterEvent, KSPROPERTY_TYPE_SET}, m_event};
            if (!property(m_pin, &notification, sizeof(notification), &notification, sizeof(notification)))
                DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: unregister event error=%lu", GetLastError());
        }
        CloseHandle(m_pin);
    }
    if (m_event) CloseHandle(m_event);
    m_pin = m_event = nullptr; m_ring = nullptr;
    m_frames = m_ringFrames = m_frameBytes = m_fifoBytes = 0;
    m_cyclic = false;
    m_packetCount = m_submit = m_registered = m_running = false;
}

void WaveRtPin::barrier() const { if (m_barrier) MemoryBarrier(); }

bool WaveRtPin::packetCount(uint32_t& packet) const {
    ULONG value;
    if (!m_packetCount || !get(m_pin, rtAudio, PacketCount, value)) return false;
    packet = value; return true;
}

bool WaveRtPin::readPacket(uint32_t& packet, int64_t& qpc, bool& more) const {
    ReadPacketResult result{};
    if (!m_capture || !get(m_pin, rtAudio, ReadPacket, result)) return false;
    packet = result.packet; qpc = result.qpc; more = result.more;
    return true;
}

bool WaveRtPin::position(unsigned& audio, unsigned& transfer) const {
    KSAUDIO_POSITION pos{};
    if (!get(m_pin, audioSet, KSPROPERTY_AUDIO_POSITION, pos)) return false;
    audio = unsigned(pos.PlayOffset / m_frameBytes % m_ringFrames);
    transfer = unsigned(pos.WriteOffset / m_frameBytes % m_ringFrames);
    return true;
}

void WaveRtPin::mapPositionRegister() {
    RegisterRequest request{{rtAudio, PositionRegister, KSPROPERTY_TYPE_GET}, nullptr};
    HardwareRegister reg{};
    DWORD size = 0;
    if (!property(m_pin, &request, sizeof(request), &reg, sizeof(reg), &size)) {
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "WaveRT: position register unavailable error=%lu; using KS", GetLastError());
        return;
    }
    if (size != sizeof(reg) || !reg.address || uintptr_t(reg.address) % alignof(ULONG) || reg.width != 32 || reg.accuracy > m_frameBytes) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: unsupported position register size=%lu width=%lu accuracy_bytes=%lu; using KS",
                   size, reg.width, reg.accuracy);
        return;
    }
    m_positionRegister = static_cast<const volatile ULONG*>(reg.address);
}

bool WaveRtPin::disablePositionRegister(const char* reason) {
    if (!m_positionRegister) return false;
    DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: position register rejected reason=%s; using KS", reason);
    m_positionRegister = nullptr;
    m_registerVerified = false;
    return true;
}

bool WaveRtPin::renderPosition(unsigned& play, unsigned& transfer) {
    if (!m_positionRegister) return position(play, transfer);
    const unsigned before = *m_positionRegister / m_frameBytes;
    if (before >= m_ringFrames) {
        disablePositionRegister("outside ring");
        return position(play, transfer);
    }
    if (m_registerVerified) { play = transfer = before; return true; }
    if (!position(play, transfer)) { disablePositionRegister("KS query failed"); return false; }
    const unsigned after = *m_positionRegister / m_frameBytes;
    const auto distance = [this, before](unsigned p) { return (p + m_ringFrames - before) % m_ringFrames; };
    if (play != transfer || after >= m_ringFrames || distance(after) >= m_ringFrames / 2 || distance(play) > distance(after)) {
        disablePositionRegister("KS mismatch");
    } else if (m_probePlay != UINT_MAX && m_probePlay != play) {
        m_registerVerified = true;
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "WaveRT: render position register verified play=%u previous=%u fifo_frames=%u", play, m_probePlay, fifoFrames());
    } else m_probePlay = play;
    return true;
}

void WaveRtPin::writeRange(uint64_t first, unsigned frames, const int16_t* pcm) {
    const unsigned bytes = m_frameBytes / 2;
    while (frames) {
        const unsigned offset = first % m_ringFrames, count = std::min(frames, m_ringFrames - offset);
        auto* out = m_ring + offset * m_frameBytes;
        if (!pcm) std::memset(out, 0, count * m_frameBytes);
        else if (bytes == 2) std::memcpy(out, pcm, count * m_frameBytes);
        else for (unsigned i = 0; i < 2 * count; ++i) {
            const auto sample = static_cast<uint16_t>(pcm[i]);
            out[bytes * i] = 0;
            out[bytes * i + bytes - 2] = static_cast<unsigned char>(sample);
            out[bytes * i + bytes - 1] = static_cast<unsigned char>(sample >> 8);
            if (bytes == 4) out[bytes * i + 1] = 0;
        }
        if (pcm) pcm += 2 * count;
        first += count; frames -= count;
    }
    barrier();
}

bool WaveRtPin::submit(uint32_t packet, const int16_t* pcm) {
    writeRange((packet % 2) * m_frames, m_frames, pcm);
    if (!m_submit) return true;
    WritePacketRequest request{packet, 0, 0};
    if (set(m_pin, rtAudio, SetWritePacket, request)) return true;
    DWORD error = GetLastError();
    if (error == ERROR_NOT_SUPPORTED || error == ERROR_SET_NOT_FOUND || error == ERROR_INVALID_FUNCTION) {
        m_submit = false;
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "WaveRT: render with continuous DMA, SETWRITEPACKET error=%lu", error);
        return true;
    }
    DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "WaveRT: packet submission packet=%u error=%lu", packet, error);
    return false;
}

void WaveRtPin::read(unsigned half, int16_t* pcm) const {
    readRange(half * m_frames, m_frames, pcm);
}

void WaveRtPin::readRange(unsigned first, unsigned count, int16_t* pcm) const {
    barrier();
    const auto* in = m_ring + first * m_frameBytes;
    const unsigned bytes = m_frameBytes / 2;
    if (bytes == 2) std::memcpy(pcm, in, 4 * count);
    else for (unsigned i = 0; i < 2 * count; ++i)
        pcm[i] = static_cast<int16_t>(in[bytes * i + bytes - 2] | (unsigned(in[bytes * i + bytes - 1]) << 8));
}

uint64_t WaveRtPin::tail(unsigned half) const {
    barrier();
    uint64_t value = 0;
    std::memcpy(&value, m_ring + ((half + 1) * m_frames - 1) * m_frameBytes, m_frameBytes);
    return value;
}
#endif
