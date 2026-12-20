# AGENTS.md — VibeChat OBS Bridge

Отдельный нативный плагин для OBS Studio. Передаёт Program и выбранную дорожку микшера по локальному IPC в десктопный VibeChat. Сам VibeChat собирается без SDK OBS.

- Точка входа — [obs_bridge.cpp](obs_bridge.cpp), общий с клиентом контракт IPC — [protocol.h](protocol.h).
- Сборка из корня — `python3 tools/obs-bridge/build.py` на Linux или `py -3 tools/obs-bridge/build.py --sdk C:/obs-sdk` на Windows.
- Для проверки установить собранный плагин, открыть предпросмотр источника OBS в VibeChat и проверить аудио, видео и сообщение `capture started` в журнале OBS. Требования к SDK, установка и диагностика описаны в [README](README.md).
