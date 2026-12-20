# AGENTS.md — ETCP Monitor

Отдельный WinAPI-монитор соединений uTun для Windows и Wine. Подключается к TCP-серверу управления ядра.

- Точка входа — [etcpmon_main.c](etcpmon_main.c). Сборка на Windows — `tools\etcpmon\build.bat` из корня.
- Проверка под Linux с MinGW и Wine — `make -C tools/etcpmon CC=x86_64-w64-mingw32-gcc TEST_RUNNER=wine check`. Для тестов нужен дисплей.
- Настройка подключения и сборка описаны в [README](README.md), формат кадров и владение ресурсами — в [etcpmon_doc.md](etcpmon_doc.md). При изменении wire-layout сверять клиент и [сервер ядра](../../src/control_server.c).
