# AGENTS.md — BPing

Отдельная утилита [bping.c](bping.c) для измерения пропускной способности и потерь пачками ICMP Echo. Для обмена ICMP нужен доступ к raw-сокету.

Сборка из корня репозитория и проверка справки без отправки пакетов:

```bash
cc -std=gnu99 tools/bping/bping.c -o tools/bping/bping
tools/bping/bping -h
```

Справка завершается с кодом 1. Параметры, формат вывода и требования к привилегиям описаны в [bping_doc.md](bping_doc.md).
