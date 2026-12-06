# Прошивка ESP32-P4 №2 «голос и разум» CyberPet — этап 3 (C++20 + ESP-IDF)

Прошивка на **C++20** для платы **JC-ESP32P4-M3-DEV** (кристалл ревизии **v1.3**, `CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y`) под **ESP-IDF v5.5.x**.

Использует переносимые C99-компоненты ядра (`cp_proto`, `cp_harness`, `cp_harness_esp`), обёрнутые в C++20-подсистемы без исключений и RTTI (`-std=gnu++20 -fno-exceptions -fno-rtti`):

- **LLM по умолчанию:** DeepSeek (`deepseek-flash` через `cph_adapter_openai_compat`, `https://api.deepseek.com/chat/completions`, `response_format=json_object`, потоковый SSE). Опционально включается резерв Claude Haiku 5.5.
- **Речь (ADR-019):** Deepgram STT (live WebSocket + REST fallback) и Speechify TTS (`simba-3.5`, `POST /v1/audio/stream`, `pcm_16000`, `ru-RU`) с очередью 64 КБ в PSRAM и обратным давлением (`space`/`wait`).
- **Аудио JC-ESP32P4-M3:** кодек ES8311 (I2C 0x18, I2S0 16 кГц моно PCM16) + усилитель NS4150 (`PA_CTRL=GPIO53`), детерминированный VAD и процедурный синтезатор мгновенных локальных SFX (`SfxSynth`, ADR-020).
- **Связь с телом (S3) и глазами (P4 №1):** `S3Link` по UART1/UART2 921600 бод (`cp_proto`), heartbeat каждые 100 мс, приём телеметрии S3; при потере/устаревании телеметрии (>1 с) автоматически выставляется `motion_inhibited = true`.
- **Безопасность ключей:** ключи **не зашиваются в git**. Хранятся в разделе NVS (`cp_secrets`) и затираются в RAM через `secure_zero` при уничтожении.

## 1. Сборка и прошивка (ESP-IDF v5.5.x)

```bash
. $HOME/esp/esp-idf/export.sh
cd firmware/p4_voice
idf.py set-target esp32p4
idf.py build
idf.py -p /dev/ttyACM0 flash monitor
```

> В `sdkconfig.defaults` уже задан `CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y` (обязательно для плат v1.3 на IDF 5.5.2+ и 6.x). Для продакшена включите NVS Encryption (`idf.py menuconfig` → Security features → Enable NVS encryption; раздел `nvs_keys` уже выделен в `partitions.csv`).

## 2. Настройка ключей и проверка DeepSeek на столе (без S3 и микрофона)

После прошивки подключитесь к USB-консоли (`idf.py monitor`) и выполните:

```text
cyberpet> set-wifi <ВАШ_SSID_2.4GHz> <ПАРОЛЬ>
cyberpet> set-key deepseek <ВАШ_DEEPSEEK_API_KEY>
cyberpet> reboot
```

После перезагрузки проверьте статус и отправьте тестовый запрос напрямую в `deepseek-flash`:

```text
cyberpet> status
cyberpet> ask Привет! Кто ты такой?
```

Для полного голосового конвейера (STT + TTS) добавьте ключи Speechify (`SPEECHIFY_API_KEY`) и STT:

```text
cyberpet> set-key speechify <SPEECHIFY_API_KEY>
cyberpet> set-key voice_id <SPEECHIFY_VOICE_ID>
cyberpet> set-key stt_url <LOCAL_STT_OR_DEEPGRAM_URL>
cyberpet> reboot
```

## 3. Проверка переносимого C++20 ядра на ПК

```bash
make -C firmware/p4_voice/host test
```

Собирает `PcmRingBuffer`, `VadDetector`, `RobotBridge`, `SfxSynth`, `VoiceConfig` против реальных `cp_proto` и `cp_harness` с `-std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined`.
