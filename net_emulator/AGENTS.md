# AGENTS.md — Net Emulator

Отдельный сетевой эмулятор [net_emulator.c](net_emulator.c) для испытаний uTun с потерями, задержкой и переупорядочиванием пакетов. Слушает адреса из переданного конфигурационного файла.

После сборки `lib/libuasync.a` собрать из корня репозитория:

```bash
cc -std=gnu99 -Ilib net_emulator/net_emulator.c lib/libuasync.a -pthread -lm -o net_emulator/net_emulator
```

- Запуск — `./net_emulator/net_emulator net_emulator/net_emulator.conf`. Правила задержек и потерь описаны в [net_emulator.conf](net_emulator.conf).
- Регрессии отдельно проверяет [test_net_emulator](../tests/test_net_emulator.c). Собрать `make -C tests test_net_emulator`, запустить `cd tests && ./test_net_emulator`.
