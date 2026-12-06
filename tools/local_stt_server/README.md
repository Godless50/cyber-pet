# Локальный STT-сервер для CyberPet (Xeon E5-2690 v4 + 32 GB RAM + RX 6600 8 GB)

Сервер поднимает Deepgram-совместимые эндпоинты `WS /v1/listen` (живой поток) и `POST /v1/listen` (REST fallback), поэтому прошивка `firmware/p4_voice/` работает с ним без правки `cp_harness`.

## Почему на Xeon E5-2690 v4 лучше запускать через `sherpa-onnx` на CPU

- **Xeon E5-2690 v4** (14 ядер / 28 потоков, Broadwell-EP, AVX2) переваривает **GigaAM v3/v4 INT8 ONNX** (~216 МБ RAM) на 8 потоках с **RTF < 0.08** (распознавание 5-секундной фразы за ~80–150 мс) с нативной расстановкой знаков препинания и заглавных букв.
- Для **Radeon RX 6600 (RDNA2, gfx1032)** не придётся возиться с `HSA_OVERRIDE_GFX_VERSION=10.3.0` в ROCm — видеокарту лучше оставить под другие задачи (или локальный Vision/LLM), а STT держать на CPU в ~250 МБ ОЗУ из 32 ГБ.

## Установка и запуск

```bash
cd tools/local_stt_server
python3 -m venv .venv && source .venv/bin/activate
pip install -r requirements.txt

# Вариант 1 (рекомендуется): sherpa-onnx + GigaAM-v3 E2E (с пунктуацией, INT8)
# Скачайте модель GigaAM v3 e2e rnnt из репозитория sherpa-onnx (csukuangfj/sherpa-onnx-nemo-gigaam-...) в ./models/
python3 server.py --backend sherpa --model-dir ./models/sherpa-onnx-gigaam-v3-e2e-rnnt-int8 --threads 8 --port 8080

# Вариант 2: PyTorch GigaAM-v4 (v4_rnnt, MIT, с пунктуацией)
pip install gigaam torch
python3 server.py --backend gigaam --gigaam-model v4_rnnt --device cpu --port 8080

# Вариант 3: проверка протокола без скачивания весов
python3 server.py --backend mock --port 8080
```

## Подключение со стороны ESP32-P4 №2

В консоли платы (`idf.py monitor`) укажите IP вашего сервера в локальной сети:

```text
cyberpet> set-key stt_url http://192.168.1.100:8080
cyberpet> reboot
```
