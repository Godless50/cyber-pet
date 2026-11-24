# CyberPet-AI

ИИ-робот-компаньон на шасси радиоуправляемой машинки. Спецификация и журнал решений: [docs/CyberPet-AI_spec_ADR.md](docs/CyberPet-AI_spec_ADR.md).

Состояние: этап 1 (ходовая часть на ESP32-S3) и AI Harness для этапа 3 написаны и проверены только на компьютере. На железе не запускалось ничего, к настоящим облачным API не сделано ни одного запроса.

## Что где лежит

| Путь | Что это |
|---|---|
| `docs/protocol.md` | Контракт межплатного протокола v1 |
| `docs/stage0-measurements.md` | Процедура этапа 0 и таблица замеров (заполняет владелец) |
| `docs/research/` | Отчёты: платформа P4, STT/TTS и LLM, датчики и ходовая |
| `components/cp_proto/` | Кодек протокола (C99), общий для всех прошивок |
| `components/cp_control/` | Логика управления и безопасности: газ, руль, батареи, супервизор |
| `components/cp_harness/` | AI Harness: LLM, распознавание и синтез речи со сменными провайдерами, клиент WebSocket. Описание: [components/cp_harness/README.md](components/cp_harness/README.md) |
| `components/cp_harness_esp/` | Сетевой слой харнеса для ESP-IDF (HTTPS, TLS-поток) |
| `tools/cph_cli/` | Программа для ПК: проверка провайдеров своими ключами и замер задержек. Запуск: [tools/cph_cli/README.md](tools/cph_cli/README.md) |
| `third_party/cjson/` | cJSON 1.7.18 (MIT) для сборки на ПК |
| `firmware/s3/` | Прошивка ESP32-S3 (ESP-IDF v5.5.1). Сборка и прошивка: [firmware/s3/README.md](firmware/s3/README.md) |
| `tools/cpctl/` | Программа для ПК: heartbeat, команды, запись телеметрии, приёмочные тесты этапа 1. Запуск: [tools/cpctl/README.md](tools/cpctl/README.md) |
| `tests/integration/` | Сквозной тест: логика прошивки на ПК против `cpctl` |

## Проверка на компьютере (Linux)

```
cmake -S components/cp_proto/host -B build/cp_proto && cmake --build build/cp_proto && ctest --test-dir build/cp_proto
cmake -S components/cp_control/host -B build/cp_control && cmake --build build/cp_control && ctest --test-dir build/cp_control
cmake -S components/cp_harness/host -B build/cp_harness && cmake --build build/cp_harness && ctest --test-dir build/cp_harness
pip install -e tools/cpctl pytest
python -m pytest tools/cpctl tests/integration
```
