#include "protocol.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>

namespace rtla {

static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
static unsigned read16(const uint8_t* p) { return p[0] | p[1] << 8; }
static void write16(uint8_t* p, unsigned n) { p[0] = uint8_t(n); p[1] = uint8_t(n >> 8); }

std::string_view nameText(const Name& name) {
    return {name.data(), size_t(std::find(name.begin(), name.end(), '\0') - name.begin())};
}

bool parseName(std::string_view text, Name& name) {
    if (text.size() > maxNameBytes) return false;
    for (size_t i = 0; i < text.size();) {
        const auto first = uint8_t(text[i++]);
        unsigned value = first, tail = 0, minimum = 0;
        if (first >= 0xc2 && first <= 0xdf) { value &= 0x1f; tail = 1; minimum = 0x80; }
        else if (first >= 0xe0 && first <= 0xef) { value &= 0x0f; tail = 2; minimum = 0x800; }
        else if (first >= 0xf0 && first <= 0xf4) { value &= 7; tail = 3; minimum = 0x10000; }
        else if (first >= 0x80) return false;
        if (tail > text.size() - i) return false;
        while (tail--) {
            const auto next = uint8_t(text[i++]);
            if ((next & 0xc0) != 0x80) return false;
            value = (value << 6) | (next & 0x3f);
        }
        if (value < 0x20 || (value >= 0x7f && value <= 0x9f) || value < minimum || value > 0x10ffff ||
            (value >= 0xd800 && value <= 0xdfff) || value == 0x2028 || value == 0x2029) return false;
    }
    Name parsed{};
    std::copy(text.begin(), text.end(), parsed.begin());
    name = parsed;
    return true;
}

bool parseNumber(std::string_view text, unsigned limit, unsigned& result) {
    unsigned value;
    if (text.empty()) return false;
    const char* end = text.data() + text.size();
    auto parsed = std::from_chars(text.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value > limit) return false;
    result = value;
    return true;
}

bool parseEndpoint(std::string_view text, Endpoint& endpoint) {
    Endpoint result;
    if (!text.empty()) {
        for (unsigned i = 0; i < result.ip.size(); ++i) {
            const auto at = text.find(i == 3 ? ':' : '.');
            unsigned number;
            if (at == text.npos || !parseNumber(text.substr(0, at), 255, number)) return false;
            result.ip[i] = uint8_t(number);
            text.remove_prefix(at + 1);
        }
        unsigned port;
        if (!parseNumber(text, 65535, port) || port == 0) return false;
        result.port = uint16_t(port);
    }
    endpoint = result;
    return true;
}

std::string endpointText(const Endpoint& endpoint) {
    if (!endpoint.port) return {};
    return ipText(endpoint) + ':' + std::to_string(endpoint.port);
}

std::string ipText(const Endpoint& endpoint) {
    const auto& a = endpoint.ip;
    return std::to_string(a[0]) + '.' + std::to_string(a[1]) + '.' + std::to_string(a[2]) + '.' + std::to_string(a[3]);
}

unsigned frameLimit(unsigned channels, bool float32, bool redundant) {
    return (maxDatagram - headerSize) / (std::max(1u, channels) * (float32 ? 4u : 2u) * (redundant ? 2u : 1u));
}

unsigned packetFramesForBlock(unsigned hostBlock, unsigned channels, bool float32, bool redundant) {
    for (unsigned frames = std::min(hostBlock, frameLimit(channels, float32, redundant)); frames; --frames)
        if (hostBlock % frames == 0) return frames;
    return 0;
}

std::string validate(const Config& c, unsigned channels) {
    Name canonical{};
    if (!parseName(nameText(c.name), canonical) || canonical != c.name) return "Name must be single-line UTF-8 (up to 32 bytes)";
    if (c.sendMuted & ~7) return "Invalid TX switches";
    if (c.frames > maxSamples) return "Frames per packet out of range";
    if (c.minMs < 1 || c.minMs > c.maxMs || c.maxMs > maxDelayMs) return "Required: 1 <= min reserve <= max delay <= 250 ms";
    bool sending = false;
    for (unsigned i = 0; i < c.to.size(); ++i) {
        if (!c.to[i].port) continue;
        sending |= c.sending(i);
        if (c.to[i].ip == Endpoint{}.ip || c.to[i].ip[0] >= 224) return "Send destinations must be unicast IPv4";
        for (unsigned j = 0; j < i; ++j) if (c.to[i] == c.to[j]) return "Duplicate send destination";
    }
    const unsigned limit = frameLimit(channels, c.float32, c.redundant);
    if (sending && channels && c.frames > limit) return "Frames per packet exceed UDP budget. Maximum: " + std::to_string(limit);
    return {};
}

int rateIndex(unsigned rate) {
    const auto it = std::find(rates.begin(), rates.end(), rate);
    return it == rates.end() ? -1 : int(it - rates.begin());
}

const char* parsePacket(const uint8_t* data, size_t size, Packet& p) {
    if (size <= headerSize || size > maxDatagram || std::memcmp(data, "RTLA", 4)) return "size or magic";
    const auto sr = data[4] >> 4;
    if (unsigned(sr) >= rates.size() || (data[5] & ~7)) return "sample rate or flags";
    const unsigned ch = (data[4] & 15) + 1;
    const bool f = data[5] & 1, r = data[5] & 2;
    const unsigned bytes = ch * (f ? 4u : 2u) * (r ? 2u : 1u);
    std::optional<std::string_view> name;
    if (data[5] & 4) {
        const auto n = data[size - 1];
        if (n > maxNameBytes || size - headerSize <= unsigned(n) + 1) return "invalid name trailer length";
        size -= unsigned(n) + 1;
        name = std::string_view(reinterpret_cast<const char*>(data + size), n);
    }
    if ((size - headerSize) % bytes) return "partial PCM frame";
    p = {uint16_t(read16(data + 6)), uint16_t((size - headerSize) / bytes), uint8_t(sr), uint8_t(ch), f, r, data + headerSize, name};
    return nullptr;
}

unsigned writePacket(uint8_t* data, const Packet& p, const float* current, const float* previous) {
    const unsigned pcmBytes = p.blockBytes() * (p.redundant ? 2 : 1);
    const auto extra = p.name ? p.name->size() + 1 : 0;
    if (extra > maxNameBytes + 1 || headerSize + pcmBytes + extra > maxDatagram) return 0;
    std::memcpy(data, "RTLA", 4);
    data[4] = uint8_t((p.rateIndex << 4) | (p.channels - 1));
    data[5] = uint8_t(p.float32 | (p.redundant << 1) | (p.name.has_value() << 2));
    write16(data + 6, p.seq);
    auto* out = data + headerSize;
    for (unsigned part = 0; part < (p.redundant ? 2u : 1u); ++part) {
        const float* block = part ? previous : current;
        for (unsigned i = 0; i < p.samples(); ++i) {
            const float x = block && std::isfinite(block[i]) ? block[i] : 0.f;
            if (p.float32) {
                uint32_t bits;
                std::memcpy(&bits, &x, 4);
                for (unsigned byte = 0; byte < 4; ++byte) *out++ = uint8_t(bits >> (byte * 8));
            } else {
                const int pcm = int(std::round(std::clamp(x, -1.f, 32767.f / 32768.f) * 32768.f));
                write16(out, uint16_t(pcm)); out += 2;
            }
        }
    }
    if (p.name) {
        out = std::copy(p.name->begin(), p.name->end(), out);
        *out++ = uint8_t(p.name->size());
    }
    return unsigned(out - data);
}

unsigned decodeBlock(const Packet& p, const uint8_t* data, float* output) {
    unsigned invalid = 0;
    for (unsigned i = 0; i < p.samples(); ++i) {
        if (!p.float32) {
            const int v = int(read16(data + 2 * i));
            output[i] = float(v >= 32768 ? v - 65536 : v) / 32768.f;
            continue;
        }
        uint32_t bits = 0;
        for (unsigned b = 0; b < 4; ++b) bits |= uint32_t(*data++) << (b * 8);
        std::memcpy(output + i, &bits, 4);
        if (!std::isfinite(output[i])) { output[i] = 0.f; ++invalid; }
    }
    return invalid;
}

ConfigBytes saveConfig(const Config& c) {
    ConfigBytes data{};
    std::memcpy(data.data(), "RTL2", 4);
    auto* out = data.data() + 4;
    for (const Endpoint* e : {&c.listen, &c.to[0], &c.to[1], &c.to[2]}) {
        std::copy(e->ip.begin(), e->ip.end(), out);
        write16(out + 4, e->port); out += 6;
    }
    write16(out, c.frames); write16(out + 2, c.minMs); write16(out + 4, c.maxMs);
    out[6] = uint8_t(c.float32 | (c.redundant << 1) | (c.passthru << 2) | (c.sendMuted << 3));
    data[legacyConfigBytes] = uint8_t(nameText(c.name).size());
    std::copy(c.name.begin(), c.name.end(), data.begin() + legacyConfigBytes + 1);
    return data;
}

bool loadConfig(const void* data, size_t size, Config& result) {
    const bool legacy = size == legacyConfigBytes && !std::memcmp(data, "RTL1", 4);
    if (!legacy && (size != configBytes || std::memcmp(data, "RTL2", 4))) return false;
    const auto* in = static_cast<const uint8_t*>(data) + 4;
    Config c;
    for (Endpoint* e : {&c.listen, &c.to[0], &c.to[1], &c.to[2]}) {
        std::copy_n(in, 4, e->ip.begin()); e->port = uint16_t(read16(in + 4)); in += 6;
        if (!e->port && e->ip != Endpoint{}.ip) return false;
    }
    if (in[6] & ~63) return false;
    c.frames = uint16_t(read16(in)); c.minMs = uint16_t(read16(in + 2)); c.maxMs = uint16_t(read16(in + 4));
    c.float32 = in[6] & 1; c.redundant = in[6] & 2; c.passthru = in[6] & 4;
    c.sendMuted = in[6] >> 3;
    if (!legacy) {
        const auto* name = static_cast<const uint8_t*>(data) + legacyConfigBytes;
        if (*name > maxNameBytes || !parseName({reinterpret_cast<const char*>(name + 1), *name}, c.name)) return false;
    }
    if (!validate(c, 0).empty()) return false;
    result = c;
    return true;
}

Announcement announce(const Endpoint& listener, uint64_t instance) {
    Announcement bytes{'R', 'T', 'L', 'D', 1};
    std::copy(listener.ip.begin(), listener.ip.end(), bytes.begin() + 5);
    write16(bytes.data() + 9, listener.port);
    for (unsigned i = 0; i < 8; ++i) bytes[11 + i] = uint8_t(instance >> (8 * i));
    return bytes;
}

bool readAnnouncement(const void* data, size_t size, Endpoint& listener, uint64_t& instance) {
    if (size != announcementSize || std::memcmp(data, "RTLD\1", 5)) return false;
    const auto* in = static_cast<const uint8_t*>(data);
    Endpoint result{{in[5], in[6], in[7], in[8]}, uint16_t(read16(in + 9))};
    uint64_t id = 0;
    for (unsigned i = 0; i < 8; ++i) id |= uint64_t(in[11 + i]) << (8 * i);
    if (!result.port || !id || !result.ip[0] || result.ip[0] >= 224) return false;
    listener = result; instance = id;
    return true;
}

NameDatagram announceName(const NamedListener& listener, uint64_t instance) {
    auto address = announce(listener.endpoint, instance);
    NameDatagram result;
    std::copy(address.begin(), address.end(), result.bytes.begin());
    result.bytes[3] = 'N';
    const auto name = nameText(listener.name);
    result.bytes[announcementSize] = uint8_t(name.size());
    std::copy(name.begin(), name.end(), result.bytes.begin() + announcementSize + 1);
    result.size = announcementSize + 1 + unsigned(name.size());
    return result;
}

bool readAnnouncedName(const void* data, size_t size, NamedListener& listener, uint64_t& instance) {
    if (size <= announcementSize || size > announcementSize + 1 + maxNameBytes || std::memcmp(data, "RTLN\1", 5)) return false;
    const auto* in = static_cast<const uint8_t*>(data);
    const auto len = in[announcementSize];
    if (size != announcementSize + 1u + len || !parseName({reinterpret_cast<const char*>(in + announcementSize + 1), len}, listener.name))
        return false;
    Announcement address;
    std::copy_n(in, announcementSize, address.begin());
    address[3] = 'D';
    return readAnnouncement(address.data(), address.size(), listener.endpoint, instance);
}

NameDatagram audioName(uint16_t seq, const Name& name) {
    NameDatagram result{{'R', 'T', 'L', 'M', 1}};
    write16(result.bytes.data() + 5, seq);
    const auto label = nameText(name);
    result.bytes[7] = uint8_t(label.size());
    std::copy(label.begin(), label.end(), result.bytes.begin() + 8);
    result.size = 8 + unsigned(label.size());
    return result;
}

bool readAudioName(const void* data, size_t size, uint16_t& seq, Name& name) {
    if (size < 8 || size > 8 + maxNameBytes || std::memcmp(data, "RTLM\1", 5)) return false;
    const auto* in = static_cast<const uint8_t*>(data);
    if (size != 8u + in[7] || !parseName({reinterpret_cast<const char*>(in + 8), in[7]}, name)) return false;
    seq = uint16_t(read16(in + 5));
    return true;
}

} // namespace rtla
