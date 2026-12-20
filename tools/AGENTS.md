# AGENTS.md — утилиты в корне tools

Этот файл описывает утилиты без собственного каталога. Для отдельных проектов используйте их локальные AGENTS.md из [указателя в корне](../AGENTS.md#самостоятельные-проекты-и-утилиты).

## Headless Chat CLI

```bash
# Конфиг: в секции [chatserver] добавить: headless_control_bind=127.0.0.1:9999
python3 tools/chatcli channels                     # список каналов
python3 tools/chatcli members <ch_id>              # мемберы с полным состоянием
python3 tools/chatcli messages <ch_id> [count]     # последние сообщения
python3 tools/chatcli send <ch_id> "text"          # отправить сообщение
python3 tools/chatcli invite <ch_id>               # создать invite-ссылку
python3 tools/chatcli connect 'utun://...'         # join по ссылке
python3 tools/chatcli create "Name"                # создать канал
python3 tools/chatcli listen                       # слушать события (Ctrl+C выход)
```
Полный [справочник команд](chatcli_commands.txt). Порт по умолчанию 9999, можно задать через `CHATCLI_PORT` и `CHATCLI_HOST`.
