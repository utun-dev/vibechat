# AGENTS.md — тестовый UDP Proxy

Отдельный [UDP-ретранслятор](udp_proxy.c) для испытаний ETCP с раздельными потерями и задержкой в обоих направлениях. Это не прокси ядра из `src/proxy/`.

После сборки `lib/libuasync.a` собрать и проверить справку из корня репозитория:

```bash
cc -std=gnu99 -Ilib tools/proxy/udp_proxy.c lib/libuasync.a -pthread -lm -o tools/proxy/udp_proxy
tools/proxy/udp_proxy --help
```

Параметры запуска описаны в [proxy_doc.md](proxy_doc.md). [proxy.sh](proxy.sh) содержит адреса конкретного стенда.
