# Firmware // ESP32-C3 Digital Keychain (PlatformIO)

Прошивка на базе **Arduino framework** для **ESP32-C3 SuperMini** с дисплеем **GC9A01 (240×240)** и встроенным веб-сервером на **LittleFS**.

---

## Сборка и прошивка (PlatformIO)

1. Откройте папку `firmware/` в **VS Code** с установленным расширением **PlatformIO IDE**.
2. Подключите плату ESP32-C3 по USB-C.
3. Выполните **два обязательных шага** во вкладке PlatformIO:
   * **Project Tasks → Build & Upload** — компиляция и прошивка основного кода (`src/`).
   * **Project Tasks → Platform → Upload Filesystem Image** — загрузка веб-интерфейса и JS-библиотек (`data/`) в раздел LittleFS.

> ⚠️ Без выполнения **Upload Filesystem Image** точка доступа запустится, но при открытии `192.168.4.1` вместо интерфейса отобразится заглушка `ESP32 ALIVE BUT NO HTML FILE`.

---

## Параметры сборки и память (`platformio.ini`)

* **Платформа:** `espressif32@6.5.0` (`esp32-c3-devkitm-1`)
* **Частота CPU / Flash:** `160 MHz` / `80 MHz DIO`
* **Шина дисплея:** `SPI @ 80 MHz` (`TFT_eSPI`, конфигурация передаётся через `build_flags`)
* **Таблица разделов (`default_littlefs.csv`):** 4 МБ Flash распределены между прошивкой (~1.3 МБ) и разделом данных **LittleFS (~2.75 МБ)**, что позволяет хранить тяжёлые GIF-файлы до ~2 МБ.

---

## Архитектура проекта

```text
firmware/
├── data/                        # Образ файловой системы LittleFS
│   ├── index.html               # Оффлайн веб-интерфейс (конвертер GIF + управление слотами)
│   ├── omggif.min.js            # Декодер кадров GIF в браузере
│   └── gifshot.min.js           # Энкодер GIF89a 240x240 в браузере
├── src/
│   ├── config.h                 # Пины, тайминги кнопки, пороги АКБ и настройки Wi-Fi AP
│   ├── main.cpp                 # Конечный автомат (FSM), обработчик кнопки, NVS и режимы сна
│   ├── display_player.cpp/.h    # Драйвер GC9A01, полнокадровый буфер RAM (112.5 KB), QR и HUD
│   ├── battery.cpp/.h           # Фильтр АЦП (Q10), детектор USB SOF, защита от переразряда
│   └── web_portal.cpp/.h        # SoftAP, Captive Portal, потоковая загрузка файлов в LittleFS
├── default_littlefs.csv         # Кастомная таблица разделов под увеличенный LittleFS
└── platformio.ini               # Конфигурация среды и флаги TFT_eSPI
```

---

## HTTP API веб-портала (`192.168.4.1`)

| Метод | Эндпоинт | Описание |
| :--- | :--- | :--- |
| `GET` | `/` | Отдача `index.html` (или `index.html.gz`) из LittleFS |
| `GET` | `/api/status` | JSON со статусом: `vbat_mv`, `percent`, `slot`, `free_bytes`, `total_bytes`, `charging` |
| `POST` | `/api/select?slot=1..4` | Переключение активного слота на дисплее |
| `POST` | `/api/upload?slot=1..3` | Потоковая загрузка `.gif` или `.bin` (115 200 байт RGB565) с атомарной заменой |
| `POST` | `/api/delete?slot=1..3` | Очистка файлов выбранного слота |
| `POST` | `/api/exit` | Выключение Wi-Fi портала и возврат к воспроизведению анимации |
