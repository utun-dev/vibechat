# AGENTS.md — Logreceiver

Отдельный C-приёмник UDP-логов [Android-клиента](../chatgui-android/AGENTS.md#логирование-через-logreceiver-только-android). Точка входа — [logreceiver.c](logreceiver.c).

```bash
# Из корня репозитория
cmake -S tools/logreceiver -B tools/logreceiver/build
cmake --build tools/logreceiver/build
tools/logreceiver/logreceiver_restart.sh
```

[Скрипт перезапуска](logreceiver_restart.sh) использует бинарник из `/home/user/utun2/tools/logreceiver/build`. Запускайте его до старта ядра на телефоне. Скрипт останавливает прежний процесс, ротирует журнал и запускает приём на `0.0.0.0:9999`.
Для проверки отправки с телефона смотрите появление новых строк в `tools/logreceiver/logreceiver_output.log`.
