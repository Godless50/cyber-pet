# CyberPet-AI

ИИ-робот-компаньон на шасси радиоуправляемой машинки. Спецификация и журнал решений: [docs/CyberPet-AI_spec_ADR.md](docs/CyberPet-AI_spec_ADR.md).

Состояние: этап 1 (ходовая часть на ESP32-S3) написан и проверен только на компьютере. На железе не запускалось ничего.

## Что где лежит

| Путь | Что это |
|---|---|
| `docs/protocol.md` | Контракт межплатного протокола v1 |
| `docs/stage0-measurements.md` | Процедура этапа 0 и таблица замеров (заполняет владелец) |
| `docs/research/` | Отчёты: платформа P4, STT/TTS и LLM, датчики и ходовая |
| `components/cp_proto/` | Кодек протокола (C99), общий для всех прошивок |
| `components/cp_control/` | Логика управления и безопасности: газ, руль, батареи, супервизор |
| `firmware/s3/` | Прошивка ESP32-S3 (ESP-IDF v5.5.1). Сборка и прошивка: [firmware/s3/README.md](firmware/s3/README.md) |
| `tools/cpctl/` | Программа для ПК: heartbeat, команды, запись телеметрии, приёмочные тесты этапа 1. Запуск: [tools/cpctl/README.md](tools/cpctl/README.md) |
| `tests/integration/` | Сквозной тест: логика прошивки на ПК против `cpctl` |

## Проверка на компьютере (Linux)

```
cmake -S components/cp_proto/host -B build/cp_proto && cmake --build build/cp_proto && ctest --test-dir build/cp_proto
cmake -S components/cp_control/host -B build/cp_control && cmake --build build/cp_control && ctest --test-dir build/cp_control
pip install -e tools/cpctl pytest
python -m pytest tools/cpctl tests/integration
```
