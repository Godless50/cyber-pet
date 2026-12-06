# Исследование платформы ESP32-P4 (JC-ESP32P4-M3 + ESP32-C6)

Дата исследования: 2026-11-23. Исполнитель: исследовательский агент (веб + локальное дерево ESP-IDF v5.5.1 в /opt/esp/esp-idf).

Метки: **[ПРОВЕРЕНО]** только если я прочитал первичный источник и он это прямо говорит (ключевая цитата приведена); **[НЕ ПРОВЕРЕНО]** — вывод/слух/косвенный источник; **[ОТКРЫТО]** — ответа не нашёл.

Общее замечание об источниках. Схема платы получена не со страницы производителя, а из «неофициального» GitHub-репозитория p1ngb4ck/unofficial_guition_esp32p4_repo. Его README говорит: «contains files provided by Guition (from their .zip-files) with kind allowance to be put on git». Это зеркало файлов Guition (схемы PNG, спецификация PDF, пример ESPHome YAML). Страницу товара AliExpress (https://www.aliexpress.com/item/1005009511796128.html, ссылка со страницы ESPHome) я не читал.

---

## 1. Плата JC-ESP32P4-M3 (Guition / JC)

### Короткий ответ

- Модуль и плата: JC-ESP32P4-M3 (модуль) на плате «JC-ESP32P4-M3-DEV», 92 x 62 мм. На шильде модуля читается «SOC: ESP32P4NRW32, Memory: 32M PSRAM, Flash: 16M, WiFi: ESP32-C6».
- Разъём камеры: **15-контактный FPC, 2 линии MIPI-CSI**. Его распиновка (GND, D0N, D0P, GND, D1N, D1P, GND, CLKN, CLKP, GND, IO0, IO1, SCL, SDA, 3V3) совпадает с 15-контактным разъёмом камер Raspberry Pi (Pi Zero / Pi 5 style, шаг 1,0 мм). Шаг я по схеме не подтвердил. Это **не** 22-контактный разъём Pi 5/CM.
- Звук: кодек **ES8311** (I2S + I2C), усилитель **NS4150** (управление PA_CTRL = GPIO53), микрофон **один**, аналоговый MEMS **MSM381A3729H9CP** на АЦП ES8311. ES7210 на плате нет.
- Свободные GPIO: 11, все выведены на 26-контактную гребёнку JP1.
- C6 подключён по SDIO к P4, пины известны (ниже). C6 программируется через гребёнку JP1 (C6_U0RXD/U0TXD/IO9/CHIP_PU выведены).
- Ревизия кристалла P4: **[ОТКРЫТО]**. Из документов платы не следует. Определяется командой `esptool chip_id` на живой плате. От ревизии зависит выбор версии ESP-IDF (см. п. 5, это важное ограничение).

### Доказательства

**Разъём камеры и микрофон.** [ПРОВЕРЕНО] по схеме `6_MIPI_DSI&MIPI_CSI.png` (репозиторий выше, путь JC-ESP32P4-M3-Dev/schematics/). На схеме раздел «CSI摄像头», разъём J3 «CAMERA», 15 выводов: 1 GND, 2 CSI_A_DATA0_N, 3 CSI_A_DATA0_P, 4 GND, 5 CSI_A_DATA1_N, 6 CSI_A_DATA1_P, 7 GND, 8 CSI_A_CLK_N, 9 CSI_A_CLK_P, 10 GND, 11 CSI_IO0 (подтяжка 10k к 3V3), 12 CSI_IO1, 13 ES_I2C_SCL, 14 ES_I2C_SDA (подтяжки 2,2k), 15 3V3. Линии XCLK/MCLK на разъёме нет. Рядом разъём DSI J2, тоже 15 контактов, 2 линии. Там же: «MIC1 MSM381A3729H9CP», сигналы ADC_MIC1_P/N, раздел «ADC&AEC».

Вывод о совместимости с Raspberry Pi 15-pin по порядку выводов — моё сопоставление с известной распиновкой камер Pi, **[НЕ ПРОВЕРЕНО]** (распиновку Pi я не читал в этой сессии). Шаг контактов в спецификации не указан, по фото два FPC-разъёма стоят рядом (CSI и DSI).

**Какие камеры поддерживает программный стек.** [ПРОВЕРЕНО] README esp_cam_sensor (https://raw.githubusercontent.com/espressif/esp-video-components/master/esp_cam_sensor/README.md): в таблице «Supported Camera Sensors» с интерфейсом MIPI есть OV5647 («MIPI & DVP», примечание «It has already been discontinued; the sensitivity in non-binning mode is relatively low, resulting in significant noise in low-light conditions»), OV5640 («MIPI & DVP»), OV5645 (MIPI), SC2336 («MIPI & DVP», 1920 x 1080), SC202CS(SC2356) (MIPI, 1600 x 1200), а также GC2053, GC2145, OS02N10 и др. Версия компонента в репозитории: 2.7.0 (idf_component.yml). OV2640 — только DVP, к этой плате не подойдёт (подтверждает спец. раздел 7.1).
Какие именно модули с шлейфом реально проверены **на этой плате** — **[ОТКРЫТО]**: подтверждений от владельцев плат не нашёл. Для модулей без собственного генератора тактов важно, что на разъёме нет XCLK (выше); камеры формата Raspberry Pi обычно имеют свой генератор — [НЕ ПРОВЕРЕНО]. Для SC2336-модулей под P4 нужно смотреть схему конкретного модуля.

**Кодек/усилитель/порты.** [ПРОВЕРЕНО] схемы `3_8311&TFCARD.png` (U1 «ES8311», сети ES_I2C_SDA/SCL, CODEC_I2S0_MCLK/SCLK/LRCK/DSDIN, выход ASDOUT на сеть ES7210_SDOUT, OUT P/N) и `1_PWR&SPEAKER.png` (U2 «NS4150», вход PA_INL±, вывод STD = PA_CTRL, выход SPEAKER_P/N на CN1 с двумя контактами; питание VOUT-BAT). Сеть «ES7210_SDOUT» — только имя сети на ASDOUT кодека, микросхемы ES7210 на схемах нет. Пины I2S и I2C: [ПРОВЕРЕНО] по `4_ESP32P4.png`: CODEC_I2S0_DSDIN = GPIO9, ES7210_SDOUT = GPIO48 (по схеме P4; пример ESPHome использует для входа данных GPIO11), CODEC_I2S0_MCLK = GPIO13, SCLK = GPIO12, LRCK = GPIO10; ES_I2C_SDA/SCL = GPIO7/GPIO8. В YAML-примере (https://cdn.jsdelivr.net/gh/p1ngb4ck/unofficial_guition_esp32p4_repo@main/JC-ESP32P4-M3-Dev/esphome_yaml_example/JC-ESP32-P4.M3-Dev.yaml): `address: 0x18`, `i2s_lrclk_pin: GPIO10`, `i2s_bclk_pin: GPIO12`, `i2s_mclk_pin: GPIO13`, `i2s_din_pin: GPIO11`, `i2s_dout_pin: GPIO9`, `GPIO53 #PA-CTRL`. Внимание: у меня расхождение между схемой (ES7210_SDOUT на GPIO48 в таблице имён) и YAML (DIN = GPIO11); трассировку между ASDOUT кодека и GPIO11/48 я однозначно не прочитал. Перед разводкой проверить мультиметром или по полному PDF схемы. Для DSDIN/DOUT направление в YAML: dout GPIO9 к динамику. YAML в репозитории — пример для варианта с 10.1" дисплеем (имя esp32-tab10-dev), то есть это пример, а не «паспорт» платы.

**Свободные GPIO.** [ПРОВЕРЕНО] схема `2_EXPAND_IO&BAT.png`, разъём JP1 (26 контактов): GPIO1, GPIO2, GPIO3, GPIO4, GPIO5, GPIO20, GPIO32, GPIO33, GPIO45, GPIO46, GPIO47, плюс ES_I2C_SDA/SCL (общая с кодеком/камерой шина GPIO7/8), питание 3V3 и 5V, GND, и четыре линии C6 (C6_U0RXD, C6_U0TXD, C6_IO9, C6_CHIP_PU). Это 11 GPIO, что совпадает со словами ESPHome «11 accessible unused programmable GPIOs». Оговорка: GPIO45 на схеме также числится как управляющий для питания SD (R10 «NC», то есть не установлен); GPIO20 на P4 схеме подписан «TOUCH_INT/GPIO20» (сенсорный FPC), т.е. возможен конфликт, если подключать сенсорный дисплей. Для проекта (UART 921600 до S3, 2 x INMP441 на I2S, HC-SR04 и т.д.) 11 пинов в обрез: стоит заранее раскидать.

**SD.** [ПРОВЕРЕНО] `3_8311&TFCARD.png` (слот TF, линии SD_DATA0..3, SD_CLK, SD_CMD, питание TF_VCC через ключ Q1 A03401) и страница ESPHome: «SDIO 3.0 TF card slot».

**Как подключён C6.** [ПРОВЕРЕНО] https://devices.esphome.io/devices/guition-esp32-p4-m3-dev/ (раздел «ESP32 Hosted»): таблица: Reset GPIO54, CMD GPIO19, CLK GPIO18, D0 GPIO14, D1 GPIO15, D2 GPIO16, D3 GPIO17, плюс блок конфигурации `esp32_hosted: variant: ESP32C6 ... active_high: true`. На схеме `4_ESP32P4.png` видны сети C6_CHIP_PU у GPIO54. На той же странице: «The ESP32-C6 coprocessor enables Bluetooth proxy functionality - could require a C6 firmware update to work» (то есть прошивка C6 из коробки может не поддерживать BLE).

**USB.** [ПРОВЕРЕНО] `5_USB&485.png`: три Type-C: USB1 «USB-TTL» (CH340C, программирование/UART0), USB2 «Full Speed USB» (USB1P1_P/N, на P4 GPIO через сеть USB1P1), USB3 «High speed USB» (ESP_USB_P/N). Страница ESPHome: «USB 2.0 OTG High-Speed Host Controller Port (Type-C)», «USB 1.1 OTG Full-Speed ... (Type-C)».

**Прочее на плате (полезно для спецификации).** [ПРОВЕРЕНО] схемы/ESPHome: Ethernet 100M (IP101, MDC GPIO31, MDIO GPIO52, питание GPIO51, тактирование GPIO50), RS485 (MAX485) и UART MX1.25, I2C HS1.0, FPC 0,5 мм 6 контактов под тач, разъём аккумулятора с зарядкой/повышайкой **IP5306** (`2_EXPAND_IO&BAT.png`, U5 IP5306, разъём BAT, 5V), стабилизатор 3V3 TLV62569, питание платы 5 В.

**Ревизия чипа.** Нигде в документах Guition не нашёл. [ОТКРЫТО].

### Уверенность
Высокая по распиновке (читал схемы) и разъёмам; средняя по совместимости с Pi-камерами (шаг и сами модули не проверены); низкая по рабочим камерам именно на этой плате.

### Что неизвестно
Шаг FPC (ожидаемо 1,0 мм); реально проверенные камеры на плате; ревизия P4; точная связь ASDOUT с GPIO11/48; страница товара и производителя (не читал; ссылка только на AliExpress); есть ли у C6 из коробки прошивка ESP-Hosted и какой версии.

---

## 2. Wi-Fi и BLE на P4 через C6: esp_hosted / esp_wifi_remote

### Короткий ответ

- Wi-Fi через C6 по SDIO: штатное, поддерживаемое Espressif решение (esp_wifi_remote поверх esp_hosted). SDIO пары P4+C6 — «демонстрационная» конфигурация самого esp-hosted-mcu.
- BLE: NimBLE на P4 + контроллер на C6 + HCI поверх канала esp_hosted — **документированный и поддерживаемый путь** (в репозитории есть примеры `bleprph_*`, `bleprph_wifi_coex` для хоста P4).
- Прямого официального подтверждения «wifi_prov_mgr / network_provisioning со scheme_ble работает на P4+C6» я не нашёл. Есть исходные признаки совместимости и один независимый проект с BLE-провиженингом на P4+C6 (без указания версий).
- Прошивка C6 («slave») нужна: на C6 должен работать ESP-Hosted co-processor firmware той же линейки, что и хост. Из коробки версия неизвестна, и по двум независимым сообщениям может потребоваться обновление.

### Доказательства

**Состояние компонентов.**
- [ПРОВЕРЕНО] https://raw.githubusercontent.com/espressif/esp-hosted-mcu/main/idf_component.yml: `name: "esp_hosted"`, `version: "3.1.0"`, зависимость `idf: version: ">=5.5"`. README (https://raw.githubusercontent.com/espressif/esp-hosted-mcu/main/README.md), раздел MCU host: «The following guide demonstrates an **ESP32-P4** host with an **ESP32-C6** co-processor», шины «SDIO | SPI Full-Duplex | SPI Half-Duplex | UART». Раздел 6: «Always use the latest release for new designs»; ветка 2.x в режиме поддержки с «Jul 2026 – Jan 2027 ... Bug and compatibility fixes».
- [ПРОВЕРЕНО] https://raw.githubusercontent.com/espressif/esp-wifi-remote/main/components/esp_wifi_remote/idf_component.yml (main): `version: 1.6.5`, `idf: '>=5.3'`, `espressif/esp_hosted: version: '>=2.11'` для `esp32p4`. CHANGELOG: 1.6.3 «Restrict esp-hosted to <v3.0 versions», 1.6.4 «Revert esp-hosted restriction (~v3.0)» и «ci: use esp_hosted wifi/sta/cp example (slave dropped in v3.x)». Это значит: у esp_hosted 3.x проект C6 теперь `cp/` внутри примеров, а не прежний `slave/`.
- [ПРОВЕРЕНО] локально /opt/esp/esp-idf/examples/wifi/getting_started/station/main/idf_component.yml (v5.5.1): `espressif/esp_wifi_remote: version: ">=0.10,<2.0"` и `espressif/esp_hosted: version: "~2"` с `rules: - if: "target in [esp32p4, esp32h2]"`. То есть IDF v5.5.1 из коробки тянет esp_hosted 2.x. Указание ESP-IDF: docs/en/api-guides/wifi-expansion.rst — «using Wi-Fi expansion... esp_wifi_remote».
- Версии именно «опубликованных в реестре» я не смог открыть (components.espressif.com отвечает 302, страницу не читал). Версии выше взяты из ветки main репозиториев, а не из реестра: возможна разница с последним релизом. [НЕ ПРОВЕРЕНО] какая версия esp_hosted сейчас самая новая в реестре.

**BLE (NimBLE поверх HCI esp_hosted).**
- [ПРОВЕРЕНО] https://raw.githubusercontent.com/espressif/esp-hosted-mcu/main/docs/features/bluetooth.md: таблица «Host support: MCU host — Yes». «**NimBLE** (`esp-nimble`) — BLE only ... recommended for BLE-only use cases.» «**Hosted-HCI** (the default, over the existing SPI/SDIO link)». Конфиг: `CONFIG_ESP_HOSTED_HOST_FEAT_BT=y`, `CONFIG_BT_NIMBLE_ENABLED=y`, вызов `esp_hosted_bt_host_stack_setup()` до инициализации стека (`nimble_port_init()`). Про BLE TX power: «On a host without its own BT controller (for example ESP32-P4), ESP-Hosted gives the IDF functions esp_ble_tx_power_set/get()».
- [ПРОВЕРЕНО] https://raw.githubusercontent.com/espressif/esp-hosted-mcu/main/examples/bluetooth/esp_hosted_nimble/bleprph_wifi_coex/README.md: «Wi-Fi STA + BLE peripheral running concurrently, both radios on the same co-processor», Supported Host Devices: «ESP32-P4 ... Yes», C6 в таблице сопроцессоров «Wi-Fi + BLE: Yes».
- [ПРОВЕРЕНО] локально /opt/esp/esp-idf/components/bt/Kconfig (v5.5.1): `BT_CONTROLLER_ENABLED depends on SOC_BT_SUPPORTED`, есть `BT_CONTROLLER_DISABLED` («Bluetooth Host only usecases»). То есть стек BT на P4 включается без собственного контроллера, что и нужно для hosted-HCI.
- Ограничение: на C6 BLE-контроллер только BLE (Classic BT нет) — [ПРОВЕРЕНО] в bluetooth.md: «Classic Bluetooth requires an ESP32 or ESP32-S31 co-processor. All other ESP chips provide BLE only.» Для проекта (BLE provisioning) это не проблема.

**BLE Wi-Fi provisioning на P4+C6.**
- Исходный код (косвенное свидетельство, не тест): локальный /opt/esp/esp-idf/components/wifi_provisioning/CMakeLists.txt (v5.5.1): компонент собирается при `CONFIG_ESP_WIFI_ENABLED` **или** `CONFIG_ESP_HOST_WIFI_ENABLED`; комментарий «implementation supported optionally in a managed component esp_wifi_remote»; `scheme_ble.c` собирается при `CONFIG_BT_ENABLED` и `BT_BLUEDROID_ENABLED/BT_NIMBLE_ENABLED`. В новом компоненте network_provisioning (https://raw.githubusercontent.com/espressif/idf-extra-components/master/network_provisioning/CMakeLists.txt) явно: `if((CONFIG_ESP_WIFI_ENABLED OR CONFIG_ESP_WIFI_REMOTE_ENABLED) AND CONFIG_ESP_WIFI_SOFTAP_SUPPORT)` и тот же `scheme_ble` при `CONFIG_BT_ENABLED`. Значит, код провиженинга знает про remote Wi-Fi. [ПРОВЕРЕНО] как факт кода, но не как факт «проверено на железе».
- Официальные примеры **не** заявляют P4: локальный /opt/esp/esp-idf/examples/provisioning/wifi_prov_mgr/README.md (v5.5.1) — таблица Supported Targets: ESP32, C2, C3, C5, C6, C61, S2, S3 (P4 отсутствует). Пример нового компонента (https://raw.githubusercontent.com/espressif/idf-extra-components/master/network_provisioning/examples/wifi_prov/README.md): ESP32, C2, C3, C6, S2, S3 (P4 отсутствует). Т.е. **официального теста/заявления для P4 нет** — [ОТКРЫТО] на уровне Espressif.
- Независимое свидетельство (третья сторона): GitHub PR https://github.com/Bucknalla/esp32p4-lora/pull/9 (прочитано через WebFetch): «NimBLE on the P4; the C6 is the BLE controller (HCI over the ESP-Hosted SDIO link)», «Espressif's provisioning protocol (security 1, no PoP) with our own handlers», «app showed success, BLE closed 30 s later»; автор протестировал на одной плате с iPhone-приложением. Версии IDF/esp_hosted/прошивки C6 в PR **не указаны**, `wifi_prov_mgr` по имени не упоминается. Это подтверждает осуществимость, но не даёт готовой «минимальной версии». [НЕ ПРОВЕРЕНО] как воспроизводимый результат.
- Важное изменение: в ESP-IDF v6.0 `wifi_provisioning` вынесен во внешний компонент `network_provisioning` ([ПРОВЕРЕНО] https://github.com/espressif/esp-idf/releases/tag/v6.0, раздел Breaking changes: «`wifi_provisioning` became the external `network_provisioning` component»; compat: https://raw.githubusercontent.com/espressif/esp-idf/release/v6.0/docs/en/api-reference/provisioning/index.rst «Code examples ... are provided in the network_provisioning component»). Версия компонента: 1.4.0 (CHANGELOG от 14 октября 2026), `idf: ">=5.1"`. До v5.5.x включительно используется встроенный `wifi_provisioning`.

**Минимальные версии.** Что можно утверждать по источникам:
- esp_wifi_remote main: ESP-IDF >= 5.3; esp_hosted main: ESP-IDF >= 5.5 (оба [ПРОВЕРЕНО], см. выше).
- Минимальная версия ESP-IDF, на которой BLE-провиженинг на P4+C6 проверен, **не найдена**. [ОТКРЫТО].

**Нужна ли прошивка C6.**
- [ПРОВЕРЕНО] https://raw.githubusercontent.com/espressif/esp-hosted-mcu/main/docs/getting-started-mcu.md: «You build and flash **two firmware images** ... the co-processor (`cp/`) and the host». Troubleshooting (docs/troubleshooting.md): «When switching Hosted versions, use the **same** version for master and slave. Implementation changes can make mismatched master/slave versions incompatible.»
- Проект C6: `examples/wifi/sta/cp` (для Wi-Fi), для Wi-Fi + BLE — прошивка с hosted-HCI (`wifi_hosted_hci` по README bleprph_wifi_coex). Для BLE+Wi-Fi вместе в проекте C6 нужен соответствующий режим.
- Обновление C6 по воздуху: в README esp-hosted-mcu перечислен пример «Coprocessor OTA — update co-processor firmware over-the-air» ([ПРОВЕРЕНО] как пункт README; страницу примера не открывал). ESPHome-описание платы: компонент `esp32_hosted` с `update` и `network_adapter.bin`, «The component automatically detects the current firmware version and compares it to the embedded version».
- Провод к C6 для прошивки есть: на JP1 выведены C6_U0RXD/C6_U0TXD/C6_IO9/C6_CHIP_PU ([ПРОВЕРЕНО] схема `2_EXPAND_IO&BAT.png`), то есть C6 можно прошить внешним USB-UART с удержанием IO9 при сбросе.
- Сообщения о том, что прошивка из коробки старая: ESPHome «could require a C6 firmware update to work»; PR https://github.com/giltal/ESP32_P4_Launcher/pull/20 (другая плата, Waveshare): «BLE needs the release's C6 firmware (2.12.13 ...); with the module's own C6 firmware available() is false after about 5 s and Wi-Fi is unaffected». [НЕ ПРОВЕРЕНО] для JC-платы: вывод — Wi-Fi может работать со старой прошивкой C6, а BLE нет, пока C6 не обновлён.

### Уверенность
Wi-Fi и BLE по hosted: высокая (документация и примеры). Провиженинг BLE на P4: средняя («должно работать», один независимый проект, нет официального теста). Версии, при которых проверено: низкая.

### Что неизвестно
Актуальная опубликованная версия esp_hosted и совместимая версия прошивки C6; что прошито в C6 на конкретной плате; воспроизводимость provisioning на P4 на ESP-IDF 5.5.x и 6.x; потребуется ли ручная правка сборки (`CONFIG_BT_*`, порядок вызова `esp_hosted_bt_host_stack_setup()` перед запуском менеджера провиженинга — это моё предположение, [НЕ ПРОВЕРЕНО]).

---

## 3. ESP-SR на ESP32-P4

### Короткий ответ

- WakeNet на P4 поддерживается. В ESP-SR 2.6.2 есть WakeNet9/9l/10 и готовая русская модель **`wn10_ru_privetesp`** («Привет ESP»).
- Распознавание русских команд (MultiNet) **нет**: для P4 доступны только китайский и английский (mn7_cn, mn7_en).
- Собственное слово пробуждения: платная разовая кастомизация у Espressif (TTS-only / краудсорс / ваш корпус) — лицензионных отчислений нет. Бесплатных свободных инструментов в основной документации не найдено.
- AFE с двумя микрофонами (формат MMNR: 2 микрофона + опорный канал) поддерживается на P4. Определение направления (DOA, Capon/MVDR) есть для P4: 2–8 микрофонов, шаг угла 10 градусов.

### Доказательства

- [ПРОВЕРЕНО] https://raw.githubusercontent.com/espressif/esp-sr/master/idf_component.yml: `version: "2.6.2"`, `idf: ">=5.0"`, `espressif/esp-dl: "3.3.13"`.
- [ПРОВЕРЕНО] README esp-sr (https://raw.githubusercontent.com/espressif/esp-sr/master/README.md): таблица Wake Word Engine включает ESP32-P4; новость «[2026/9/30]: WakeNet10 now supports Chinese, English, Japanese, French, German, Spanish, Portuguese, and Russian»; таблица моделей: «Привет ESP | | wn10_ru_privetesp». Список https://raw.githubusercontent.com/espressif/esp-sr/master/wakeword_list.md содержит `| privetespru | wn10_ru_privetesp |` и заметку: «Most wake word models are automatically generated and tested using the TTS pipeline. Their generalization performance cannot be fully guaranteed. Evaluate each model thoroughly in its intended environment before commercial use.» Качество русской модели на реальных голосах (в том числе детей) **не проверено**.
- Нюанс по поддержке P4 для WakeNet10: README перечисляет P4 в таблице целей Wake Word Engine, а бенчмарк (https://raw.githubusercontent.com/espressif/esp-sr/master/docs/en/benchmark/README.rst, блок esp32p4) содержит строку «Quantised WakeNet10 @ 3 channel — 16 KB RAM, 523 KB PSRAM, 4.1 ms на кадр 32 мс, CPU 14.1% (1 ядро)» и WakeNet9 @ 2 channel: 2,6 мс, 324 KB PSRAM. [ПРОВЕРЕНО] как строки бенчмарка. Сборка именно `wn10_ru_privetesp` на P4 не запускалась (не тестировал).
- MultiNet: README: таблица «ESP32-P4/ESP32-S31: Chinese mn7_cn; English mn7_en». «MultiNet supports up to 300 Chinese or English speech commands». В mn.rst слова «Russian» нет. [ПРОВЕРЕНО]. Ресурсы на P4 по бенчмарку: MultiNet 7 — 18 KB RAM, 2920 KB PSRAM, 8 мс на кадр 32 мс.
- Кастомное слово: [ПРОВЕРЕНО] https://raw.githubusercontent.com/espressif/esp-sr/master/docs/en/wake_word_engine/ESP_Wake_Words_Customization.rst: «Espressif charges **only a one-time customization fee**. No license fee is charged based on the number of devices or the period of use»; три способа (только TTS-образцы; краудсорс ~500 дикторов + TTS; корпус заказчика не менее 20 000 записей, 2–3 недели обучения); «up to 5 wake words are supported by each WakeNet model»; цена по запросу sales@espressif.com. В README: «Training Wake Words by TTS sample (https://github.com/espressif/esp-sr/issues/88)» — это issue с описанием процесса, **его содержимое я не читал** [НЕ ПРОВЕРЕНО]. Новость «[2026/04/23]: TTS Pipeline V3 now supports wake word training for Chinese, English, Japanese, and French. Planned support includes ... Russian» — устаревшая по сравнению с запиской 2026/9/30.
- AFE: [ПРОВЕРЕНО] README: «Audio Front End ... Supported Targets ... ESP32-P4», «Our two-mic Audio Front-End (AFE) have been qualified as a “Software Audio Front-End Solution” for Amazon Alexa Built-in devices». afe.rst: формат ввода `"MMNR"` = «microphone channel, microphone channel, unused channel, and playback reference channel»; бенчмарк P4 включает «MMNR, SR, LOW_COST: AEC -> SE(BSS) -> VAD(vadnet1_medium) -> WakeNet».
- DOA: [ПРОВЕРЕНО] https://raw.githubusercontent.com/espressif/esp-sr/master/docs/en/direction_of_arrival/README.rst: «The embedded DOA module ... is supported on ESP32-P4 and ESP32-S31»; «Arbitrary microphone array geometry: any array shape with 2 to 8 microphones»; «Angle resolution: 10 degrees (36 candidate angles)»; «Frame size: 128 samples per channel at 16 kHz (8 ms per frame)»; заголовок `include/esp32p4/esp_doa_capon_embedded.h`; функция `esp_doa_capon_embedded_process(doa, audio_frame, vad)` возвращает угол 0–360; ресурсы на P4 (4 микрофона): 57 KB внутренней RAM + 149 KB PSRAM, 0,65 мс на кадр 8 мс (CPU 8,1%). Точность 100% относится к **симулированной** решётке из 4 микрофонов радиусом 5 см; данных по двум реальным INMP441 нет. Дополнительно есть GSC-beamforming (README: «supported on ESP32-P4 and ESP32-S31»).
- Моё физическое замечание (**[НЕ ПРОВЕРЕНО]**, не из источника): два микрофона на одной линии дают неоднозначность спереди/сзади (определяется только угол в полуплоскости); если нужен полный круг, нужны 3 и более микрофона или иная схема. Для робота с камерой, смотрящей вперёд, достаточно, но нужно решить, как трактовать угол.

### Уверенность
Высокая по наличию моделей, платформ и API; средняя по работе русской модели (автогенерация по TTS); низкая по реальной точности DOA на двух INMP441.

### Что неизвестно
Качество и частота ложных срабатываний `wn10_ru_privetesp` на живой речи; русские команды (нет; нужна своя схема: STT в облаке, как и запланировано в спецификации); цена кастомизации; совместимость I2S-ввода двух INMP441 с форматом каналов AFE (стерео-канал в формате MM плюс опорный сигнал динамика от ES8311, на плате нужен программный/аппаратный loopback для AEC) — не проверено.

---

## 4. ESP-DL / ESP-WHO на P4: лица, голос

### Короткий ответ

- Обнаружение и распознавание лиц на P4 **есть**: модели `human_face_detect` (MSR+MNP двухэтапная, ESPDET_PICO_224/416) и `human_face_recognition` (MFN_S8_V1, MBF_S8_V1). Опубликованы задержки инференса на P4 (не FPS «в кадре»).
- Хранение лиц: база признаков (float-векторы) в файле; варианты хранения: раздел Flash (FATFS/SPIFFS, раздел `storage` 1 МБ), либо SD-карта.
- Распознавание **голоса** на устройстве: **есть** реальная модель Speaker Verification (`sv_tdnn_tiny_3s/6s`) для P4 в ESP-DL, с оговорками (ниже).

### Доказательства

- [ПРОВЕРЕНО] https://raw.githubusercontent.com/espressif/esp-dl/master/models/human_face_detect/README.md: таблица «ESP32-P4 supported» для MSR_S8_V1 + MNP_S8_V1, ESPDET_PICO_224_224_FACE, ESPDET_PICO_416_416_FACE. Задержки на P4 (CPU 400 MHz, PSRAM 250 MHz, int8): `msr_s8_v1_p4` вход 120x160: preprocess 1,2 / model 12,4 / postprocess 0,1 мс; `mnp_s8_v1_p4` 48x48: 0,2 / 2,3 / 0,0 мс; `espdet_pico_224_224_face_s8_p4`: 2,3 / 47,2 / 0,3 мс (mAP50-95 0,504); `espdet_pico_416_416_face_s8_p4`: 6,3 / 176,9 / 0,4 мс (mAP 0,597). Это время инференса одной модели без захвата камеры, ISP, преобразования цвета и отрисовки; «FPS на P4» как сквозная цифра в источнике **не приведена**. Грубая оценка: двухэтапный детектор ~16 мс на кадр без учёта захвата — [НЕ ПРОВЕРЕНО], вывод арифметикой, не измерение.
- [ПРОВЕРЕНО] https://raw.githubusercontent.com/espressif/esp-dl/master/models/human_face_recognition/README.md: P4 «supported» для MFN_S8_V1 и MBF_S8_V1; задержки на P4: `mfn_s8_v1_p4` 112x112: 2,1 / 81,5 / 0,0 мс; `mbf_s8_v1_p4`: 2,1 / 146,2 / 0,0 мс; метрики TAR@FAR=1E-4 на IJB-C: MFN 90,03%, MBF 93,94%. API: `HumanFaceRecognizer("path/to/database")`, `enroll(img, detect_result)`, `recognize(...)`, `delete_feat(index)`, `delete_last_feat()`, `clear_all_feats()`; порог по умолчанию 0,5 (из `human_face_recognition.hpp`, поле `m_thr(0.5)`).
- Хранение: [ПРОВЕРЕНО] README примера https://raw.githubusercontent.com/espressif/esp-who/master/examples/human_face_recognition/README.md (читалось по ссылке на esp-dl) и исходник `dl_recognition_database.cpp` (esp-dl): база пишется обычным файлом (`fopen(m_db_path, "wb")`), в мета-заголовке длина признака `feat_len`, затем для каждой записи `uint16_t id` + `float feat[feat_len]`; в примере `CONFIG_DB_FATFS_FLASH`, `CONFIG_DB_FATFS_SDCARD`, `CONFIG_DB_SPIFFS`, «fatfs_flash and spiffs save features to a 1MB flash partition named `storage`». Длину признака я не читал (по-видимому 512 float, то есть ~2 КБ на лицо) — [НЕ ПРОВЕРЕНО]. Вывод для спецификации: хранить базу на Flash/SD возможно, шифрование Flash/NVS из п. 9.8 спецификации отдельно решать самим.
- ESP-WHO: [ПРОВЕРЕНО] https://raw.githubusercontent.com/espressif/esp-who/master/README.md: заявлена поддержка ESP-IDF 5.4, 5.5, 6.0, 6.1; из плат с P4 — только ESP32-P4-Function-EV-Board. JC-ESP32P4-M3 в списке нет (значит BSP/демо придётся адаптировать самим). В README: «Camera and the deep learning model now runs asynchronously, which achieves higher fps».
- Голос: [ПРОВЕРЕНО] https://raw.githubusercontent.com/espressif/esp-dl/master/models/speaker_verification/README.md: «Speaker Verification Model ... Chip: ESP32-S31, ESP32-P4 supported». Задержки на P4: `sv_tdnn_tiny_3s_p4` preprocess 57,6 / model 93,9 мс; `sv_tdnn_tiny_6s_p4` 112,9 / 180,3 мс. EER после квантования на vox1-O-clean: 4,51% (3 с) и 2,19% (6 с). «Two fixed-length models ... 6-second window and 3-second window». API: `verifier->run(wav, len)` возвращает эмбеддинг, `compute_similarity(a, b)` косинус от -1 до 1; пример (https://raw.githubusercontent.com/espressif/esp-dl/master/examples/speaker_verification/README.md): база дикторов на SPIFFS, порог в логе 0,25, результат SAME/DIFFERENT, ESP-IDF 5.3–5.5 «supported». Вход: «16kHz, mono-channel WAV».
- Что это значит [НЕ ПРОВЕРЕНО]: EER 2–4,5% на английском датасете VoxCeleb1 — это идентификация для удобства («кто говорит»), а не защита; на русской речи, детских голосах и в шуме качество неизвестно; реплика должна быть длиной 3–6 секунд. Для ESP32-S3 в таблице модели нет (только S31 и P4).
- Другие модели для P4 (полезно): YOLO26/COCO detect, pedestrian, hand, cat/dog detect, person ReID, OCR PP-OCRv6 (https://raw.githubusercontent.com/espressif/esp-dl/master/models/README.md).

### Уверенность
Высокая по наличию и задержкам (читал таблицы); низкая по качеству в нашей среде (свет, расстояние, дети, русская речь).

### Что неизвестно
Реальный FPS сквозного конвейера «камера - ISP - детектор - распознавание» на P4; размер записи в базе лиц; поведение при ночном освещении и на подвижной платформе; качество speaker verification на русском языке.

---

## 5. Рекомендуемая версия ESP-IDF для нового проекта на P4

### Короткий ответ (на 2026-11-23)

- Последние стабильные релизы: **v6.1.1** (линейка 6.1), **v6.0.3**, **v5.5.6**. Ветка master уже v6.3-dev. Для P4 все поддерживаются.
- Решающий фактор: **ревизия кристалла P4** (см. п. 1: пока неизвестна). Начиная с v5.5.2 (и в v6.0+) бинарники по умолчанию собираются под P4 ревизии >=3.0 и **не запускаются** на 0.x/1.x; для старых чипов нужен `CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y`.
- Локальное дерево /opt/esp/esp-idf (v5.5.1) подходит только для ревизий до 1.99 и **не поддерживает чипы ревизии 3.x**. Если на платах окажется v3.x, локальное дерево непригодно.
- Моя рекомендация [НЕ ПРОВЕРЕНО как оценка риска]: начать с v5.5.6 (предсказуемо: `wifi_provisioning` в составе IDF, все компоненты стека — esp-sr, esp-dl, esp_hosted, esp-who — заявляют 5.5), перейти на v6.1.1 при необходимости свежих функций. Если важна «самая новая стабильная» — v6.1.1, но тогда провиженинг идёт через внешний компонент `network_provisioning`, и этот путь на P4 не проверен.

### Доказательства

- [ПРОВЕРЕНО] версии из `tools/cmake/version.cmake` веток репозитория (raw.githubusercontent.com/espressif/esp-idf): release/v5.5 = 5.5.6, release/v6.0 = 6.0.3, release/v6.1 = 6.1.1, release/v6.2 = 6.2.0, master = 6.3.0. `git ls-remote --tags` показывает теги до v6.1.1 и v6.3-dev (v6.2 — ветка, тега релиза в списке нет). Файл https://dl.espressif.com/dl/esp-idf/idf_versions.json: `v6.1.1` и `v6.0.3` и `v5.5.6` — `"old": false` (актуальные), `esp32p4` в списке целей всех трёх. Ветка release/v6.2 существует (6.2.0 в version.cmake), но тега релиза v6.2 в списке тегов и записи v6.2 в idf_versions.json я не видел: вероятно, это ещё не опубликованный стабильный релиз [НЕ ПРОВЕРЕНО, вывод по отсутствию].
- [ПРОВЕРЕНО] https://github.com/espressif/esp-idf/releases/tag/v6.1.1: опубликован «16 Nov» (год на странице не указан; версия существует, текущая дата 2026-11-23, по контексту 2026); для P4 исправлено: «boot failures for v3.x apps using PSRAM XIP, which occurred when the bootloader was built with v5.5.2 to v5.5.4» и устаревшие данные L1-кэша после ремапа загрузчика; breaking: «Key Manager removed on ESP32-C5, ESP32-P4, and ESP32-S31». Вывод [НЕ ПРОВЕРЕНО]: на чипах v3.x не брать v5.5.2–v5.5.4, брать 5.5.6 или 6.1.1.
- [ПРОВЕРЕНО] https://github.com/espressif/esp-idf/releases/tag/v6.1 (27 Aug): «the default revision changed to v3.0 ... Add CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y»; «ECDSA Secure Boot V2 disabled on ESP32-H2, ESP32-C5, and ESP32-P4 due to a vulnerability»; MQTT уехал в компонент менеджера.
- [ПРОВЕРЕНО] https://github.com/espressif/esp-idf/releases/tag/v6.0 (20 Mar): «Adds support for ESP32-P4 Version 3 silicon», «`wifi_provisioning` became the external `network_provisioning` component», Mbed TLS 4.x/PSA, Picolibc по умолчанию, удалены старые драйверы ADC/DAC/I2S/timer/PCNT/MCPWM/RMT (старый API I2S недоступен), BluFi: «the protocol version changed», номера каналов touch на P4 изменены.
- [ПРОВЕРЕНО] Kconfig `Kconfig.hw_support` P4 по тегам: v5.5.1 — максимум ревизии 1.99, нет `SELECTS_REV_LESS_V3`; v5.5.2 — появляется `SELECTS_REV_LESS_V3`, значение по умолчанию v3.0 (300; max 399); v5.5.3, v5.5.4, v6.0, v6.0.1 — по умолчанию v3.1 (301); ветки v5.5, v6.0, v6.1 — по умолчанию `ESP32P4_REV_MIN_301`, текст: «Revisions higher than 3.0 (included) is not compatible with 0.x and 1.x». Для сравнения COMPATIBILITY.md (v6.1): «ESP32-P4 v1.0, v1.3 Supported since ESP-IDF v5.3».
- [ПРОВЕРЕНО] политика поддержки (SUPPORT_POLICY.md): «Each ESP-IDF major and minor release is supported for 30 months» (12 мес. Service + 18 Maintenance). Точные даты окончания для v5.5/v6.1 в источниках, которые я открыл, не указаны. [НЕ ПРОВЕРЕНО] конкретные даты EOL.
- Совместимость внешних компонентов: esp-who README: IDF 5.4/5.5/6.0/6.1 поддерживаются; esp-sr 2.6.2 `idf >=5.0`; esp_hosted 3.1.0 `idf >=5.5`; esp_wifi_remote 1.6.5 `idf >=5.3`; esp_cam_sensor 2.7.0 и esp_video 2.6.0 (цели esp32p4, esp32s3, ...). [ПРОВЕРЕНО] файлами idf_component.yml.

### Уверенность
Высокая по номерам версий и по ограничению ревизий; средняя по рекомендации «5.5.6 vs 6.1.1» (это моя оценка риска, а не требование документации).

### Что неизвестно
Ревизия P4 на плате; даты EOL веток; актуальная опубликованная версия esp_hosted в реестре; список изменений v5.5.x по P4, кроме найденного (backport v3.x в 5.5.2 и PSRAM XIP).

---

## Рекомендации по изменениям спецификации

1. Раздел 2, строка про JC-ESP32P4-M3: заменить «Статус: ПРОВЕРЕНО по документации» на конкретику. Подтверждено схемой Guition: ES8311 + NS4150, один аналоговый микрофон MSM381A3729H9CP (не «встроенный I2S-микрофон»), 11 GPIO на JP1, C6 по SDIO (GPIO14-19, reset GPIO54), три Type-C, Ethernet IP101, зарядка IP5306 и разъём аккумулятора, слот TF 4-bit.
2. Раздел 7.1: отметить [ПРОВЕРЕНО] 15-контактный CSI на 2 линии с распиновкой в стиле Raspberry Pi (шаг 1,0 мм не проверен, камера без XCLK-линии на разъёме). Драйверы есть для OV5647, SC2336, SC202CS (SC2356), OV5640, OV5645 и др. Пункт «конкретная модель» оставить [ОТКРЫТО] до покупки и проверки; обновить текст про устаревший OV5647 (примечание Espressif о шуме в слабом свете, камера снята с производства).
3. Раздел 7.3 и 14 (способ пробуждения): добавить вариант «ESP-SR WakeNet10 `wn10_ru_privetesp` («Привет ESP»)» как кандидат, [НЕ ПРОВЕРЕНО] качество на реальных голосах. Русских команд MultiNet нет, поэтому команды идут через облачный STT (как и запланировано). Для собственного слова — платная кастомизация у Espressif.
4. Раздел 7.3: два INMP441 добавляют 3 GPIO на I2S и конкурируют за 11 свободных GPIO вместе с HC-SR04, UART на S3 и камерой-серво. Нужна таблица раскладки. Учесть, что на плате уже стоит ES8311 на I2S0; INMP441 нужны на втором порту I2S. DOA на двух микрофонах: 2 микрофона поддерживаются, но неоднозначность перед/зад возможна.
5. Раздел 8.1: заменить «BLE provisioning из ESP-IDF» на «BLE provisioning (протокол Espressif, NimBLE на P4, контроллер на C6 через hosted-HCI)», [ОТКРЫТО] проверка на железе. Зафиксировать, что до ESP-IDF 5.5 компонент `wifi_provisioning` встроен, с 6.0 — внешний `network_provisioning`. В этапы добавить «ранний прототип provisioning на P4+C6» как обязательный шаг (этап 0).
6. Раздел 8.1: добавить требование о прошивке C6 (ESP-Hosted co-processor firmware той же версии, что и хост; из коробки версия неизвестна; BLE может не работать до обновления; прошивка через JP1 или OTA).
7. Раздел 9.7: заменить «реализуемость не проверена» на: лицо — ESP-DL `human_face_detect` + `human_face_recognition` для P4 есть (MFN 81,5 мс, MBF 146,2 мс на лицо); голос — `speaker_verification` для P4 есть (EER 2,2–4,5% на VoxCeleb1, окно 3–6 с), качество на русском/детских голосах [ОТКРЫТО]. Хранение: база float-векторов в файле на Flash (раздел 1 МБ) или SD; уточнить, где хранить (вопрос из 9.7 «Flash или карта памяти»).
8. Добавить в раздел «стек» новую строку: версия ESP-IDF (предложение: v5.5.6 или v6.1.1 после проверки ревизии P4) и опцию `CONFIG_ESP32P4_SELECTS_REV_LESS_V3` для чипов v0.x/v1.x.
9. Раздел 14, «Нужна проверка по документации»: убрать «BLE через C6 на P4» и «узнавание лица и голоса на P4» как нерешённые, заменить конкретными пунктами «проверить на железе»: ревизия чипа, версия прошивки C6, BLE-провиженинг, фактический FPS конвейера.

## Вопросы владельцу

1. Выполнить на каждой плате `esptool chip_id` (или `idf.py` с монитором): какая ревизия P4 (v1.0/v1.3 или v3.x)? Это определяет версию ESP-IDF.
2. Какая прошивка на C6 из коробки? (Загрузочный лог P4 при старте hosted или версия, которую сообщает C6.) Есть ли внешний USB-UART для прошивки C6 через JP1?
3. Страница товара JC-ESP32P4-M3 (для подбора камеры): ссылка и фото разъёма CSI. Нужно подтвердить шаг (1,0 мм?) и купить пробный модуль (кандидаты: OV5647 как «Pi Camera v1» или SC2336/SC202CS).
4. Согласны ли добавить второй источник звука: оставить встроенный аналоговый микрофон + ES8311 или ставить два INMP441 (спец. 7.3) — решение влияет на AEC (опорный канал динамика) и расход GPIO.
5. Готовы ли принять русскую модель «Привет ESP» как слово пробуждения (бесплатно, но качество не гарантировано), или нужна платная кастомизация (свой вариант слова)?
6. Допустима ли для гостей/семьи точность speaker verification порядка EER 2–5% (английский датасет), или голосовая идентификация остаётся «приятной опцией» без последствий для безопасности?
7. Версия ESP-IDF: брать 5.5.6 (консервативно) или 6.1.1 (новейший стабильный)? От этого зависит путь provisioning (`wifi_provisioning` против `network_provisioning`).

## Замер владельца: ревизия чипа (24.11.2026)

[ПРОВЕРЕНО] замером на обеих платах (полный вывод есть для первой) JC-ESP32P4-M3-DEV, WebSerial ESPTool через встроенный USB (VID 0x303a, PID 0x1001):

```
Connected to ESP32-P4 (revision 103)
MAC Address: 80:F1:B2:D3:A0:D8
Auto-detected Flash size: 16MB
```

- Ревизия 103 = v1.3, то есть чип младше v3.0.
- Вторая плата: по сообщению владельца тоже revision 103 (вывод esptool не приложен).
- Следствия (по разделам 5 и вопросу про кодеки выше, сами по себе [НЕ ПРОВЕРЕНО] сборкой): ESP-IDF v5.5.1 эту ревизию поддерживает; в v5.5.2+ и v6.x нужна опция `CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y`; возможности, требующие ревизии 3.0 и выше (в отчёте по речи — OPUS в esp_audio_codec), на этой плате недоступны.
