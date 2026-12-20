/* Локальный IPC OBS → VibeChat. LE: u32 размер тела, u8 тип, u64 сессия, затем payload.
 * Hello(u32 версия, session=0), Start(UTF-8 имя mapping), Stop(), Format(u32 width,height),
 * Frame(u8 slot,u64 pts_ns), Ack(u8 slot), PCM(u64 pts_ns,S16LE stereo[]), Error(UTF-8).
 * Слот принадлежит OBS до Frame, ChatGUI до Ack. Новый Start всегда получает новый mapping. */
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sddl.h>
#else
#include <unistd.h>
#endif

namespace obsipc {
enum Type : uint8_t { Hello = 1, Start, Stop, Format, Frame, Ack, Pcm, Error };
constexpr uint32_t Version = 1, Header = 13, MaxBody = 16384, Slots = 3;
constexpr uint32_t MaxWidth = 1920, MaxHeight = 1080, MaxFrame = MaxWidth * MaxHeight * 3 / 2;
constexpr uint32_t MapBytes = Slots * MaxFrame, MaxAudioFrames = 2048;

inline uint64_t get(const void* ptr, unsigned bytes) {
    auto* p = static_cast<const uint8_t*>(ptr);
    uint64_t v = 0;
    for (unsigned i = 0; i < bytes; ++i) v |= uint64_t(p[i]) << (8 * i);
    return v;
}
inline void put(void* ptr, uint64_t v, unsigned bytes) {
    auto* p = static_cast<uint8_t*>(ptr);
    for (unsigned i = 0; i < bytes; ++i) p[i] = uint8_t(v >> (8 * i));
}
inline void header(void* ptr, Type type, uint64_t session, uint32_t payload) {
    auto* p = static_cast<uint8_t*>(ptr);
    put(p, Header - 4 + payload, 4); p[4] = type; put(p + 5, session, 8);
}
inline bool validSize(unsigned w, unsigned h) {
    return w >= 16 && h >= 16 && !(w & 1) && !(h & 1) && w <= MaxWidth && h <= MaxWidth && (w <= MaxHeight || h <= MaxHeight);
}

// На Windows Qt принимает имя без префикса \\.\pipe\. SID разделяет пользователей, DACL проверяет доступ.
#ifdef _WIN32
inline std::wstring endpoint() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    alignas(TOKEN_USER) uint8_t buffer[256]; DWORD length = 0;
    const bool ok = GetTokenInformation(token, TokenUser, buffer, sizeof(buffer), &length);
    CloseHandle(token);
    if (!ok) return {};
    LPWSTR sid = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buffer)->User.Sid, &sid)) return {};
    std::wstring name = L"vibechat-obs-v1-"; name += sid; LocalFree(sid); return name;
}
#else
inline std::string endpoint() {
    const char* dir = std::getenv("XDG_RUNTIME_DIR");
    if (dir && *dir) return std::string(dir) + "/vibechat-obs-v1.sock";
    return "/tmp/vibechat-obs-v1-" + std::to_string(geteuid()) + ".sock";
}
#endif
}
