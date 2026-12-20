# AGENTS.md — стенд замеров ETCP BBR

Отдельные Linux-сценарии для серии прогонов ETCP BBR, записи результатов и построения графиков. Реализация BBR остаётся в ядре.

- После сборки ядра подготовить `make -C tests bench_etcp_throughput test_etcp_bbr` из корня.
- Точки входа — [matrix.py](matrix.py) для серии прогонов, [plot.py](plot.py) для графиков и [pulse.py](pulse.py) для импульсной пробы.
- Начать проверку с `./tests/test_etcp_bbr`. Требования к сетевому стенду, команды замеров и смысл метрик описаны в [README](README.md).
