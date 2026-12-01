#include "display_player.h"
#include "config.h"
#include "battery.h"

#include <LittleFS.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <AnimatedGIF.h>
#include <qrcode.h>
#include <driver/ledc.h>
#include <driver/gpio.h>
#define PIN_LCD_BLK 2

// Internal display & GIF decoder instances
static TFT_eSPI    s_tft = TFT_eSPI();
static AnimatedGIF s_gif;
static File        s_gifFile;

// Single line render buffer: 240 pixels * 2 bytes = 480 bytes RAM budget
static uint16_t s_lineBuffer[240];

static bool     s_is_gif_open = false;
static uint32_t s_next_frame_ms = 0;
static uint8_t  s_current_slot = 1;
static uint8_t s_current_brightness_duty = BACKLIGHT_DUTY_PLAYBACK;

static bool     s_osd_active = false;
static uint32_t s_osd_expire_ms = 0;

// ============================================================================
// ANIMATEDGIF LITTLEFS FILE CALLBACKS
// ============================================================================

static void* GIF_open(const char *filename, int32_t *pFileSize) {
    if (s_gifFile) {
        s_gifFile.close();
    }
    s_gifFile = LittleFS.open(filename, "r");
    if (!s_gifFile || s_gifFile.isDirectory()) {
        return NULL;
    }
    *pFileSize = s_gifFile.size();
    return (void*)&s_gifFile;
}

static void GIF_close(void *pHandle) {
    File *f = (File*)pHandle;
    if (f && *f) {
        f->close();
    }
}

static int32_t GIF_read(GIFFILE *pFile, uint8_t *pBuf, int32_t iLen) {
    File *f = (File*)pFile->fHandle;
    if (!f || !(*f)) return 0;
    int32_t bytesRead = f->read(pBuf, iLen);
    pFile->iPos += bytesRead; // ОБЯЗАТЕЛЬНО обновляем смещение!
    return bytesRead;
}

static int32_t GIF_seek(GIFFILE *pFile, int32_t iPosition) {
    File *f = (File*)pFile->fHandle;
    if (!f || !(*f)) return 0;
    f->seek(iPosition, SeekSet);
    pFile->iPos = (int32_t)f->position(); // ОБЯЗАТЕЛЬНО синхронизируем позицию!
    return pFile->iPos;
}

/**
 * Line draw callback: reads palette indices, builds single scanline in s_lineBuffer,
 * and pushes directly to GC9A01/ST7789 display window via SPI.
 */
static void GIF_draw(GIFDRAW *pDraw) {
    if (!pDraw || !pDraw->pPixels || !pDraw->pPalette) return;

    uint8_t *s = pDraw->pPixels;
    uint16_t *pal = pDraw->pPalette;
    int width = pDraw->iWidth;
    int y = pDraw->iY + pDraw->y;
    int x = pDraw->iX;

    // Авто-центрирование гифки по центру круглого экрана 240х240:
    if (pDraw->iWidth < 240) {
        x += (240 - pDraw->iWidth) / 2;
    }
    if (pDraw->iHeight < 240) {
        y += (240 - pDraw->iHeight) / 2;
    }

    if (y < 0 || y >= 240) return;
    if (x < 0) {
        s += -x;
        width += x;
        x = 0;
    }
    if (x + width > 240) {
        width = 240 - x;
    }
    if (width <= 0) return;

    if (pDraw->ucHasTransparency) {
        uint8_t ucTransparent = pDraw->ucTransparent;
        for (int i = 0; i < width; i++) {
            uint8_t c = *s++;
            if (c != ucTransparent) {
                s_lineBuffer[i] = pal[c];
            } else {
                s_lineBuffer[i] = 0x0000;
            }
        }
    } else {
        for (int i = 0; i < width; i++) {
            s_lineBuffer[i] = pal[*s++];
        }
    }

    s_tft.startWrite();
    s_tft.setAddrWindow(x, y, width, 1);
    s_tft.pushColors(s_lineBuffer, width, false);
    s_tft.endWrite();
}

// ============================================================================
// HARDWARE INITIALIZATION & POWER MANAGEMENT
// ============================================================================

void display_set_backlight(uint8_t duty) {
    s_current_brightness_duty = duty;
    ledcWrite(BACKLIGHT_LEDC_CH, duty);
}

void display_init(void) {
    // 1. Сначала запускаем контроллер GC9A01
    s_tft.init();
    s_tft.setRotation(0);
    s_tft.fillScreen(TFT_BLACK);

    // 2. И только ПОСЛЕ этого перехватываем GPIO 2 под аппаратный ШИМ
    ledcSetup(BACKLIGHT_LEDC_CH, BACKLIGHT_LEDC_FREQ, BACKLIGHT_LEDC_RES);
    ledcAttachPin(PIN_LCD_BLK, BACKLIGHT_LEDC_CH);
    display_set_backlight(BACKLIGHT_DUTY_PLAYBACK);

    // 3. Запуск декодера GIF
    s_gif.begin(BIG_ENDIAN_PIXELS);

    display_wake();
}

void display_sleep(void) {
    // Закрываем любые открытые файлы GIF, чтобы освободить дескрипторы для LittleFS
    if (s_is_gif_open) {
        s_gif.close();
        s_is_gif_open = false;
    }
    if (s_gifFile) {
        s_gifFile.close();
    }

    // 1. Отключаем таймер ШИМ от пина подсветки
    ledcDetachPin(PIN_LCD_BLK);

    // 2. Принудительно прижимаем пин к земле (0 Вольт)
    pinMode(PIN_LCD_BLK, OUTPUT);
    digitalWrite(PIN_LCD_BLK, LOW);

    // 3. Аппаратно замораживаем пин в нуле на время сна
    gpio_hold_en((gpio_num_t)PIN_LCD_BLK);

    // 4. Усыпляем матрицу GC9A01
    s_tft.writecommand(0x10); // SLPIN (Sleep In)
    delay(10);
}

void display_wake(void) {
    // 1. Снимаем аппаратную заморозку с пина подсветки
    gpio_hold_dis((gpio_num_t)PIN_LCD_BLK);

    // 2. Будим саму матрицу экрана
    s_tft.writecommand(0x11); // SLPOUT (Sleep Out)
    delay(120);

    // 3. Возвращаем ШИМ на пин и восстанавливаем сохранённую яркость
    ledcAttachPin(PIN_LCD_BLK, BACKLIGHT_LEDC_CH);
    display_set_backlight(s_current_brightness_duty);
}

// ============================================================================
// GIF PLAYBACK FUNCTIONS
// ============================================================================

void display_show_placeholder(uint8_t slot) {
    s_tft.fillScreen(TFT_BLACK);
    s_tft.drawCircle(120, 120, 110, TFT_DARKGREY);
    s_tft.drawCircle(120, 120, 112, TFT_NAVY);

    s_tft.setTextDatum(MC_DATUM);
    s_tft.setTextColor(TFT_CYAN, TFT_BLACK);

    char buf[32];
    snprintf(buf, sizeof(buf), "SLOT 0%d EMPTY", slot);
    s_tft.drawString(buf, 120, 95, 4);

    s_tft.setTextColor(TFT_WHITE, TFT_BLACK);
    s_tft.drawString("HOLD 3s -> WIFI", 120, 130, 2);

    uint16_t mv = battery_get_mv();
    uint8_t  pct = battery_get_percentage();
    snprintf(buf, sizeof(buf), "BAT: %d.%02dV (%d%%)", mv / 1000, (mv % 1000) / 10, pct);
    s_tft.setTextColor(TFT_GREEN, TFT_BLACK);
    s_tft.drawString(buf, 120, 165, 2);
}

void display_open_slot(uint8_t slot) {
    if (s_is_gif_open) {
        s_gif.close();
        s_is_gif_open = false;
    }
    if (s_gifFile) {
        s_gifFile.close();
    }

    s_current_slot = slot;
    if (slot == 4) {
        display_show_system_info();
        return;
    }
    char pathGif[16];
    char pathBin[16];
    snprintf(pathGif, sizeof(pathGif), "/slot%d.gif", slot);
    snprintf(pathBin, sizeof(pathBin), "/slot%d.bin", slot);

    if (LittleFS.exists(pathGif)) {
        s_tft.fillScreen(TFT_BLACK);
        if (s_gif.open(pathGif, GIF_open, GIF_close, GIF_read, GIF_seek, GIF_draw)) {
            s_is_gif_open = true;
            s_next_frame_ms = millis();
            return;
        } else {
            Serial.printf("[DISPLAY] Failed to decode GIF: %s (Error code: %d)\n", pathGif, s_gif.getLastError());
        }
    } else if (LittleFS.exists(pathBin)) {
        File f = LittleFS.open(pathBin, "r");
        if (f) {
            s_tft.fillScreen(TFT_BLACK);
            s_tft.startWrite();
            s_tft.setAddrWindow(0, 0, 240, 240);
            for (int y = 0; y < 240 && f.available() >= 480; y++) {
                f.read((uint8_t*)s_lineBuffer, 480);
                s_tft.pushColors(s_lineBuffer, 240, false);
            }
            s_tft.endWrite();
            f.close();
            return;
        }
    }

    display_show_placeholder(slot);
}

void display_update_playback(void) {
    if (!s_is_gif_open) return;

    uint32_t now = millis();
    if (now >= s_next_frame_ms) {
        int frame_delay_ms = 0;
        // Передаем false, чтобы библиотека не блокировала процессор через delay()
        int res = s_gif.playFrame(false, &frame_delay_ms);

        if (res == 1) {
            // Кадр успешно отрисован, ждем указанную задержку (минимум 30 мс)
            s_next_frame_ms = now + (frame_delay_ms > 0 ? frame_delay_ms : 100);
        } else if (res == 0) {
            // Достигнут конец гифки (последний кадр) — перезапускаем анимацию по кругу!
            s_gif.reset();
            s_next_frame_ms = now + (frame_delay_ms > 0 ? frame_delay_ms : 100);
        } else {
            // Произошла реальная ошибка декодирования
            int err = s_gif.getLastError();
            Serial.printf("[DISPLAY] PlayFrame returned %d, LastError: %d in slot %d\n", res, err, s_current_slot);

            // Если ошибка не критическая, пробуем сбросить на начало вместо удаления
            static uint8_t s_error_count = 0;
            s_error_count++;

            if (s_error_count < 3) {
                s_gif.reset();
                s_next_frame_ms = now + 100;
            } else {
                s_error_count = 0;
                Serial.printf("[DISPLAY] Unrecoverable GIF error. Removing /slot%d.gif\n", s_current_slot);
                s_gif.close();
                s_is_gif_open = false;

                char badPath[16];
                snprintf(badPath, sizeof(badPath), "/slot%d.gif", s_current_slot);
                LittleFS.remove(badPath);

                display_show_placeholder(s_current_slot);
            }
        }
    }
}

// ============================================================================
// QR CODE RENDERING (OPTIMIZED FOR 1.28" ROUND 240x240 DISPLAY)
// ============================================================================

static void render_qr_canvas(const char *payload, const char *title, const char *subtitle, const char *hint) {
    s_tft.fillScreen(TFT_BLACK);

    QRCode qrcode;
    uint8_t qrcodeData[qrcode_getBufferSize(3)];
    qrcode_initText(&qrcode, qrcodeData, 3, 0, payload);

    const int scale = 4; // 29 * 4 = 116px
    const int qrSize = qrcode.size * scale;
    const int startX = (240 - qrSize) / 2;
    const int startY = (240 - qrSize) / 2 - 2;

    // Расширенная белая рамка (тихая зона), чтобы сканеры Pixel и iPhone мгновенно ловили QR
    s_tft.fillRect(startX - 10, startY - 10, qrSize + 20, qrSize + 20, TFT_WHITE);

    // Отрисовка модулей QR
    for (uint8_t y = 0; y < qrcode.size; y++) {
        for (uint8_t x = 0; x < qrcode.size; x++) {
            if (qrcode_getModule(&qrcode, x, y)) {
                s_tft.fillRect(startX + (x * scale), startY + (y * scale), scale, scale, TFT_BLACK);
            }
        }
    }

    // Верхний заголовок
    s_tft.setTextDatum(TC_DATUM);
    s_tft.setTextColor(TFT_CYAN, TFT_BLACK);
    s_tft.drawString(title, 120, 16, 2);

    // Нижняя подпись (Имя сети / IP)
    s_tft.setTextColor(TFT_WHITE, TFT_BLACK);
    s_tft.drawString(subtitle, 120, 186, 2);

    // Подсказка клика (смена QR)
    s_tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
    s_tft.drawString(hint, 120, 204, 1);

    // Подсказка выхода (удержание > 3 сек)
    s_tft.setTextColor(TFT_YELLOW, TFT_BLACK);
    s_tft.drawString("HOLD >3s : EXIT WIFI", 120, 216, 1);
}

void display_show_qr(QrViewMode mode) {
    if (s_is_gif_open) {
        s_gif.close();
        s_is_gif_open = false;
    }
    if (s_gifFile) {
        s_gifFile.close();
    }

    display_set_backlight(BACKLIGHT_DUTY_PORTAL);

    if (mode == QR_MODE_WIFI) {
        // Стандартный формат ZXing (S: идет первым — как в Google Pixel при шеринге Wi-Fi):
        // Добавляем H:false; по стандарту Android ZXing
        const char *wifiPayload = "WIFI:S:" AP_SSID ";T:WPA;P:" AP_PASS ";H:false;;";
        render_qr_canvas(wifiPayload, "1. CONNECT WI-FI", AP_SSID, "CLICK: OPEN SITE QR");
    } else {
        // QR №2: Прямая ссылка для открытия в настоящем Safari / Chrome
        const char *urlPayload = "http://" AP_IP_STR "/";
        render_qr_canvas(urlPayload, "2. OPEN BROWSER", AP_IP_STR, "CLICK: WI-FI QR");
    }
}
// Мягкий неоновый пастельно-розовый цвет в формате RGB565
#define COLOR_PINK  0xFB56 

void display_show_system_info(void) {
    s_tft.fillScreen(TFT_BLACK);
    s_tft.drawCircle(120, 120, 115, TFT_DARKGREY);
    s_tft.drawCircle(120, 120, 113, TFT_CYAN);

    s_tft.setTextDatum(TC_DATUM);
    s_tft.setTextColor(TFT_CYAN, TFT_BLACK);
    s_tft.drawString("SYSTEM INFO", 120, 14, 2);

    // 1. Процент заряда аккумулятора
    uint16_t mv = battery_get_mv();
    uint8_t  pct = battery_get_percentage();
    char buf[32];
    snprintf(buf, sizeof(buf), "%d%%", pct);
    s_tft.setTextColor(TFT_GREEN, TFT_BLACK);
    s_tft.drawString(buf, 120, 36, 4);

    snprintf(buf, sizeof(buf), "VOLTAGE: %d.%02dV", mv / 1000, (mv % 1000) / 10);
    s_tft.setTextColor(TFT_WHITE, TFT_BLACK);
    s_tft.drawString(buf, 120, 68, 2);

    // 2. Текущая яркость экрана
    uint8_t bright_pct = (s_current_brightness_duty * 100) / 255;
    snprintf(buf, sizeof(buf), "BRIGHTNESS: %d%%", bright_pct);
    s_tft.setTextColor(TFT_YELLOW, TFT_BLACK);
    s_tft.drawString(buf, 120, 88, 2);

    // 3. Подсказки управления
    s_tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
    s_tft.drawString("CONTROLS:", 120, 110, 1);

    s_tft.setTextColor(TFT_WHITE, TFT_BLACK);
    s_tft.drawString("1x CLICK : NEXT SLOT", 120, 124, 1);
    s_tft.drawString("2x CLICK : BRIGHTNESS", 120, 137, 1);
    s_tft.drawString("HOLD 3-7s: WI-FI PORTAL", 120, 150, 1);
    s_tft.drawString("HOLD >7s : POWER OFF", 120, 163, 1);

    // 4. Романтическая подпись для девушки
    s_tft.setTextColor(COLOR_PINK, TFT_BLACK);
    s_tft.drawString("MADE BY YOUR BOYFRIEND", 120, 184, 1);

    // Векторное аккуратное розовое сердечко (x=120, y=200)
    const int hx = 120, hy = 200;
    s_tft.fillCircle(hx - 3, hy - 2, 3, COLOR_PINK);
    s_tft.fillCircle(hx + 3, hy - 2, 3, COLOR_PINK);
    s_tft.fillTriangle(hx - 6, hy - 1, hx + 6, hy - 1, hx, hy + 6, COLOR_PINK);
}
// ============================================================================
// RADIAL HOLD HUD (ИНДИКАТОР УДЕРЖАНИЯ КНОПКИ ПО КРАЮ БЕЗЕЛЯ)
// ============================================================================
void display_draw_hold_progress(uint32_t hold_ms) {
    static uint32_t s_last_draw_ms = 0;
    uint32_t now = millis();
    // Ограничиваем частоту отрисовки дуги (40 FPS), чтобы не забивать SPI
    if (now - s_last_draw_ms < 25) return;
    s_last_draw_ms = now;

    if (hold_ms < BTN_SHORT_PRESS_MS) return;

    uint16_t color;
    uint16_t deg = 0;

    if (hold_ms < BTN_LONG_PRESS_MS) {
        // Фаза 1: 0.5с .. 3.0с — Зарядка Wi-Fi (Бирюзовый)
        float progress = (float)(hold_ms - BTN_SHORT_PRESS_MS) / (float)(BTN_LONG_PRESS_MS - BTN_SHORT_PRESS_MS);
        if (progress > 1.0f) progress = 1.0f;
        deg = (uint16_t)(progress * 359);
        color = TFT_CYAN;
    } else {
        // Фаза 2: 3.0с .. 7.0с — Зарядка сна (Красный поверх бирюзового)
        float progress = (float)(hold_ms - BTN_LONG_PRESS_MS) / (float)(BTN_DEEP_SLEEP_MS - BTN_LONG_PRESS_MS);
        if (progress > 1.0f) progress = 1.0f;
        deg = (uint16_t)(progress * 359);
        color = TFT_RED;
    }

    // 180 градусов в TFT_eSPI — это верхняя точка (12 часов)
    uint16_t start_angle = 180;
    uint16_t end_angle = (180 + deg) % 360;

    if (deg > 0) {
        // Рисуем дугу толщиной 3 пикселя на самом краю экрана (R=117..119)
        s_tft.drawArc(120, 120, 119, 117, start_angle, end_angle, color, TFT_BLACK, false);
    }

    // Если круг почти замкнулся — гарантированно смыкаем кольцо
    if (deg >= 358) {
        s_tft.drawCircle(120, 120, 119, color);
        s_tft.drawCircle(120, 120, 118, color);
        s_tft.drawCircle(120, 120, 117, color);
    }
}

// ============================================================================
// PREMIUM VISUAL FX: CRT COLLAPSE & BRIGHTNESS HUD
// ============================================================================

// Эффект схлопывания старого кинескопа при смене слота
void display_transition_out(void) {
    // 1. Вертикальное сжатие кадра к центральной линии (6 шагов по 8 мс)
    for (int step = 1; step <= 6; step++) {
        int h = (120 * step) / 6;
        s_tft.fillRect(0, 0, 240, h, TFT_BLACK);
        s_tft.fillRect(0, 240 - h, 240, h, TFT_BLACK);
        delay(8);
    }

    // 2. Вспышка центральной горизонтальной нити люминофора
    s_tft.fillRect(0, 118, 240, 4, TFT_WHITE);
    delay(20);

    // 3. Горизонтальное стягивание луча от краев к центру круга
    for (int step = 1; step <= 6; step++) {
        int w = (120 * step) / 6;
        s_tft.fillRect(0, 118, w, 4, TFT_BLACK);
        s_tft.fillRect(240 - w, 118, w, 4, TFT_BLACK);
        delay(6);
    }

    // 4. Финальная вспышка центральной точки и полное затухание
    s_tft.fillRect(118, 118, 4, 4, TFT_BLACK);
    delay(15);
}

// ============================================================================
// BRIGHTNESS SUN OSD HUD (МОНОХРОМНОЕ СОЛНЫШКО В ЦЕНТРЕ ЭКРАНА)
// ============================================================================
bool display_is_osd_active(void) {
    return s_osd_active;
}

void display_show_brightness_osd(uint8_t level) {
    s_osd_active = true;
    s_osd_expire_ms = millis() + 500; // Показываем 500 мс

    const int cx = 120;
    const int cy = 110;

    // 1. Тёмная графитовая круглая плашка в центре (R=44)
    s_tft.fillCircle(120, 120, 44, 0x1082); // Тёмно-серый фон
    s_tft.drawCircle(120, 120, 44, 0x4A69); // Тонкая рамка

    uint16_t color_core, color_rays, color_text;
    const char* label;

    if (level == 0) {
        // 40% — Полое контурное солнышко, серые лучи
        color_core = 0x8410;
        color_rays = 0x52AA;
        color_text = 0xCE79;
        label = "40%";
        s_tft.drawCircle(cx, cy, 9, color_core);
        s_tft.drawCircle(cx, cy, 8, color_core);
    } else if (level == 1) {
        // 75% — Серебристое залитое солнце
        color_core = 0xCE79;
        color_rays = 0xCE79;
        color_text = TFT_WHITE;
        label = "75%";
        s_tft.fillCircle(cx, cy, 9, color_core);
    } else {
        // 100% — Яркое белое солнце
        color_core = TFT_WHITE;
        color_rays = TFT_WHITE;
        color_text = TFT_WHITE;
        label = "100%";
        s_tft.fillCircle(cx, cy, 9, color_core);
    }

    // 2. Отрисовка 8 векторных лучей (длина от R=13 до R=20)
    // Прямые (верх, низ, лево, право)
    s_tft.drawLine(cx, cy - 13, cx, cy - 20, color_rays);
    s_tft.drawLine(cx, cy + 13, cx, cy + 20, color_rays);
    s_tft.drawLine(cx - 13, cy, cx - 20, cy, color_rays);
    s_tft.drawLine(cx + 13, cy, cx + 20, cy, color_rays);
    // Диагонали
    s_tft.drawLine(cx + 9, cy - 9, cx + 14, cy - 14, color_rays);
    s_tft.drawLine(cx - 9, cy - 9, cx - 14, cy - 14, color_rays);
    s_tft.drawLine(cx + 9, cy + 9, cx + 14, cy + 14, color_rays);
    s_tft.drawLine(cx - 9, cy + 9, cx - 14, cy + 14, color_rays);

    // 3. Текстовый процент снизу от солнышка
    s_tft.setTextDatum(MC_DATUM);
    s_tft.setTextColor(color_text, 0x1082);
    s_tft.drawString(label, 120, 140, 2);
}

// Автоматическое бесследное стирание плашки после истечения таймера
void display_update_osd(void) {
    if (!s_osd_active) return;

    if (millis() >= s_osd_expire_ms) {
        s_osd_active = false;
        // Если это не гифка (статичная картинка или инфо-экран), перерисовываем чистый экран
        if (!s_is_gif_open) {
            if (s_current_slot == 4) {
                display_show_system_info();
            } else {
                display_open_slot(s_current_slot);
            }
        }
    }
}

// ============================================================================
// SLEEP FADE-OUT & WAKE CRT EXPAND ANIMATIONS
// ============================================================================

// Анимация засыпания: надпись SLEEPING... и плавный Fade-out подсветки
void display_show_sleep_animation(void) {
    // 1. Рисуем плашку сна в центре
    s_tft.fillRoundRect(60, 95, 120, 50, 8, 0x1082);
    s_tft.drawRoundRect(60, 95, 120, 50, 8, TFT_CYAN);

    s_tft.setTextDatum(MC_DATUM);
    s_tft.setTextColor(TFT_WHITE, 0x1082);
    s_tft.drawString("SLEEPING...", 120, 120, 2);

    delay(200);

    // 2. Плавное затухание подсветки до 0 (Fade-out)
    for (int duty = s_current_brightness_duty; duty >= 0; duty -= 6) {
        ledcWrite(BACKLIGHT_LEDC_CH, (duty < 0 ? 0 : duty));
        delay(6);
    }

    display_sleep();
}

// Анимация пробуждения: вспышка центральной нити и развертывание кадра
void display_transition_in(void) {
    s_tft.fillScreen(TFT_BLACK);
    
    // Включаем подсветку
    display_set_backlight(s_current_brightness_duty);

    // Вспышка центральной точки
    s_tft.fillRect(118, 118, 4, 4, TFT_WHITE);
    delay(25);

    // Развертывание горизонтальной линии из центра к краям
    for (int step = 6; step >= 1; step--) {
        int w = (120 * step) / 6;
        s_tft.fillRect(0, 118, 240, 4, TFT_WHITE);
        s_tft.fillRect(0, 118, w, 4, TFT_BLACK);
        s_tft.fillRect(240 - w, 118, w, 4, TFT_BLACK);
        delay(8);
    }
    delay(15);
}