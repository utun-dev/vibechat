/* Обнаружение RTLA в IPv4 LAN. Собственный worker изолирует опрос интерфейсов от аудио и его UDP-потока. */
#pragma once

#include "protocol.h"

#include <memory>

namespace rtla {

struct Discovered {
    std::array<NamedListener, maxListeners> listeners{};
    int error{}; // Код ОС при недоступном порте discovery; аудиосокеты независимы.
};

class Discovery {
public:
    explicit Discovery(uint16_t port);
    ~Discovery();

    void start();
    void stop();
    void setListener(Endpoint bound, const Name& name = {}); // Только открытый RX; {} снимает публикацию.
    Discovered snapshot() const; // Не обращаться из аудиоколбэка.

private:
    struct Impl;
    std::unique_ptr<Impl> p;
};

} // namespace rtla
