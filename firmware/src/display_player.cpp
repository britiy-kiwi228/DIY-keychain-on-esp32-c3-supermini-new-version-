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
#include <math.h>

// Палитра Cyberpunk / Laincore в RGB565
#define COL_CYBER_CYAN   0x07FF
#define COL_DEEP_CYAN    0x03EF
#define COL_DARK_CYAN    0x0189
#define COL_LAIN_PINK    0xFB56
#define COL_DEEP_PINK    0x912B
#define COL_MINT_GLOW    0x5FF5
#define COL_MINT_MID     0x056A
#define COL_HUD_TRACK    0x18E3
#define COL_HUD_DIM      0x0861

static TFT_eSPI    s_tft = TFT_eSPI();
static AnimatedGIF s_gif;
static File        s_gifFile;

// Буфер одной строки: 240 пикселей * 2 байта = 480 байт RAM
static uint16_t s_lineBuffer[240];

static bool     s_is_gif_open = false;
static uint32_t s_next_frame_ms = 0;
static uint8_t  s_current_slot = 1;
static uint8_t  s_current_brightness_duty = BACKLIGHT_DUTY_PLAYBACK;

static bool     s_osd_active = false;
static uint32_t s_osd_expire_ms = 0;

static uint16_t blend_rgb565(uint16_t c1, uint16_t c2, uint8_t t) {
    uint8_t r1 = (c1 >> 11) & 0x1F, g1 = (c1 >> 5) & 0x3F, b1 = c1 & 0x1F;
    uint8_t r2 = (c2 >> 11) & 0x1F, g2 = (c2 >> 5) & 0x3F, b2 = c2 & 0x1F;

    uint8_t r = r1 + (((int)r2 - (int)r1) * t) / 255;
    uint8_t g = g1 + (((int)g2 - (int)g1) * t) / 255;
    uint8_t b = b1 + (((int)b2 - (int)b1) * t) / 255;

    return (r << 11) | (g << 5) | b;
}

// ============================================================================
// ANIMATEDGIF LITTLEFS FILE CALLBACKS
// ============================================================================

static void* GIF_open(const char *filename, int32_t *pFileSize) {
    if (s_gifFile) s_gifFile.close();
    s_gifFile = LittleFS.open(filename, "r");
    if (!s_gifFile || s_gifFile.isDirectory()) return NULL;
    *pFileSize = s_gifFile.size();
    return (void*)&s_gifFile;
}

static void GIF_close(void *pHandle) {
    File *f = (File*)pHandle;
    if (f && *f) f->close();
}

static int32_t GIF_read(GIFFILE *pFile, uint8_t *pBuf, int32_t iLen) {
    File *f = (File*)pFile->fHandle;
    if (!f || !(*f)) return 0;
    int32_t bytesRead = f->read(pBuf, iLen);
    pFile->iPos += bytesRead;
    return bytesRead;
}

static int32_t GIF_seek(GIFFILE *pFile, int32_t iPosition) {
    File *f = (File*)pFile->fHandle;
    if (!f || !(*f)) return 0;
    f->seek(iPosition, SeekSet);
    pFile->iPos = (int32_t)f->position();
    return pFile->iPos;
}

static void GIF_draw(GIFDRAW *pDraw) {
    if (!pDraw || !pDraw->pPixels || !pDraw->pPalette) return;

    uint8_t *s = pDraw->pPixels;
    uint16_t *pal = pDraw->pPalette;
    int width = pDraw->iWidth;
    int y = pDraw->iY + pDraw->y;
    int x = pDraw->iX;

    if (pDraw->iWidth < 240) x += (240 - pDraw->iWidth) / 2;
    if (pDraw->iHeight < 240) y += (240 - pDraw->iHeight) / 2;

    if (y < 0 || y >= 240) return;
    if (x < 0) {
        s += -x;
        width += x;
        x = 0;
    }
    if (x + width > 240) width = 240 - x;
    if (width <= 0) return;

    if (pDraw->ucHasTransparency) {
        uint8_t ucTransparent = pDraw->ucTransparent;
        for (int i = 0; i < width; i++) {
            uint8_t c = *s++;
            s_lineBuffer[i] = (c != ucTransparent) ? pal[c] : 0x0000;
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

void display_set_temp_backlight(uint8_t duty) {
    ledcWrite(BACKLIGHT_LEDC_CH, duty);
}

void display_init(void) {
    s_tft.init();
    s_tft.setRotation(0);
    s_tft.fillScreen(TFT_BLACK);

    ledcSetup(BACKLIGHT_LEDC_CH, BACKLIGHT_LEDC_FREQ, BACKLIGHT_LEDC_RES);
    ledcAttachPin(TFT_BLK, BACKLIGHT_LEDC_CH);
    display_set_backlight(BACKLIGHT_DUTY_PLAYBACK);

    s_gif.begin(BIG_ENDIAN_PIXELS);
    display_wake();
}

void display_sleep(void) {
    if (s_is_gif_open) {
        s_gif.close();
        s_is_gif_open = false;
    }
    if (s_gifFile) s_gifFile.close();

    ledcDetachPin(TFT_BLK);
    pinMode(TFT_BLK, OUTPUT);
    digitalWrite(TFT_BLK, LOW);
    gpio_hold_en((gpio_num_t)TFT_BLK);

    s_tft.writecommand(0x10); // SLPIN
    delay(10);
}

void display_wake(void) {
    gpio_hold_dis((gpio_num_t)TFT_BLK);
    s_tft.writecommand(0x11); // SLPOUT
    delay(120);

    ledcAttachPin(TFT_BLK, BACKLIGHT_LEDC_CH);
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
    if (s_gifFile) s_gifFile.close();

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
        int res = s_gif.playFrame(false, &frame_delay_ms);

        if (res == 1) {
            s_next_frame_ms = now + (frame_delay_ms > 0 ? frame_delay_ms : 100);
        } else if (res == 0) {
            s_gif.reset();
            s_next_frame_ms = now + (frame_delay_ms > 0 ? frame_delay_ms : 100);
        } else {
            static uint8_t s_error_count = 0;
            s_error_count++;
            if (s_error_count < 3) {
                s_gif.reset();
                s_next_frame_ms = now + 100;
            } else {
                s_error_count = 0;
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
// QR CODE RENDERING
// ============================================================================

static void render_qr_canvas(const char *payload, const char *title, const char *subtitle, const char *hint) {
    s_tft.fillScreen(TFT_BLACK);

    QRCode qrcode;
    uint8_t qrcodeData[qrcode_getBufferSize(3)];
    qrcode_initText(&qrcode, qrcodeData, 3, 0, payload);

    const int scale = 4;
    const int qrSize = qrcode.size * scale;
    const int startX = (240 - qrSize) / 2;
    const int startY = (240 - qrSize) / 2 - 2;

    s_tft.fillRect(startX - 10, startY - 10, qrSize + 20, qrSize + 20, TFT_WHITE);

    for (uint8_t y = 0; y < qrcode.size; y++) {
        for (uint8_t x = 0; x < qrcode.size; x++) {
            if (qrcode_getModule(&qrcode, x, y)) {
                s_tft.fillRect(startX + (x * scale), startY + (y * scale), scale, scale, TFT_BLACK);
            }
        }
    }

    s_tft.setTextDatum(TC_DATUM);
    s_tft.setTextColor(TFT_CYAN, TFT_BLACK);
    s_tft.drawString(title, 120, 16, 2);

    s_tft.setTextColor(TFT_WHITE, TFT_BLACK);
    s_tft.drawString(subtitle, 120, 186, 2);

    s_tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
    s_tft.drawString(hint, 120, 204, 1);

    s_tft.setTextColor(TFT_YELLOW, TFT_BLACK);
    s_tft.drawString("HOLD >2.5s : EXIT WIFI", 120, 216, 1);
}

void display_show_qr(QrViewMode mode) {
    if (s_is_gif_open) {
        s_gif.close();
        s_is_gif_open = false;
    }
    if (s_gifFile) s_gifFile.close();

    display_set_temp_backlight(BACKLIGHT_DUTY_PORTAL);

    if (mode == QR_MODE_WIFI) {
        const char *wifiPayload = "WIFI:S:" AP_SSID ";T:WPA;P:" AP_PASS ";H:false;;";
        render_qr_canvas(wifiPayload, "1. CONNECT WI-FI", AP_SSID, "CLICK: OPEN SITE QR");
    } else {
        const char *urlPayload = "http://" AP_IP_STR "/";
        render_qr_canvas(urlPayload, "2. OPEN BROWSER", AP_IP_STR, "CLICK: WI-FI QR");
    }
}

// ============================================================================
// SYSTEM INFO (SLOT 4) + LIVE HEARTBEAT MICRO-ANIMATION
// ============================================================================

void display_show_system_info(void) {
    s_tft.fillScreen(TFT_BLACK);
    s_tft.drawCircle(120, 120, 115, TFT_DARKGREY);
    s_tft.drawCircle(120, 120, 113, TFT_CYAN);

    s_tft.setTextDatum(TC_DATUM);
    s_tft.setTextColor(TFT_CYAN, TFT_BLACK);
    s_tft.drawString("SYSTEM INFO", 120, 14, 2);

    uint16_t mv = battery_get_mv();
    uint8_t  pct = battery_get_percentage();
    char buf[32];
    snprintf(buf, sizeof(buf), "%d%%", pct);
    s_tft.setTextColor(TFT_GREEN, TFT_BLACK);
    s_tft.drawString(buf, 120, 36, 4);

    snprintf(buf, sizeof(buf), "VOLTAGE: %d.%02dV", mv / 1000, (mv % 1000) / 10);
    s_tft.setTextColor(TFT_WHITE, TFT_BLACK);
    s_tft.drawString(buf, 120, 68, 2);

    uint8_t bright_pct = (s_current_brightness_duty * 100) / 255;
    snprintf(buf, sizeof(buf), "BRIGHTNESS: %d%%", bright_pct);
    s_tft.setTextColor(TFT_YELLOW, TFT_BLACK);
    s_tft.drawString(buf, 120, 88, 2);

    s_tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
    s_tft.drawString("CONTROLS:", 120, 110, 1);

    s_tft.setTextColor(TFT_WHITE, TFT_BLACK);
    s_tft.drawString("1x CLICK : NEXT SLOT", 120, 124, 1);
    s_tft.drawString("2x CLICK : BRIGHTNESS", 120, 137, 1);
    s_tft.drawString("HOLD 2.5s: WI-FI PORTAL", 120, 150, 1);
    s_tft.drawString("HOLD >7s : POWER OFF", 120, 163, 1);

    s_tft.setTextColor(COL_LAIN_PINK, TFT_BLACK);
    s_tft.drawString("MADE BY YOUR BOYFRIEND", 120, 184, 1);

    const int hx = 120, hy = 200;
    s_tft.fillCircle(hx - 3, hy - 2, 3, COL_LAIN_PINK);
    s_tft.fillCircle(hx + 3, hy - 2, 3, COL_LAIN_PINK);
    s_tft.fillTriangle(hx - 6, hy - 1, hx + 6, hy - 1, hx, hy + 6, COL_LAIN_PINK);
}

void display_update_system_info(void) {
    static uint32_t s_last_info_ms = 0;
    static uint8_t  s_beat_phase   = 0;
    uint32_t now = millis();

    if (now - s_last_info_ms < 200) return;
    s_last_info_ms = now;
    s_beat_phase = (s_beat_phase + 1) % 6;

    const int hx = 120, hy = 200;
    bool expanded = (s_beat_phase == 0 || s_beat_phase == 2);

    s_tft.fillRect(hx - 9, hy - 7, 18, 16, TFT_BLACK);
    if (expanded) {
        s_tft.fillCircle(hx - 4, hy - 2, 4, 0xFE19);
        s_tft.fillCircle(hx + 4, hy - 2, 4, 0xFE19);
        s_tft.fillTriangle(hx - 8, hy - 1, hx + 8, hy - 1, hx, hy + 8, 0xFE19);
    } else {
        s_tft.fillCircle(hx - 3, hy - 2, 3, COL_LAIN_PINK);
        s_tft.fillCircle(hx + 3, hy - 2, 3, COL_LAIN_PINK);
        s_tft.fillTriangle(hx - 6, hy - 1, hx + 6, hy - 1, hx, hy + 6, COL_LAIN_PINK);
    }

    if (s_beat_phase == 0) {
        uint16_t mv  = battery_get_mv();
        uint8_t  pct = battery_get_percentage();
        bool     chg = battery_is_charging();
        char buf[32];

        s_tft.setTextDatum(TC_DATUM);
        snprintf(buf, sizeof(buf), "   %u%%   ", pct);
        s_tft.setTextColor(chg ? COL_CYBER_CYAN : TFT_GREEN, TFT_BLACK);
        s_tft.drawString(buf, 120, 36, 4);

        snprintf(buf, sizeof(buf), chg ? " %d.%02dV [CHG] " : " VOLTAGE: %d.%02dV ",
                 mv / 1000, (mv % 1000) / 10);
        s_tft.setTextColor(TFT_WHITE, TFT_BLACK);
        s_tft.drawString(buf, 120, 68, 2);
    }
}

// ============================================================================
// CYBERPUNK REACTOR CHARGING SCREEN
// ============================================================================

static uint16_t s_chg_orbit_deg    = 0;
static uint8_t  s_chg_cached_segs  = 255;
static uint8_t  s_chg_cached_pct   = 255;
static uint16_t s_chg_cached_mv    = 0;
static bool     s_chg_cached_full  = false;
static uint32_t s_chg_last_frame   = 0;

static void draw_reactor_segment(uint8_t seg, uint16_t color) {
    uint16_t a_start = (180 + seg * 18 + 2) % 360;
    uint16_t a_end   = (180 + seg * 18 + 15) % 360;
    s_tft.drawArc(120, 120, 117, 110, a_start, a_end, color, TFT_BLACK, false);
}

void display_enter_charging(void) {
    if (s_is_gif_open) {
        s_gif.close();
        s_is_gif_open = false;
    }
    if (s_gifFile) s_gifFile.close();

    display_set_temp_backlight(BACKLIGHT_DUTY_CHARGING);

    s_chg_orbit_deg   = 0;
    s_chg_cached_segs = 255;
    s_chg_cached_pct  = 255;
    s_chg_cached_mv   = 0;
    s_chg_cached_full = false;
    s_chg_last_frame  = 0;

    s_tft.fillScreen(TFT_BLACK);
    s_tft.drawCircle(120, 120, 119, COL_HUD_TRACK);

    for (uint8_t i = 0; i < 20; i++) {
        draw_reactor_segment(i, COL_HUD_DIM);
    }

    s_tft.drawCircle(120, 120, 105, COL_HUD_DIM);
    s_tft.drawCircle(120, 120, 84,  COL_HUD_TRACK);

    s_tft.drawFastVLine(120, 32,  6, COL_DEEP_CYAN);
    s_tft.drawFastVLine(120, 202, 6, COL_DEEP_CYAN);
    s_tft.drawFastHLine(32,  120, 6, COL_DEEP_CYAN);
    s_tft.drawFastHLine(202, 120, 6, COL_DEEP_CYAN);

    display_update_charging();
}

void display_update_charging(void) {
    uint32_t now = millis();
    if (now - s_chg_last_frame < 28) return; // ~35 FPS
    s_chg_last_frame = now;

    uint16_t mv      = battery_get_mv();
    uint8_t  pct     = battery_get_percentage();
    bool     is_full = battery_is_full();

    float phase    = (now % 2000) * (2.0f * PI / 2000.0f);
    uint8_t breath = (uint8_t)((sinf(phase) + 1.0f) * 127.5f);

    // 1. Сегментированный трекер заряда (20 ячеек по 5%)
    uint8_t filled_segs = is_full ? 20 : (uint8_t)((pct + 4) / 5);
    if (filled_segs > 20) filled_segs = 20;
    if (pct == 0) filled_segs = 0;

    uint16_t base_seg_col = is_full ? COL_MINT_MID : COL_DEEP_CYAN;

    if (filled_segs != s_chg_cached_segs || is_full != s_chg_cached_full) {
        for (uint8_t i = 0; i < 20; i++) {
            draw_reactor_segment(i, (i < filled_segs) ? base_seg_col : COL_HUD_DIM);
        }
        s_chg_cached_segs = filled_segs;
    }

    if (is_full) {
        uint8_t highlight_seg = (now / 80) % 20;
        uint8_t prev_hl_seg   = (highlight_seg + 19) % 20;
        draw_reactor_segment(prev_hl_seg,   COL_MINT_MID);
        draw_reactor_segment(highlight_seg, COL_MINT_GLOW);
    } else if (filled_segs > 0) {
        uint8_t active_idx = filled_segs - 1;
        uint16_t pulse_col = blend_rgb565(COL_CYBER_CYAN, TFT_WHITE, breath);
        draw_reactor_segment(active_idx, pulse_col);
    }

    // 2. Двухфазная фотонная орбита (R = 100..102)
    uint16_t step     = is_full ? 3 : 7;
    uint16_t prev_deg = s_chg_orbit_deg;
    s_chg_orbit_deg   = (s_chg_orbit_deg + step) % 360;

    for (int w = 0; w < 2; w++) {
        uint16_t offset     = w * 180;
        uint16_t erase_from = (prev_deg + offset) % 360;
        uint16_t erase_to   = (s_chg_orbit_deg + offset) % 360;

        if (erase_from != erase_to) {
            s_tft.drawArc(120, 120, 102, 100, erase_from, erase_to, TFT_BLACK, TFT_BLACK, false);
        }

        uint16_t tail_end = (erase_to + 24) % 360;
        uint16_t head_end = (erase_to + 36) % 360;

        uint16_t c_tail = is_full ? COL_MINT_MID  : (w == 0 ? COL_DEEP_CYAN : COL_DEEP_PINK);
        uint16_t c_head = is_full ? COL_MINT_GLOW : (w == 0 ? COL_CYBER_CYAN : COL_LAIN_PINK);

        s_tft.drawArc(120, 120, 102, 100, erase_to, tail_end, c_tail, TFT_BLACK, false);
        s_tft.drawArc(120, 120, 102, 100, tail_end, head_end, c_head, TFT_BLACK, false);
    }

    // 3. Дышащее кольцо ядра (R = 86..88)
    uint16_t core_col = is_full
        ? blend_rgb565(COL_MINT_MID, COL_MINT_GLOW, breath)
        : blend_rgb565(COL_DARK_CYAN, COL_LAIN_PINK, breath / 2);
    s_tft.drawArc(120, 120, 88, 86, 0,   180, core_col, TFT_BLACK, false);
    s_tft.drawArc(120, 120, 88, 86, 180, 360, core_col, TFT_BLACK, false);

    // 4. Пульсирующая молния в верхнем секторе ядра
    uint16_t bolt_col = is_full
        ? blend_rgb565(COL_MINT_GLOW, TFT_WHITE, breath)
        : blend_rgb565(COL_CYBER_CYAN, TFT_WHITE, breath);
    s_tft.fillTriangle(124, 48, 113, 62, 121, 62, bolt_col);
    s_tft.fillTriangle(116, 74, 127, 60, 119, 60, bolt_col);

    // 5. Крупные цифры процентов (автоматически используют Font 6 если включен -DLOAD_FONT6=1)
    if (pct != s_chg_cached_pct || is_full != s_chg_cached_full) {
        s_chg_cached_pct = pct;
        s_tft.fillRect(54, 80, 132, 46, TFT_BLACK);

        char num_buf[8];
        snprintf(num_buf, sizeof(num_buf), "%u", is_full ? 100 : pct);

#ifdef LOAD_FONT6
        const uint8_t big_font  = 6;
        const uint8_t big_scale = 1;
        const int16_t num_y     = 84;
#else
        const uint8_t big_font  = 4;
        const uint8_t big_scale = 2;
        const int16_t num_y     = 82;
#endif

        s_tft.setTextSize(big_scale);
        int16_t num_w = s_tft.textWidth(num_buf, big_font);
        s_tft.setTextSize(1);
        int16_t pct_w = s_tft.textWidth("%", 4);

        int16_t total_w = num_w + pct_w + 3;
        int16_t start_x = 120 - (total_w / 2);

        s_tft.setTextDatum(TL_DATUM);
        s_tft.setTextSize(big_scale);
        s_tft.setTextColor(is_full ? COL_MINT_GLOW : TFT_WHITE, TFT_BLACK);
        s_tft.drawString(num_buf, start_x, num_y, big_font);
        s_tft.setTextSize(1);

        s_tft.setTextColor(is_full ? COL_LAIN_PINK : COL_CYBER_CYAN, TFT_BLACK);
        s_tft.drawString("%", start_x + num_w + 3, 98, 4);
    }

    // 6. Напряжение и бегущий индикатор потока энергии
    if (abs((int32_t)mv - (int32_t)s_chg_cached_mv) >= 5 || is_full != s_chg_cached_full) {
        s_chg_cached_mv = mv;
        char v_buf[16];
        snprintf(v_buf, sizeof(v_buf), " %d.%02d V ", mv / 1000, (mv % 1000) / 10);

        s_tft.setTextDatum(MC_DATUM);
        s_tft.setTextColor(0xCE79, TFT_BLACK);
        s_tft.drawString(v_buf, 120, 144, 2);
    }

    static uint8_t  s_flow_step    = 255;
    static uint32_t s_last_flow_ms = 0;
    if (now - s_last_flow_ms >= 240 || is_full != s_chg_cached_full) {
        s_last_flow_ms    = now;
        s_chg_cached_full = is_full;
        s_flow_step       = (s_flow_step + 1) % 4;

        s_tft.setTextDatum(MC_DATUM);
        if (is_full) {
            s_tft.setTextColor(COL_LAIN_PINK, TFT_BLACK);
            s_tft.drawString("  FULL ♥  ", 120, 166, 2);
        } else {
            const char* bars[4] = { " [ >   ] ", " [ >>  ] ", " [ >>> ] ", " [  >> ] " };
            s_tft.setTextColor(COL_CYBER_CYAN, TFT_BLACK);
            s_tft.drawString(bars[s_flow_step], 120, 166, 2);
        }
    }
}

// ============================================================================
// RADIAL HOLD HUD & VISUAL FX
// ============================================================================

void display_draw_hold_progress(uint32_t hold_ms) {
    static uint32_t s_last_draw_ms = 0;
    uint32_t now = millis();
    if (now - s_last_draw_ms < 25) return;
    s_last_draw_ms = now;

    if (hold_ms < BTN_SHORT_PRESS_MS) return;

    uint16_t color;
    uint16_t deg = 0;

    if (hold_ms < BTN_LONG_PRESS_MS) {
        float progress = (float)(hold_ms - BTN_SHORT_PRESS_MS) / (float)(BTN_LONG_PRESS_MS - BTN_SHORT_PRESS_MS);
        if (progress > 1.0f) progress = 1.0f;
        deg = (uint16_t)(progress * 359);
        color = TFT_CYAN;
    } else {
        float progress = (float)(hold_ms - BTN_LONG_PRESS_MS) / (float)(BTN_DEEP_SLEEP_MS - BTN_LONG_PRESS_MS);
        if (progress > 1.0f) progress = 1.0f;
        deg = (uint16_t)(progress * 359);
        color = TFT_RED;
    }

    uint16_t start_angle = 180;
    uint16_t end_angle = (180 + deg) % 360;

    if (deg > 0) {
        s_tft.drawArc(120, 120, 119, 117, start_angle, end_angle, color, TFT_BLACK, false);
    }

    if (deg >= 358) {
        s_tft.drawCircle(120, 120, 119, color);
        s_tft.drawCircle(120, 120, 118, color);
        s_tft.drawCircle(120, 120, 117, color);
    }
}

void display_transition_out(void) {
    for (int step = 1; step <= 6; step++) {
        int h = (120 * step) / 6;
        s_tft.fillRect(0, 0, 240, h, TFT_BLACK);
        s_tft.fillRect(0, 240 - h, 240, h, TFT_BLACK);
        delay(8);
    }
    s_tft.fillRect(0, 118, 240, 4, TFT_WHITE);
    delay(20);
    for (int step = 1; step <= 6; step++) {
        int w = (120 * step) / 6;
        s_tft.fillRect(0, 118, w, 4, TFT_BLACK);
        s_tft.fillRect(240 - w, 118, w, 4, TFT_BLACK);
        delay(6);
    }
    s_tft.fillRect(118, 118, 4, 4, TFT_BLACK);
    delay(15);
}

bool display_is_osd_active(void) {
    return s_osd_active;
}

void display_show_brightness_osd(uint8_t level) {
    s_osd_active = true;
    s_osd_expire_ms = millis() + 500;

    const int cx = 120;
    const int cy = 110;

    s_tft.fillCircle(120, 120, 44, 0x1082);
    s_tft.drawCircle(120, 120, 44, 0x4A69);

    uint16_t color_core, color_rays, color_text;
    const char* label;

    if (level == 0) {
        color_core = 0x8410;
        color_rays = 0x52AA;
        color_text = 0xCE79;
        label = "40%";
        s_tft.drawCircle(cx, cy, 9, color_core);
        s_tft.drawCircle(cx, cy, 8, color_core);
    } else if (level == 1) {
        color_core = 0xCE79;
        color_rays = 0xCE79;
        color_text = TFT_WHITE;
        label = "75%";
        s_tft.fillCircle(cx, cy, 9, color_core);
    } else {
        color_core = TFT_WHITE;
        color_rays = TFT_WHITE;
        color_text = TFT_WHITE;
        label = "100%";
        s_tft.fillCircle(cx, cy, 9, color_core);
    }

    s_tft.drawLine(cx, cy - 13, cx, cy - 20, color_rays);
    s_tft.drawLine(cx, cy + 13, cx, cy - 20 + 40, color_rays);
    s_tft.drawLine(cx - 13, cy, cx - 20, cy, color_rays);
    s_tft.drawLine(cx + 13, cy, cx + 20, cy, color_rays);
    s_tft.drawLine(cx + 9, cy - 9, cx + 14, cy - 14, color_rays);
    s_tft.drawLine(cx - 9, cy - 9, cx - 14, cy - 14, color_rays);
    s_tft.drawLine(cx + 9, cy + 9, cx + 14, cy + 14, color_rays);
    s_tft.drawLine(cx - 9, cy + 9, cx - 14, cy + 14, color_rays);

    s_tft.setTextDatum(MC_DATUM);
    s_tft.setTextColor(color_text, 0x1082);
    s_tft.drawString(label, 120, 140, 2);
}

void display_update_osd(void) {
    if (!s_osd_active) return;

    if (millis() >= s_osd_expire_ms) {
        s_osd_active = false;
        // Очищаем зону OSD даже для GIF, чтобы не оставалось хвостов от плашки
        s_tft.fillCircle(120, 120, 45, TFT_BLACK);
        if (!s_is_gif_open) {
            if (s_current_slot == 4) {
                display_show_system_info();
            } else {
                display_open_slot(s_current_slot);
            }
        }
    }
}

void display_show_sleep_animation(void) {
    s_tft.fillRoundRect(60, 95, 120, 50, 8, 0x1082);
    s_tft.drawRoundRect(60, 95, 120, 50, 8, TFT_CYAN);

    s_tft.setTextDatum(MC_DATUM);
    s_tft.setTextColor(TFT_WHITE, 0x1082);
    s_tft.drawString("SLEEPING...", 120, 120, 2);
    delay(200);

    // Гамма-плавное затухание подсветки
    for (int step = 20; step >= 0; step--) {
        uint8_t duty = (uint8_t)((step * step * s_current_brightness_duty) / 400);
        ledcWrite(BACKLIGHT_LEDC_CH, duty);
        delay(8);
    }

    display_sleep();
}

void display_transition_in(void) {
    s_tft.fillScreen(TFT_BLACK);
    display_set_backlight(s_current_brightness_duty);

    s_tft.fillRect(118, 118, 4, 4, TFT_WHITE);
    delay(25);

    for (int step = 6; step >= 1; step--) {
        int w = (120 * step) / 6;
        s_tft.fillRect(0, 118, 240, 4, TFT_WHITE);
        s_tft.fillRect(0, 118, w, 4, TFT_BLACK);
        s_tft.fillRect(240 - w, 118, w, 4, TFT_BLACK);
        delay(8);
    }
    delay(15);
}