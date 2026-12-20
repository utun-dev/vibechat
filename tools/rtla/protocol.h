/* Формат UDP, проверка настроек и их независимое от ABI сохранение в проекте DAW. */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace rtla {

constexpr unsigned maxChannels = 16, maxSources = 16, maxDatagram = 1200, headerSize = 8;
constexpr unsigned maxSamples = (maxDatagram - headerSize) / 2, maxDelayMs = 250;
constexpr std::array<unsigned, 6> rates{44100, 48000, 88200, 96000, 176400, 192000};
constexpr std::array<uint16_t, 8> packetChoices{0, 4, 8, 16, 32, 64, 128, 256}; // 0 = Auto.

struct Endpoint {
    std::array<uint8_t, 4> ip{}; // IPv4 в порядке октетов; нули разрешены для bind.
    uint16_t port{}; // Ноль отключает endpoint, в таком случае IP также должен быть нулевым.
    bool operator==(const Endpoint& other) const { return port == other.port && ip == other.ip; }
    bool operator!=(const Endpoint& other) const { return !(*this == other); }
};

constexpr unsigned maxNameBytes = 32, nameEveryMs = 500;
// Однострочный UTF-8. Незаполненные байты нулевые, ровно 32 байта не требуют терминатора.
using Name = std::array<char, maxNameBytes>;
std::string_view nameText(const Name& name);
bool parseName(std::string_view text, Name& name);

struct NamedListener {
    Endpoint endpoint;
    Name name{};
};

struct Config {
    Endpoint listen{{}, 5551}; // Новый экземпляр принимает на всех IPv4-интерфейсах.
    std::array<Endpoint, 3> to{};
    uint16_t frames = 0, minMs = 10, maxMs = 100; // Кадры на канал (0 = авто); сетевой запас, не аппаратная задержка.
    bool float32 = true, redundant = true, passthru = true;
    uint8_t sendMuted{}; // Бит i сохраняет адрес в слоте i, но выключает передачу.
    Name name{};
    bool sending(unsigned i) const { return to[i].port && !(sendMuted & (1u << i)); }
};

struct Packet {
    uint16_t seq{}, frames{}; // Циклический номер пакета и кадры на канал в одном блоке.
    uint8_t rateIndex{}, channels{};
    bool float32{}, redundant{};
    const uint8_t* current{}; // Заимствованный блок из UDP; при redundant следом расположен предыдущий блок.
    std::optional<std::string_view> name; // HasName; пустое значение снимает подпись, отсутствие не меняет её.
    unsigned samples() const { return frames * channels; }
    unsigned blockBytes() const { return samples() * (float32 ? 4u : 2u); }
};

// Пустая строка отключает endpoint. Неверный ввод не меняет результат.
bool parseEndpoint(std::string_view text, Endpoint& endpoint);
std::string endpointText(const Endpoint& endpoint);
std::string ipText(const Endpoint& endpoint);
bool parseNumber(std::string_view text, unsigned limit, unsigned& value);

// 0/пустая строка означает успех. channels=0 разрешает проверку до согласования шины DAW.
unsigned frameLimit(unsigned channels, bool float32, bool redundant);
// Наибольшее число кадров на канал, которое помещается в датаграмму и делит начальный блок DAW без остатка. 0 — блока ещё нет.
unsigned packetFramesForBlock(unsigned hostBlock, unsigned channels, bool float32, bool redundant);
std::string validate(const Config& config, unsigned channels);
int rateIndex(unsigned rate);

// Дескриптор готового пакета или причина отказа; чужой протокол можно отфильтровать до вызова.
const char* parsePacket(const uint8_t* data, size_t size, Packet& packet);
// Кодирует PCM и необязательное имя в буфер maxDatagram. 0 — расширение не помещается.
unsigned writePacket(uint8_t* data, const Packet& packet, const float* current, const float* previous);
// Декодирует один блок в float; возвращает число заменённых NaN/Inf.
unsigned decodeBlock(const Packet& packet, const uint8_t* data, float* output);

constexpr uint16_t discoveryPort = 45551;
constexpr unsigned announcementSize = 19, maxListeners = 16;
using Announcement = std::array<uint8_t, announcementSize>;
// RTLD v1: реальный IPv4 и порт аудиосокета, затем идентификатор экземпляра для фильтрации своего broadcast.
Announcement announce(const Endpoint& listener, uint64_t instance);
bool readAnnouncement(const void* data, size_t size, Endpoint& listener, uint64_t& instance);

struct NameDatagram {
    std::array<uint8_t, announcementSize + 1 + maxNameBytes> bytes{};
    unsigned size{};
};
// RTLN v1 — имя слушателя с тем же адресом и идентификатором, что в RTLD.
NameDatagram announceName(const NamedListener& listener, uint64_t instance);
bool readAnnouncedName(const void* data, size_t size, NamedListener& listener, uint64_t& instance);
// RTLM v1 — имя у TX-получателя, если не поместилось в аудио. seq — номер сопровождаемого пакета.
NameDatagram audioName(uint16_t seq, const Name& name);
bool readAudioName(const void* data, size_t size, uint16_t& seq, Name& name);

constexpr unsigned legacyConfigBytes = 35, configBytes = legacyConfigBytes + 1 + maxNameBytes;
using ConfigBytes = std::array<uint8_t, configBytes>;
ConfigBytes saveConfig(const Config& config);
bool loadConfig(const void* data, size_t size, Config& config);

} // namespace rtla
