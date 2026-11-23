# Сквозная проверка: настоящая логика на C + настоящий cpctl

`virtual_s3` — программа для Linux/macOS, в которой собраны **те же исходники**, что идут в прошивку
(`components/cp_control`, `components/cp_proto`, `firmware/s3/main/cp_config.c`, шагающая модель руля
`components/cp_control/host/sim_plant.c`). Склейка повторяет `cp_control_task.c` и `cp_link.c`: порядок такта,
очередь приёма 16 кадров, очередь передачи, общий SEQ, idle-flush парсера через 5 мс, INFO при старте (до BOOT),
LOG-кадры, телеметрия, события. Вместо UART — псевдотерминал (`/dev/pts/N`), его путь печатается первой строкой.
Настоящий `cpctl` (классы `Link`, `open_session`, сценарии и командная строка) подключается к нему как к
последовательному порту.

## Что это доказывает

- кодек C и кодек Python понимают друг друга на всех типах кадров, SEQ/CRC/ACK/NACK сходятся;
- ожидания `cpctl` (ожидание взвода ESC, калибровка, `drive`, STOP, потеря/возврат heartbeat, NACK, батареи,
  отказы руля) совпадают с реальным поведением `cp_control`, а не с догадками `FakeS3`;
- сценарии `cpctl test hb-loss | arming | steer-accuracy | steer-cycles | battery | soak` проходят и дают PASS;
- расхождения между `cpctl` и C-кодом видны как `xfail` с причиной (сейчас два, см. вывод `pytest -rx`).

## Чего это не доказывает

- Время здесь — симуляция на хосте: процесс Linux с тактом 200 Гц (`CLOCK_MONOTONIC`), планировщик ОС вместо FreeRTOS,
  pty вместо UART/USB-UART. Задержка остановки по heartbeat, джиттер такта и пр. **не** являются цифрами ESP32.
- Нет ESC, мотора, настоящего АЦП, NVS (калибровка «сохранена» условно), сбоев питания и электрических помех.
- Модель руля — `sim_plant.c`, не реальная серва. Напряжения батарей постоянные.
- Критерии этапа 1 на железе всё равно нужно мерить `cpctl test ...` с машинкой.

## Команды

Нужны: `gcc`/`cc` с ASan/UBSan, `cmake` ≥ 3.16, `python3` ≥ 3.10, `pip install pyserial pytest`. Из корня репозитория:

```bash
python -m pytest tests/integration -v -rx          # соберёт virtual_s3 в tests/integration/build и прогонит всё (~3 мин)
```

Вручную:

```bash
cmake -S tests/integration -B tests/integration/build && cmake --build tests/integration/build
tests/integration/build/virtual_s3 --help
PORT=$(...)  # первая строка stdout virtual_s3
tests/integration/build/virtual_s3 &            # напечатает /dev/pts/N
PYTHONPATH=tools/cpctl python -m cpctl --port /dev/pts/N info
```

Параметры `virtual_s3`: `--drive-mv`, `--logic-mv` (напряжения), `--jam` (заклинить руль), `--wire-broken`,
`--no-calibration`, `--polarity -1`, `--boot-delay-ms`, `--telemetry-ms`, `--trace файл` (метки времени «правды»
в `CLOCK_MONOTONIC`), `--overrun-ms`. Команды в stdin: `drive-mv N`, `logic-mv N`, `jam 0|1`, `wire-broken 0|1`,
`reboot`, `stats`, `quit`. Переменная `VIRTUAL_S3=/путь/к/бинарнику` пропускает сборку.
На платформах без POSIX pty тесты пропускаются с пояснением.
