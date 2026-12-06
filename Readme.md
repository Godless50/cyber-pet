# CyberPet-AI

Автономный ИИ-робот-компаньон на полноприводном RC-шасси (1:16, 4WD) с трёхпроцессорной бортовой архитектурой, единой личностью, физическим языком тела, локальным распознаванием речи и потоковым голосовым синтезом.

## Ключевые возможности

- **Единый характер и мягкая социальная динамика:** робот всегда остаётся собой — без жёстких переключений «детский/взрослый» и без сюсюканья. Глубина ответов, лексика и юмористический обход недетских тем плавно подстраиваются под `speaker_maturity` (`0.0..1.0`) и присутствие детей рядом (`child_present_nearby`).
- **Разделение контуров безопасности и интеллекта:** ходовая часть и рефлексы живут на отдельном контроллере ESP32-S3 и имеют абсолютный приоритет. При потере связи (нет `HEARTBEAT` > 250 мс), обрыве, препятствии или просадке питания шасси мгновенно останавливается независимо от облака и сети.
- **Язык тела и мгновенная реакция:** порядок отклика — **глаза → звук → колёса**. Пока идёт облачный запрос, робот сразу реагирует взглядом и процедурным SFX (`< 1 мс`), а затем исполняет повадки (`steer_look`, `pet_wiggle`, `suspension_nod`, `sly_creep`, `startled_back`, `air_panic_wiggle`, `grumpy_shimmy`) с непрерывным масштабированием тяги $K_{dyn} \in [0{,}20 \dots 1{,}00]$.
- **Агентный слой и память:** детерминированный счётчик раздражения (`0..4` со спадом каждые 2 минуты), суточный ритм (`DAY`, `NIGHT_QUIET`, ночной шёпот `NIGHT_AWAKE`, `LOW_BATTERY`), таймер проактивных инициатив (15–40 мин, лимит в час), профили людей в компактном MessagePack с атомарной записью и CRC-16, автоочистка гостевых профилей через 30 дней и ленивое сжатие истории сессии.
- **Гибридный голосовой конвейер без заиканий:**
  - **STT (локально в LAN):** потоковый Deepgram-совместимый сервер на `GigaAM-v3/v4` (`sherpa-onnx` / PyTorch) с русской пунктуацией и задержкой `< 200 мс`.
  - **LLM:** `DeepSeek` (`deepseek-flash`, OpenAI-совместимый SSE-стриминг с построчным выделением `speech_ru` и строгим JSON-контрактом + опциональный резерв Claude Haiku).
  - **TTS:** `Speechify` (`simba-3.5`, `POST /v1/audio/stream`, сырой поток `pcm_16000` прямо в кольцевой буфер I2S с обратным давлением).
- **Безопасность данных и ключей:** ключи API и Wi-Fi хранятся только в NVS (поддержан раздел `nvs_keys` под NVS Encryption) и затираются в памяти после использования; недоверенные данные памяти изолируются от системного промпта в блоке `<данные_о_людях>`.

## Архитектура и как это работает

```text
  [Локальный сервер в LAN]             [Облачные API]
  GigaAM / sherpa-onnx (STT)     DeepSeek (LLM) + Speechify (TTS)
             ^                                ^
             | WS / HTTP (Wi-Fi 6 через C6)   | HTTPS / SSE
             v                                v
   +----------------------------------------------------+
   | ESP32-P4 #2 — Голос, AI Harness и Агент (p4_voice) |
   | ES8311 + NS4150 (I2S 16 кГц), VAD, SFX, cp_agent   |
   +------------------+------------------------+--------+
                      | UART1 921600           | UART2 921600
                      | (cp_proto + CRC16)     | (cp_proto + CRC16)
                      v                        v
   +------------------------------+  +-------------------------------+
   | ESP32-S3 — Спинной мозг (s3) |  | ESP32-P4 #1 — Зрение и глаза  |
   | ESC 50 Гц, руль DRV8833+АЦП, |  | Дисплей ST7789 320x170 (SPI), |
   | 7 повадок, рефлексы, 2x LiPo |  | серва камеры SG90, CP_MSG_FACE|
   +------------------------------+  +-------------------------------+
```

### Цикл обработки одной реплики

1. **Захват речи (`AudioHal` + `VadDetector`):** задача микрофона на P4 №2 непрерывно читает PCM16 16 кГц с кодека ES8311 и складывает звук в кольцевой буфер 96 КБ в PSRAM, чтобы начало фразы не терялось во время рукопожатия WebSocket.
2. **Мгновенный отклик:** при срабатывании VAD P4 №2 отправляет `CP_MSG_MOOD` на P4 №1 (глаза) и проигрывает короткий процедурный звук `SfxSynth`.
3. **Распознавание (STT):** аудиопоток уходит по WebSocket (`WS /v1/listen`, с автоматическим откатом на `POST /v1/listen`) на локальный сервер `GigaAM` в локальной сети.
4. **Контекст и мышление (LLM):** `cp_agent` и `RobotBridge` собирают состояние тела от S3 (батарея, запрет движения, подъём), данные сцены от P4 №1 (`CP_MSG_FACE`) и активный профиль человека; `cp_harness` отправляет потоковый SSE-запрос в `deepseek-flash` и на лету режет `speech_ru` на предложения.
5. **Озвучка и движение:** каждое предложение сразу уходит в `Speechify` (`simba-3.5`, `pcm_16000`) и потоком пишется в 64 КБ кольцо динамика I2S с контролем `space`/`wait`. После валидации контракта `CP_MSG_MOOD` уходит на глаза, а `CP_MSG_GESTURE` — на S3, где `Stage2Controller` пропускает повадку через рефлексы (`ReflexEngine`) и супервизор (`cp_sup_t`).

## Технологический стек

| Уровень | Технологии |
| --- | --- |
| **Языки и стандарты** | **C++20** (`-std=gnu++20 -fno-exceptions -fno-rtti`) для прошивок P4, агентного слоя и моторики; **C99** для переносимых ядер протокола и харнеса; **Python 3.10+** для локального STT-сервера и утилиты `cpctl` |
| **Фреймворк МК** | **ESP-IDF v5.5.x** (для ESP32-P4 rev v1.3 включён `CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y`, Wi-Fi через `esp_wifi_remote` + `esp_hosted` на ESP32-C6, аудио `esp_codec_dev`, дисплей `esp_lcd`) |
| **Аппаратная платформа** | `ESP32-S3-N16R8` (шасси) + `2 × JC-ESP32P4-M3-DEV` (32 МБ PSRAM, 16 МБ Flash, ES8311 + NS4150, ESP32-C6) + ESC 60A + DRV8833 + ST7789 1,9" 170×320 + SG90 |
| **ИИ и речь** | LLM: **DeepSeek (`deepseek-flash`)** (опциональный резерв Anthropic Claude Haiku); TTS: **Speechify (`simba-3.5`, `pcm_16000`)**; локальный STT: **Sber GigaAM-v3/v4** (`sherpa-onnx` / PyTorch, FastAPI + Uvicorn) |
| **Межплатный протокол** | Бинарный `cp_proto` v1 по UART 921 600 бод: `[0xAA 0x55][TYPE][SEQ][LEN][PAYLOAD][CRC16-CCITT]` |

## Структура репозитория

| Путь | Назначение |
| --- | --- |
| `firmware/s3/` | Прошивка ESP32-S3 (ESC, руль с АЦП, контроль двух батарей, heartbeat, UART) |
| `firmware/p4_voice/` | Прошивка ESP32-P4 №2 на C++20 (Wi-Fi/C6, ES8311/NS4150, AI Harness, NVS-консоль) |
| `firmware/p4_vision/` | Прошивка ESP32-P4 №1 на C++20 (движок глаз ST7789 320×170, серва SG90, `CP_MSG_FACE`) |
| `components/cp_proto/` | Кодек и потоковый парсер межплатного протокола v1 |
| `components/cp_control/` | Супервизор безопасности шасси (газ, руль, батареи, аварийный стоп) |
| `components/cp_motion/` | Генератор 7 повадок, рефлексы (обрыв/препятствие/подъём, $K_{dyn}$) и `Stage2Controller` |
| `components/cp_harness/` | Универсальный AI Harness (LLM SSE, Speechify/ElevenLabs TTS, Deepgram/LAN STT, `cph_http1`, `cph_ws`) |
| `components/cp_harness_esp/` | Сетевой транспорт харнеса для ESP-IDF поверх неблокирующего `esp-tls` |
| `components/cp_agent/` | Агентный слой (раздражение 0–4, суточный ритм, MessagePack-профили с CRC16, сжатие сессии) |
| `tools/local_stt_server/` | Локальный Deepgram-совместимый STT-сервер (`GigaAM` / `sherpa-onnx`) |
| `tools/cpctl/` | CLI-утилита ПК для управления S3, телеметрии и приёмочных тестов |
| `tools/cph_cli/` | CLI-утилита ПК для проверки LLM/STT/TTS и замера задержек |
| `docs/` | Спецификация и ADR (`docs/CyberPet-AI_spec_ADR.md`), контракт протокола (`docs/protocol.md`) |

## Установка и сборка

### Требования

- **Для прошивок (Linux / WSL2 / macOS):** [ESP-IDF v5.5.x](https://www.google.com/search?q=https://docs.espressif.com/projects/esp-idf/en/v5.5.1/esp32/get-started/), Python 3.10+, CMake ≥ 3.16, Ninja.
- **Для локального STT-сервера:** Linux/Windows-сервер с x86-64 AVX2 (например, Xeon E5-2690 v4, от 1 ГБ свободной ОЗУ) или ARM64, Python 3.10+.
- **Для хост-тестов (Linux / macOS / Termux):** `gcc` или `clang` с поддержкой C99 и C++20, `cmake`, `ninja`, `make`.

### 1. Клонирование репозитория

```bash
git clone https://github.com/Godless50/cyber-pet.git
cd cyber-pet
```

### 2. Сборка и прошивка плат (ESP-IDF v5.5.x)

Активируйте окружение ESP-IDF:

```bash
. $HOME/esp/esp-idf/export.sh
```

#### ESP32-S3 («Спинной мозг» — шасси и безопасность)

```bash
cd firmware/s3
idf.py set-target esp32s3
idf.py build
idf.py -p /dev/ttyUSB0 flash
```

Телеметрия и логи S3 идут в бинарном протоколе — просматривайте их через `tools/cpctl` (подробности в `firmware/s3/README.md`).

#### ESP32-P4 №2 («Голос и разум» — C++20)

В `sdkconfig.defaults` уже заданы 32 МБ PSRAM, 16 МБ Flash, `CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y` (для ревизии кристалла v1.3) и профиль C++20.

```bash
cd firmware/p4_voice
idf.py set-target esp32p4
idf.py build
idf.py -p /dev/ttyACM0 flash monitor
```

После запуска в интерактивной USB-консоли (`cyberpet> `) запишите Wi-Fi и ключи в NVS (в исходный код ключи не вшиваются):

```text
set-wifi <SSID_2.4GHz> <ПАРОЛЬ>
set-key deepseek <DEEPSEEK_API_KEY>
set-key speechify <SPEECHIFY_API_KEY>
set-key voice_id <SPEECHIFY_VOICE_ID>
set-key stt_url http://<IP_СЕРВЕРА_STT>:8080
reboot
```

Проверка работы LLM прямо на столе:

```text
status
ask Привет! Кто ты такой?
```

Для продакшена включите шифрование NVS через `idf.py menuconfig` → *Security features → Enable NVS encryption* (раздел `nvs_keys` уже выделен в `firmware/p4_voice/partitions.csv`).

#### ESP32-P4 №1 («Зрение и глаза» — C++20)

```bash
cd firmware/p4_vision
idf.py set-target esp32p4
idf.py build
idf.py -p /dev/ttyACM1 flash monitor
```

Распиновку ST7789, SG90 и UART можно изменить в `idf.py menuconfig` → *CyberPet P4 Vision (Stage 4)*.

### 3. Установка и запуск локального STT-сервера (GigaAM / sherpa-onnx)

На домашнем сервере в локальной сети:

```bash
cd tools/local_stt_server
python3 -m venv .venv && source .venv/bin/activate
pip install -r requirements.txt
```

Запуск с квантованной моделью `GigaAM-v3 E2E` (нативная русская пунктуация и регистр, ~216 МБ RAM, задержка < 150 мс на 8 потоках CPU):

```bash
python3 server.py \
  --backend sherpa \
  --model-dir ./models/sherpa-onnx-gigaam-v3-e2e-rnnt-int8 \
  --threads 8 \
  --host 0.0.0.0 \
  --port 8080
```

Альтернативные режимы:
- PyTorch `GigaAM-v4` (`v4_rnnt`): `python3 server.py --backend gigaam --gigaam-model v4_rnnt --device cpu --port 8080`
- Проверка протокола без весов модели: `python3 server.py --backend mock --port 8080`

### 4. Сборка и запуск тестов и бенчмарков на ПК (Linux / macOS)

```bash
# Базовые C99-компоненты (CMake + CTest + ASan/UBSan)
cmake -S components/cp_proto/host -B build/cp_proto && cmake --build build/cp_proto && ctest --test-dir build/cp_proto --output-on-failure
cmake -S components/cp_control/host -B build/cp_control && cmake --build build/cp_control && ctest --test-dir build/cp_control --output-on-failure
cmake -S components/cp_harness/host -B build/cp_harness && cmake --build build/cp_harness && ctest --test-dir build/cp_harness --output-on-failure

# C++20 модули и бенчмарки ресурсов/задержек
make -C components/cp_motion/host test
make -C components/cp_agent/host test
make -C firmware/p4_voice/host test && make -C firmware/p4_voice/host bench
make -C firmware/p4_vision/host test

# Сквозные тесты S3 и cpctl
pip install -e tools/cpctl pytest
python3 -m pytest tools/cpctl tests/integration
```

На **Android / Termux** собирайте с `CC=clang CXX=clang++ SAN=""` (и `-DCPH_SANITIZE=OFF -DCP_SANITIZE=OFF` для CMake).

### 5. Проверка облачных API с ПК (`cph_cli`)

```bash
cmake -S tools/cph_cli -B build/cph_cli && cmake --build build/cph_cli
export DEEPSEEK_API_KEY="ваш_ключ"
./build/cph_cli/cph_cli -c tools/cph_cli/examples/deepseek.json ask "Привет!" --stream
```

## Основные подключения (по умолчанию)

| Плата | Периферия | Пины / Шина |
| --- | --- | --- |
| **ESP32-S3** | ESC / DRV8833 / потенциометр руля | GPIO4 (50 Гц) / GPIO5–6 / GPIO1 (АЦП) |
| **ESP32-S3** | Делители 2S LiPo (ходовая / логика) | GPIO2 / GPIO7 (100 кОм / 33 кОм + 100 нФ) |
| **ESP32-S3** | UART1 к P4 №2 | GPIO17 (TX) / GPIO18 (RX), 921 600 бод |
| **ESP32-P4 №2** | Кодек ES8311 + усилитель NS4150 | I2C SDA=7, SCL=8; I2S MCLK=13, BCLK=12, LRCK=10, DOUT=9, DIN=11; PA_CTRL=53 |
| **ESP32-P4 №2** | UART1 к S3 / UART2 к P4 №1 | GPIO1–2 / GPIO3–4, 921 600 бод |
| **ESP32-P4 №1** | Дисплей ST7789 320×170 (SPI2 40 МГц) | MOSI=32, SCLK=33, CS=45, DC=46, RST=47, BL=20 |
| **ESP32-P4 №1** | Серва камеры SG90 / UART1 к P4 №2 | GPIO5 (50 Гц) / GPIO3–4, 921 600 бод |

## Лицензия

См. файл [LICENSE](https://www.google.com/search?q=LICENSE).
