# cp_harness — AI Harness (универсальный, провайдер выбирается конфигурацией)

Модуль прошивки платы «голос и разум» (ESP32-P4 №2): распознанный текст пользователя → запрос к облачной
LLM напрямую по HTTPS (без своего сервера, ADR-011) → проверенный ответ `cph_reply_t`, который можно
исполнять (глаза, звук, речь, повадки), либо идентификатор записанной фразы, если облако не ответило.

Провайдер — это **адаптер + конфигурация**. Сейчас есть два адаптера:

| Адаптер | Что покрывает |
|---|---|
| `anthropic` | Anthropic Messages API (`POST {base_url}/v1/messages`), Claude Haiku 5.5 по умолчанию |
| `openai_compat` | любые OpenAI-совместимые Chat Completions (`POST {base_url}/chat/completions`): DeepSeek, OpenAI-совместимый эндпоинт Yandex, OpenRouter-подобные шлюзы, локальные серверы |

Смена провайдера (например, если Anthropic недоступен из России) — это правка конфигурации, не кода.
Любая неподтверждённая особенность провайдера задаётся опциями (`extra_headers`, `extra_body_json`, имя
заголовка авторизации и его префикс, режим `response_format`, имя поля лимита токенов, путь).

Речь (ADR-019 решён: STT — Deepgram Nova-3 с резервом Nova-2, TTS — ElevenLabs Flash v2.5 с резервом
Multilingual v2) сделана так же универсально: адаптер + конфигурация, цепочка моделей, те же классы исходов,
таймауты, общий дедлайн и метрики. Распознавание — двумя путями: живой поток по WebSocket (быстрее) и
REST-запрос с записанным фрагментом (запасной путь).

## Состав

```
components/cp_harness/            переносимое ядро, C99, без ESP-IDF/FreeRTOS, без глобальных переменных
  include/cph_types.h             коды ошибок, заголовки, usage, источник времени
  include/cph_transport.h         интерфейс транспорта: один HTTPS POST (+ как добавить стриминг)
  include/cph_utf8.h              строгая проверка UTF-8, обрезка по границе символа
  include/cph_contract.h          контракт ответа: перечисления, таблица повадок, валидатор, схема
  include/cph_prompt.h            характер, контекст, история диалога
  include/cph_provider.h          vtable адаптера, конфигурация провайдера
  include/cph_harness.h           оркестратор: цепочка провайдеров, повторы, дедлайн, предохранитель
  include/cph_audio.h             PCM-формат, источник/приёмник звука, WAV-заголовок
  include/cph_stt.h               STT по REST: vtable адаптера, цепочка моделей, адаптер deepgram
  include/cph_tts.h               TTS с потоковой выдачей звука: vtable, цепочка моделей, адаптер elevenlabs
  include/cph_ws.h                минимальный клиент WebSocket (RFC 6455) поверх абстрактного потока байт
  include/cph_stt_stream.h        живое распознавание Deepgram по WebSocket (сессия)
  include/cph_dialog.h            реплика целиком: звук -> STT -> LLM -> TTS, задержки по этапам
  src/                            реализация
  host/                           тесты на ПК (CMake + ctest, ASan/UBSan, без зависимостей)
components/cp_harness_esp/        транспорт на esp_http_client, поток байт на esp-tls (пакет сертификатов), ГСЧ
  test_apps/build_check/          приложение-проверка сборки для esp32p4 и esp32s3
third_party/cjson/                cJSON 1.7.18 (MIT) для сборок на ПК; в ESP-IDF — компонент json
tools/cph_cli/                    программа для ПК: ask / bench / dump-request / stt / stt-live / tts / turn / bench-turn
```

## Как это работает

1. `cph_harness_init` проверяет конфигурацию (схема URL, допустимые символы ключа и заголовков, JSON
   `extra_body_json`, лимиты), раскладывает рабочую область и **один раз** собирает статическую часть
   системного промпта: характер + описание контракта (генерируется из тех же таблиц, что и валидатор).
2. `cph_harness_ask(ctx, text)`:
   - проверяет текст (не пустой, ≤ 1024 байт, корректный UTF-8, без NUL);
   - собирает динамический блок: время, батарея, подняли/едет, кто говорит, `speaker_maturity`,
     `child_present_nearby`, факты памяти (всё, что пришло от пользователя, очищается и обрезается);
   - идёт по цепочке провайдеров; для каждой попытки таймаут = min(таймаут провайдера, остаток общего
     дедлайна 8000 мс);
   - адаптер строит запрос (JSON только через cJSON, строки пользователя экранируются им же), транспорт
     отправляет, буфер с ключом сразу затирается, адаптер классифицирует ответ, валидатор проверяет
     контракт;
   - успех → `CPH_SRC_LLM`, ход (текст пользователя + канонический JSON ответа без `thought`) пишется
     в историю; иначе по таблице политики — повтор, следующий провайдер или `CPH_SRC_CANNED`
     с номером записанной фразы (spec 3.4).

### Политика исходов (spec 9.4; где спека молчит — [ПРЕДЛОЖЕНИЕ])

| Исход | Повтор у того же | Следующий провайдер | Считается предохранителем |
|---|---|---|---|
| OK | — | — | сбрасывает |
| INVALID_CONTRACT (невалидный JSON/контракт) | да (`max_attempts`, по умолчанию 2) | да | да |
| PROTOCOL (2xx, но конверт не тот: HTML портала, пустой ответ, неизвестный stop_reason) | да | да | да |
| NETWORK (DNS/TCP/TLS/обрыв) | да | да | да |
| HTTP_SERVER (5xx, 529, 408) | да | да | да |
| TRUNCATED (`max_tokens` / `length`) | нет | да | да |
| RESP_OVERFLOW (ответ больше буфера) | нет | да | да |
| TIMEOUT | нет (время уже потрачено) | да | да |
| HTTP_AUTH (401/403) | нет | да | да |
| HTTP_REQUEST (400/404/413, 3xx — редиректы не выполняются) | нет | да | да |
| HTTP_RATE_LIMIT (429) | нет | да | да, + пропуск на Retry-After (≤ 60 с) |
| REFUSED (`stop_reason: refusal`, `content_filter`, `message.refusal`) | нет | да | нет |
| BUILD_ERROR (буфер мал, плохой `extra_body_json`) | нет | да | нет |

Предохранитель: после 3 неудачных попыток подряд провайдер пропускается 30 с; после паузы — одна
пробная попытка, неудача снова открывает предохранитель. Если провайдер открылся посреди запроса,
повторы на нём прекращаются. Попытка не начинается, если до дедлайна осталось меньше 700 мс.

Записанные фразы (`cph_canned_phrase_t`, [ПРЕДЛОЖЕНИЕ]), приоритет сверху вниз: DODGE (был отказ) →
CONFUSED (невалидные/обрезанные ответы) → BROKEN (ошибки ключа/запроса/конфигурации) → BUSY (429/5xx) →
NO_CONNECTION (сеть) → TOO_SLOW (таймауты/дедлайн). Вместе с номером фразы приходят настроение и звук.

## Речь: STT, TTS и реплика целиком

### Транспорт (расширение без поломки LLM-пути)

В `cph_http_request_t` добавлен необязательный источник тела `body_read` (звук не обязан лежать в одном
буфере), в `cph_http_response_t` — необязательная потоковая выдача `on_chunk` (звук TTS идёт в динамик по мере
прихода: 16 кГц PCM16 — это 32 КБ/с). LLM-путь оставляет эти поля нулевыми и работает как раньше. Реализовано
в фейковом транспорте тестов, в curl-транспорте CLI (заголовки и тело читаются из stdout curl по мере прихода)
и в ESP-транспорте (низкоуровневые `esp_http_client_open / write / fetch_headers / read`, здесь таймаут —
жёсткий по часам).

### STT по REST (`cph_stt`, адаптер `deepgram`)

`POST https://api.deepgram.com/v1/listen?model=nova-3&language=ru&smart_format=true&punctuate=true`,
`Authorization: Token <ключ>`, `Content-Type: application/octet-stream`, тело — 44-байтный WAV-заголовок +
PCM16 моно 16 кГц (формат сервер определяет по заголовку). Режим `raw` (голый PCM + `encoding=linear16&
sample_rate=…&channels=…`) — опция [НЕ ПРОВЕРЕНО для REST]. Транскрипт —
`results.channels[0].alternatives[0].transcript`; проверяется UTF-8, управляющие символы заменяются,
длина ≤ 1024 байт. Цепочка моделей: nova-3 → nova-2. Политика: сеть/5xx/непонятный ответ — повтор той же
модели (`max_attempts`), затем следующая; таймаут/4xx/429 — следующая; 401/403 — стоп (ключ общий).

### TTS (`cph_tts`, адаптер `elevenlabs`)

`POST https://api.elevenlabs.io/v1/text-to-speech/{voice_id}/stream?output_format=pcm_16000`,
заголовок `xi-api-key`, тело JSON через cJSON: `text`, `model_id`, `language_code` (не отправляется моделям
`*multilingual_v2*` — документация: «not supported for multilingual_v2 models»), `voice_settings`
(`stability`, `similarity_boost`, `style`, `speed`, `use_speaker_boost` — всё опционально). Текст проверяется
(UTF-8, ≤ 1000 байт). Звук отдаётся приёмнику целыми отсчётами: байт, разрезанный сетью посередине 16-битного
отсчёта, склеивается со следующим куском (тест гоняет порции нечётной длины). Резервная модель включается
только пока в динамик не ушло ни байта; если поток оборвался после начала звучания — `partial = true`, без
повтора (иначе фраза начнётся заново).

### Реплика целиком (`cph_dialog_turn`, `cph_dialog_turn_live`)

Звук → STT → цепочка LLM → проверенный ответ → TTS `speech_ru` в приёмник. Задержки: STT (конец речи →
текст), LLM, TTS (запрос → первый байт звука) и главное — **конец речи → первый байт ответа** (метрика этапа 3,
цель — медиана ≤ 2,5 с). Запасные ходы (spec 3.4):

| Что случилось | Что делает робот |
|---|---|
| STT не ответил / пустой текст | записанная фраза `NOT_HEARD` («Не расслышал…»), LLM не вызывается |
| цепочка LLM исчерпана | записанная фраза от оркестратора (`CONFUSED`, `BUSY`, …), TTS не вызывается |
| ответ без речи | только звук/движения, без фразы |
| TTS отказал до первого байта | фраза `NO_VOICE`, настроение и движения ответа всё равно исполняются |
| TTS оборвался после начала звука | фраза не играется, `tts.partial = true` |

### Живое распознавание по WebSocket (`cph_ws`, `cph_stt_stream`)

Свой минимальный клиент RFC 6455 в переносимом ядре: запрос upgrade со случайным `Sec-WebSocket-Key`
(инжектируемый ГСЧ) и проверкой `Sec-WebSocket-Accept` (SHA-1 и base64 написаны здесь), маскирование
кадров клиента, текст/бинарные/продолжения, фрагментированные сообщения, длины 7/16/64 бита с жёстким
пределом размера сообщения, ping → pong, закрытие с кодами, ответ 1002/1007/1009 на нарушения протокола,
частичные чтения/записи. Без расширений (permessage-deflate) и подпротоколов: ответ сервера с ними
отвергается. Работает поверх `cph_stream_t` (connect/read с таймаутом/write/close), поэтому полностью
проверяется на ПК с фейковым сервером.

Сессия Deepgram: `wss://api.deepgram.com/v1/listen?model=nova-3&language=ru&encoding=linear16&sample_rate=16000&
channels=1&interim_results=true&endpointing=300&utterance_end_ms=1000&vad_events=true&smart_format=true&
punctuate=true`, `Authorization: Token <ключ>` в запросе upgrade; звук — бинарные кадры (≤ 8 КБ);
управляющие сообщения — текстовые кадры `{"type":"KeepAlive"}` (при простое), `{"type":"Finalize"}` (конец
речи), `{"type":"CloseStream"}`; ответы `Results` (`is_final`, `speech_final`, `from_finalize`,
`channel.alternatives[0].transcript`), `UtteranceEnd`, `SpeechStarted`, `Metadata`, `Error`.
`finish()` ждёт результат с `from_finalize` (или `Metadata`) не дольше `finalize_timeout_ms` (2,5 с);
итоговый текст — склейка всех финальных сегментов.

**Модель потоков.** Сессия однопоточная: `open / feed / poll / finish / abort` вызываются из ОДНОЙ задачи
(сетевой). Задача микрофона их не вызывает — она отдаёт PCM сетевой задаче через собственную ограниченную
очередь вызывающего (или через `read`-колбэк `cph_dialog_turn_live`). `feed()` блокирует не дольше
`write_timeout_ms` (200 мс), `poll(0)` не блокирует. Внутри нет блокировок и скрытых потоков.

**Переподключение.** Не открылось — одна повторная попытка. Оборвалось посреди фразы — одно переподключение
и повторная отправка всего уже записанного. Снова сбой (или не удалась финализация) — весь записанный
фрагмент уходит в REST; если и он не ответил — фраза `NOT_HEARD`. Для этого вызывающий держит всю реплику
в буфере `keep`: 32 000 байт на секунду (15 с = 480 КБ в PSRAM); при переполнении запасные пути отключаются.

## Откуда взяты факты о речевых API

Сайты Deepgram и ElevenLabs закрыты прокси, у Context7 закончилась квота, поэтому источником стали
официальные SDK с PyPI (сгенерированы Fern из определений API самих провайдеров): `deepgram-sdk 7.19.0` и
`elevenlabs 2.79.0`.

| Факт | Источник (файл SDK) |
|---|---|
| Deepgram REST: `POST /v1/listen`, база `https://api.deepgram.com`, тело — байты звука, `content-type: application/octet-stream` | `listen/v1/media/raw_client.py` (`transcribe_file`), `environment.py` |
| Deepgram: `Authorization: Token <key>` | `core/client_wrapper.py` |
| Deepgram: модели `nova-3`, `nova-2` (и др.) | `listen/v1/media/types/media_transcribe_request_model.py` |
| Deepgram: `language` — BCP-47; `encoding` (linear16, …), `smart_format`, `punctuate` | там же, `raw_client.py` |
| Deepgram REST-ответ: `results.channels[].alternatives[].transcript/confidence`, `metadata.duration/request_id` | `types/listen_v1response*.py` |
| Deepgram ошибки: `{err_code, err_msg, request_id}` или `{category, message, details}` | `types/error_response_*.py` |
| Deepgram live: `wss://api.deepgram.com/v1/listen`, параметры `model, language, encoding, sample_rate, channels, interim_results, endpointing, utterance_end_ms, vad_events, smart_format, punctuate`; заголовок `Authorization: Token …` | `listen/v1/raw_client.py` (`connect`), `environment.py` |
| Deepgram live: `{"type":"KeepAlive"|"Finalize"|"CloseStream"}` текстом, звук бинарно | `listen/v1/socket_client.py`, `listen/v1/types/listen_v1_keep_alive*.py` и т.п. |
| Deepgram live: `Results` (`is_final`, `speech_final`, `from_finalize`, `start`, `duration`, `channel.alternatives[].transcript`), `UtteranceEnd`, `SpeechStarted`, `Metadata`, `Error {variant, description, code?, message?}` | `listen/v1/types/listen_v1_results*.py`, `…utterance_end.py`, `…speech_started.py`, `…metadata.py`, `…error.py` |
| ElevenLabs: `POST /v1/text-to-speech/{voice_id}/stream`, база `https://api.elevenlabs.io`, `xi-api-key`, `content-type: application/json` | `text_to_speech/raw_client.py` (`stream`), `core/client_wrapper.py`, `environment.py` |
| ElevenLabs: `output_format` с вариантом `pcm_16000` (формат «codec_sample_rate»), `optimize_streaming_latency` 0..4 | `text_to_speech/types/text_to_speech_stream_request_output_format.py`, docstring `stream` |
| ElevenLabs тело: `text, model_id, language_code, voice_settings{stability, similarity_boost, style, use_speaker_boost, speed}`; `language_code` не поддерживается моделями multilingual_v2 | `raw_client.py`, `types/voice_settings.py` |
| ElevenLabs модели `eleven_flash_v2_5`, `eleven_multilingual_v2` | встречаются в SDK |
| ElevenLabs 422: `{"detail":[{"loc","msg","type"}]}` | `types/http_validation_error.py`, `types/validation_error.py` |

[НЕ ПРОВЕРЕНО] — сделано опциями с умолчанием:
- поддержка русского (`language=ru`) моделями nova-3 / nova-2 и качество;
- параметры голого PCM для REST (`encoding/sample_rate/channels`; в SDK для pre-recorded нет `sample_rate`) —
  поэтому по умолчанию WAV-контейнер;
- HTTP-статусы ошибок Deepgram и коды закрытия WebSocket; таймаут простоя live (KeepAlive раз в 4 с);
  всегда ли `Finalize` даёт результат с `from_finalize` (finish завершается и по таймауту/Metadata);
- что `pcm_16000` у ElevenLabs — знаковый 16-бит little-endian моно (так считаем);
- тело ошибок ElevenLabs кроме 422 (принято `{"detail":{"status","message"}}`);
- допустимые диапазоны `voice_settings`, наличие голоса с хорошим русским (voice_id выбирает владелец).

Во всех тестах ответы провайдеров написаны вручную по этим описаниям. Ни одного живого запроса к Deepgram
или ElevenLabs этот код не делал; проверено только против локальных макетов (python HTTP и WebSocket-сервер).

## Правила строгости контракта (spec 9.4, ADR-013)

Модель никогда не задаёт ШИМ: только имена из закрытых списков, числа ограничивает таблица прошивки.

**Невалидно → не исполнять, повтор / резерв / записанная фраза:**

- I1: в тексте нет JSON-объекта, он не разбирается, вложенность > 8 или значений > 1024 (проверяется
  до cJSON — ограничивает стек и кучу);
- I2: `speech_ru` нет, не строка или не корректный UTF-8;
- I3: известное поле верхнего уровня неверного JSON-типа (`mood`/`eye_color_hex`/`local_sfx`/`thought` не
  строка, `motion_plan` не массив). `null` считается «поле отсутствует», а не неверным типом.

**Исправимо → исполнить, отметить бит в `repairs` и посчитать:**

| Бит | Что было | Что сделано |
|---|---|---|
| EXTRACTED | JSON обёрнут в ```` ```json ```` или текст | вырезан первый сбалансированный объект |
| DEFAULTED | необязательное поле отсутствует / null | значение по умолчанию |
| ENUM_CASE | `"Happy "` | пробелы обрезаны, регистр ASCII приведён |
| ENUM_UNKNOWN | неизвестное настроение / звук | `neutral` / `none` |
| COLOR | цвет не `#RRGGBB` | цвет настроения по умолчанию |
| SPEECH_CLIPPED | речь длиннее 280 символов или 768 байт | обрезка по границе символа, по возможности по концу фразы |
| SPEECH_CONTROL | управляющие символы в речи | заменены пробелами |
| THOUGHT | `thought` длиннее 240 байт или не UTF-8 | обрезан / очищен (только для журнала) |
| STEP_DROPPED | шаг не объект, неизвестное действие, `param`/`duration_ms` не число, шаг сверх 6, сверх 6000 мс суммарно | шаг выброшен, остальные исполняются |
| STEP_CLAMPED | `param`/`duration_ms` вне диапазона или дробные | округлено и ограничено таблицей |
| UNKNOWN_FIELD | лишние поля | проигнорированы |
| DUPLICATE_KEY | ключ повторён | взят первый |

«Значимые» исправления (меняют поведение робота) — маска `CPH_REPAIR_SIGNIFICANT_MASK`; их и считает
`cph_cli bench` как «repaired».

Пустая `speech_ru` допустима (ответ только звуком/движением) [ПРЕДЛОЖЕНИЕ].

### Таблица повадок (spec 9.5) [ПРЕДЛОЖЕНИЕ, НЕ ИЗМЕРЕНО]

| action | gesture id (cp_proto) | param | duration_ms |
|---|---|---|---|
| steer_look | 1 | -100..100 (по умолчанию 0), куда повернуть колёса | 200..1500 (400) |
| pet_wiggle | 2 | 1..4 покачивания (2) | 300..1500 (600) |
| suspension_nod | 3 | 1..3 кивка (1) | 200..900 (300) |
| sly_creep | 4 | 5..30 % от лимита газа (15) | 500..2000 (1500) |
| startled_back | 5 | 10..40 % от лимита газа (25) | 200..600 (300) |
| air_panic_wiggle | 6 | 1..5 интенсивность (3) | 300..2000 (1000) |
| grumpy_shimmy | 7 | 1..4 ёрзания (2) | 300..1500 (800) |

Все длительности ≤ `CP_MOTION_MAX_DURATION_MS` (2000). Таблица, JSON-схема для провайдеров и описание
в промпте строятся из одних и тех же массивов в `src/cph_contract.c`; тест
`test_schema_matches_validator` проверяет, что они не разошлись.

## Память (верхняя граница)

Всё ограничено и выделяется вызывающим:

| Что | Размер (по умолчанию) |
|---|---|
| `cph_harness_t` (конфигурация, предохранители, история 6 КБ) | ~7,6 КБ |
| рабочая область (`cph_harness_workspace_size`): статический промпт 8 КБ, динамический 2 КБ, текст 1 КБ, URL/ключ 0,8 КБ, тело запроса 32 КБ, ответ 16 КБ, текст модели 16 КБ | 77 633 Б |
| `cph_result_t` | ~3 КБ |
| временный DOM cJSON (куча, освобождается до возврата из `ask`) | ≤ `cph_json_heap_bound()`: ~59 КБ на 32-битном P4, 89,6 КБ на 64-битном ПК; реально в тестах 2–7 КБ |
| `cph_stt_t` (буфер ответа 16 КБ) | ~19 КБ |
| `cph_tts_t` (тело 4 КБ, ошибка 4 КБ, текст 2 КБ) | ~12 КБ |
| `cph_stt_stream_t` (сообщение WebSocket ≤ 32 КБ, rx 2 КБ, tx 1 КБ, рукопожатие 2 КБ) | ~40 КБ |
| `cph_dialog_result_t` | ~6,7 КБ |
| буфер реплики `keep` для live (задаёт вызывающий) | 32 КБ на секунду речи |

Граница кучи держится за счёт предварительной проверки текста (≤ 1024 значений, вложенность ≤ 8) и
строк-ссылок cJSON при сборке запроса (большие строки не копируются). Тесты измеряют пик через
перехват аллокатора cJSON и проверяют его против границы, в том числе на худшем входе (70,5 КБ на ПК).
Итого пик ~170 КБ для LLM и ещё ~80 КБ + `keep` для речи — разместить в PSRAM (на P4 32 МБ). mbedTLS/esp_http_client добавляют свои ~40–50 КБ
на соединение (это память IDF).

## Почему запрос к Anthropic именно такой

Все поля взяты из skill `claude-api` (справочник cURL, раздел structured outputs, руководство по
миграции на Claude Haiku 5.5, prompt caching):

| Поле | Значение | Основание |
|---|---|---|
| URL | `https://api.anthropic.com/v1/messages` | «Everything goes through `POST /v1/messages`» |
| `x-api-key`, `anthropic-version: 2026-10-21`, `content-type` | заголовки | таблица Required Headers в curl/examples.md |
| `model` | `claude-haiku-5-5` (настраивается) | «Model ID `claude-haiku-5-5` is authoritative… a fixed ID with no date suffix» |
| структурированный вывод | `output_config.format = {type: json_schema, schema}` | «use `output_config: {format: {...}}`»; Haiku 5.5 в списке поддерживаемых моделей |
| почему не принудительный tool use | — | для Haiku 5.5 forced `tool_choice` пропускает thinking, а `output_config.format` — канонический путь для «нужен JSON»; для Opus 5.5/Sonnet 5.5 forced tool_choice вообще 400 — схема переносима |
| схема без min/max/maxLength/maxItems | — | «Not supported: Numerical constraints… String constraints… Complex array constraints»; `additionalProperties: false` обязателен |
| `output_config.effort` | `low` | «`low` — the cheapest and fastest level. Use it for chat»; по умолчанию у Haiku 5.5 `medium` — задаём явно |
| `thinking` | не отправляется | «Use effort as the lever, not `disabled`»; адаптивное мышление и так включено |
| `max_tokens` | 2048 | «Thinking counts toward `max_tokens`… Raise the cap to leave room for thinking» |
| нет `temperature/top_p/top_k` | — | на API `2026-10-21` и у Haiku 5.5 любое значение — 400 |
| нет prefill | — | «assistant prefill returns a 400» |
| нет `fallbacks` | — | «There is no server-side fallback for Claude Haiku 5.5 — don't add the `fallbacks` parameter» |
| `cache_control: {type: ephemeral}` на статическом блоке | 5 мин (опция `1h`) | префиксное кэширование; статическая часть первой и неизменной, всё меняющееся — после брейкпоинта; минимум для Haiku 5.5 — 512 токенов (наш статический промпт ~6 КБ кириллицы, должен проходить порог — [НЕ ИЗМЕРЕНО], смотреть `cache_read_input_tokens`) |
| разбор ответа | блоки по `type`, склеиваются все `text` | «A response can begin with one or more `thinking` blocks» |
| `stop_reason` до `content` | `refusal` → REFUSED, `max_tokens` → TRUNCATED | «Branch on `stop_reason` before reading `content`»; частичный вывод при отказе отбрасывается |
| ошибки | `{"type":"error","error":{"type","message"}}` | shared/error-codes.md; 429 и 5xx/529 повторяемы, 400/401/403/404/413 — нет |

Поле `thought` описано в промпте как «короткая фраза о намерении», а не «рассуждение»: просьба
выписать рассуждения в ответ может вызывать отказы категории `reasoning_extraction` у новых моделей.

## Как добавить провайдера

1. Если провайдер OpenAI-совместимый — код не нужен: `adapter = openai_compat` + `base_url`, `model`,
   `auth_header`/`auth_prefix`, `response_format`, `max_tokens_field`, `extra_headers`, `extra_body_json`.
2. Иначе — новый файл `src/cph_adapter_<имя>.c` с `cph_adapter_t {id, build_request, parse_response}`:
   - `build_request` строит DOM cJSON (строки — `cJSON_CreateStringReference`, ключи — `...ToObjectCS`),
     ключ пишет только в `req->auth_value` и помечает заголовок `secret = true`, вызывает
     `cph_merge_extra_body` и `cph_req_print_body`;
   - `parse_response` для не-2xx вызывает `cph_classify_http_status` + `cph_parse_error_body`, для 2xx
     разбирает конверт через `cph_json_parse_limited`, кладёт текст модели в `out->text`, выставляет
     `outcome` и `usage`; каждый DOM освобождается на каждом пути;
   - добавить в `cph_adapter_find`, в оба `CMakeLists.txt` и тесты (`host/test_adapters.c`: точный
     запрос, ответы, ошибки; фаззинг в `host/test_fuzz.c`).

## Проверка на ПК

```
cmake -S components/cp_harness/host -B build/cp_harness && cmake --build build/cp_harness && ctest --test-dir build/cp_harness
```

Тесты собираются с `-std=c99 -Wall -Wextra -Werror -Wshadow -Wconversion -pedantic` и
`-fsanitize=address,undefined`; утечки ловит LeakSanitizer и счётчик живых блоков cJSON.

Сборка для железа (проверка, что компилируется и линкуется):

```
export IDF_TOOLS_PATH=/opt/esp/tools && . /opt/esp/esp-idf/export.sh
idf.py -C components/cp_harness_esp/test_apps/build_check -B build/hc_p4 -D SDKCONFIG=build/hc_p4/sdkconfig set-target esp32p4 build
idf.py -C components/cp_harness_esp/test_apps/build_check -B build/hc_s3 -D SDKCONFIG=build/hc_s3/sdkconfig set-target esp32s3 build
```

## Решения, где спека молчала (все [ПРЕДЛОЖЕНИЕ], нужно утверждение владельца)

1. Перечисления `mood` (10) и `local_sfx` (10) — из задания; цвета глаз по умолчанию для каждого
   настроения — мои.
2. Диапазоны `param`/`duration_ms` всех 7 повадок (таблица выше) — до замеров на железе.
3. Лимиты: речь ≤ 280 символов и ≤ 768 байт; `thought` ≤ 240 байт; план ≤ 6 шагов и ≤ 6000 мс суммарно.
4. Строгость: неверный тип поля верхнего уровня — невалидно; ошибки внутри шага — выбросить шаг;
   `null` = поле отсутствует; пустая речь допустима.
5. Порядок свойств в схеме: `mood, eye_color_hex, local_sfx, speech_ru, motion_plan, thought` — чтобы при
   будущем стриминге глаза и звук пришли первыми, затем речь (то, что модель генерирует поля в порядке
   схемы, — [НЕ ПРОВЕРЕНО]).
6. Политика исходов (таблица выше): таймаут не повторяется на том же провайдере; сетевые ошибки и 5xx
   повторяются; обрезка по `max_tokens` сразу уходит к резерву; отказ не считается предохранителем.
7. Общий дедлайн 8000 мс (из задания), таймаут попытки 4500 мс, минимум на попытку 700 мс,
   предохранитель 3 неудачи / 30 с, пропуск по Retry-After ≤ 60 с.
8. Номера записанных фраз и их приоритет; при CANNED речь пустая, настроение и звук заданы.
9. Динамический контекст у Anthropic — второй блок `system` после брейкпоинта кэша; у OpenAI-совместимых —
   один системный message «статика + \n\n + динамика» (статика остаётся префиксом).
10. История: до 6 пар, бюджет 3072 байт, вытесняются самые старые; в историю ассистента пишется
    канонический JSON ответа без `thought` (модель видит свой формат, лишние токены не тратятся).
11. Неизвестный собеседник: `speaker_maturity` принудительно 0 и пометка «считай ребёнком».
12. Характер «Кибер» по умолчанию (`cph_default_persona()`); заменяется строкой в конфигурации.
13. Для OpenAI-совместимых: неизвестный `finish_reason` при непустом `content` считается успехом
    (решает валидатор); `content` в виде массива частей — PROTOCOL.
14. Сообщения об ошибках провайдера маскируются: любой фрагмент ≥ 6 символов, совпадающий с ключом,
    заменяется `*`.
15. `effort = low`, `thinking` не отправляется, `max_tokens = 2048`, кэш 5 мин — для скорости живого
    диалога; всё настраивается.
16. STT REST по умолчанию WAV-контейнер (самоописывающийся), а не голый PCM.
17. Политика речи: 401/403 останавливают цепочку моделей (ключ один), остальное — следующая модель;
    повтор той же модели только на сеть/5xx/непонятный ответ; таймауты STT 6 с на попытку, 7 с всего;
    TTS 15 с на поток, новая модель не пробуется позже 4 с от начала и после первого байта звука.
18. Live: endpointing 300 мс, utterance_end 1000 мс, interim и vad_events включены, KeepAlive через 4 с
    простоя, финализация ≤ 2,5 с, кадры звука ≤ 8 КБ, максимум сообщения 16 КБ.
19. Переподключение live: одно; затем REST с записанным звуком; затем фраза `NOT_HEARD`.
20. Новые записанные фразы `NOT_HEARD` и `NO_VOICE` (с настроением/звуком по умолчанию).
21. Текст WebSocket проверяется как UTF-8 с допуском символа U+0000 (он законен в RFC 6455).

## Что не проверено (нет ключей и железа)

- Ни одного живого запроса к Anthropic, DeepSeek, Yandex и т.д. этот код не делал. Формы запросов и
  ответов Anthropic взяты из skill `claude-api`, OpenAI-совместимые — из справочника OpenAI API; ответы
  провайдеров в тестах написаны вручную по этим описаниям.
- DeepSeek: идентификатор модели, поведение `response_format: json_object`, имя поля лимита токенов,
  способ отключить мышление, поле `prompt_cache_hit_tokens` — [НЕ ПРОВЕРЕНО] (документация недоступна).
- Реальная задержка, доля валидного JSON (цель этапа 3: 99/100), попадание в кэш — измерять
  `cph_cli bench`.
- Транспорт ESP-IDF только собран (esp32p4 и esp32s3); TLS-рукопожатие, повторное использование
  соединения и поведение таймаутов на железе не проверялись. Wi-Fi на P4 (esp_hosted) не входит в задачу.
- Объём токенов статического промпта и проход порога кэширования 512 токенов — [НЕ ИЗМЕРЕНО].
- Речь: ни одного вызова Deepgram/ElevenLabs; живой WebSocket проверен только против локального python-
  сервера без TLS; TLS-путь `esp-tls` и OpenSSL в CLI только собраны. Задержка «конец речи → первый звук»
  на реальных провайдерах не измерена — для этого `cph_cli bench-turn` (REST) и `bench-turn --live`.
- Live-распознавание Deepgram по WebSocket в этой версии ЕСТЬ (cph_stt_stream); не реализованы: TTS по
  WebSocket у ElevenLabs, потоковая выдача LLM (SSE) и отправка речи в TTS до конца ответа LLM.
