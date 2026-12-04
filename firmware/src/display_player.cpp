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
#include <esp_heap_caps.h>
#include <math.h>
#include <string.h>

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

// Полный кадровый буфер в RAM (240 * 240 * 2 = 115200 байт) — позволяет залить кадр за 1 SPI-пакет (~11.5 мс)
static uint16_t* s_frameBuffer = nullptr;
// Резервный построчный буфер на случай нехватки RAM
static uint16_t  s_lineBuffer[240];

static bool     s_is_gif_open             = false;
static uint8_t  s_gif_error_count         = 0;
static uint32_t s_next_frame_ms           = 0;
static uint8_t  s_current_slot            = 1;
static uint8_t  s_current_brightness_duty = BACKLIGHT_DUTY_PLAYBACK;

static bool     s_osd_active              = false;
static uint32_t s_osd_expire_ms           = 0;

static inline void push_full_framebuffer(void) {
    if (!s_frameBuffer) return;
    s_tft.startWrite();
    s_tft.setAddrWindow(0, 0, 240, 240);
    s_tft.pushColors(s_frameBuffer, 240 * 240, false);
    s_tft.endWrite();
}

static uint16_t blend_rgb565(uint16_t c1, uint16_t c2, uint8_t t) {
    uint8_t r1 = (c1 >> 11) & 0x1F, g1 = (c1 >> 5) & 0x3F, b1 = c1 & 0x1F;
    uint8_t r2 = (c2 >> 11) & 0x1F, g2 = (c2 >> 5) & 0x3F, b2 = c2 & 0x1F;

    uint8_t r = r1 + (((int)r2 - (int)r1) * t) / 255;
    uint8_t g = g1 + (((int)g2 - (int)g1) * t) / 255;
    uint8_t b = b1 + (((int)b2 - (int)b1) * t) / 255;

    return (r << 11) | (g << 5) | b;
}

static void draw_mini_heart(int cx, int cy, int r, uint16_t col) {
    s_tft.fillCircle(cx - r, cy - (r / 2), r, col);
    s_tft.fillCircle(cx + r, cy - (r / 2), r, col);
    s_tft.fillTriangle(cx - r * 2, cy - (r / 3), cx + r * 2, cy - (r / 3), cx, cy + r * 2, col);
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

    uint8_t *s    = pDraw->pPixels;
    uint16_t *pal = pDraw->pPalette;
    int width     = pDraw->iWidth;
    int y         = pDraw->iY + pDraw->y;
    int x         = pDraw->iX;

    int canvasW = s_gif.getCanvasWidth();
    int canvasH = s_gif.getCanvasHeight();
    if (canvasW > 0 && canvasW < 240) x += (240 - canvasW) / 2;
    if (canvasH > 0 && canvasH < 240) y += (240 - canvasH) / 2;

    if (y < 0 || y >= 240) return;
    if (x < 0) {
        s += -x;
        width += x;
        x = 0;
    }
    if (x + width > 240) width = 240 - x;
    if (width <= 0) return;

    // Основной режим: собираем кадр целиком в RAM без обращения к SPI
    if (s_frameBuffer) {
        uint16_t *dst = &s_frameBuffer[y * 240 + x];
        if (!pDraw->ucHasTransparency) {
            for (int i = 0; i < width; i++) {
                dst[i] = pal[s[i]];
            }
        } else {
            uint8_t ucTransparent = pDraw->ucTransparent;
            for (int i = 0; i < width; i++) {
                uint8_t c = s[i];
                if (c != ucTransparent) {
                    dst[i] = pal[c];
                }
            }
        }
        return;
    }

    // Резервный режим (если буфер 112.5 КБ не выделился)
    if (!pDraw->ucHasTransparency) {
        for (int i = 0; i < width; i++) {
            s_lineBuffer[i] = pal[s[i]];
        }
        s_tft.startWrite();
        s_tft.setAddrWindow(x, y, width, 1);
        s_tft.pushColors(s_lineBuffer, width, false);
        s_tft.endWrite();
    } else {
        uint8_t ucTransparent = pDraw->ucTransparent;
        int i = 0;
        s_tft.startWrite();
        while (i < width) {
            while (i < width && s[i] == ucTransparent) i++;
            int runStart = i;
            int runLen   = 0;
            while (i < width && s[i] != ucTransparent) {
                s_lineBuffer[runLen++] = pal[s[i++]];
            }
            if (runLen > 0) {
                s_tft.setAddrWindow(x + runStart, y, runLen, 1);
                s_tft.pushColors(s_lineBuffer, runLen, false);
            }
        }
        s_tft.endWrite();
    }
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
    gpio_deep_sleep_hold_dis();
    gpio_hold_dis((gpio_num_t)TFT_BLK);

    if (!s_frameBuffer) {
        s_frameBuffer = (uint16_t*)heap_caps_malloc(240 * 240 * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
        if (!s_frameBuffer) {
            s_frameBuffer = (uint16_t*)malloc(240 * 240 * sizeof(uint16_t));
        }
        Serial.printf("[DISPLAY] Framebuffer %s (free heap: %u B)\n",
                      s_frameBuffer ? "allocated (112.5 KB)" : "fallback to line mode",
                      (unsigned int)ESP.getFreeHeap());
    }

    s_tft.init();
    s_tft.setRotation(0);
    s_tft.fillScreen(TFT_BLACK);

    ledcSetup(BACKLIGHT_LEDC_CH, BACKLIGHT_LEDC_FREQ, BACKLIGHT_LEDC_RES);
    ledcAttachPin(TFT_BLK, BACKLIGHT_LEDC_CH);
    display_set_backlight(BACKLIGHT_DUTY_PLAYBACK);

    s_gif.begin(BIG_ENDIAN_PIXELS);
}

void display_sleep(void) {
    if (s_is_gif_open) {
        s_gif.close();
        s_is_gif_open = false;
    }
    if (s_gifFile) s_gifFile.close();

    s_tft.fillScreen(TFT_BLACK);
    s_tft.writecommand(0x28); // DISPOFF
    s_tft.writecommand(0x10); // SLPIN
    delay(10);

    ledcDetachPin(TFT_BLK);
    pinMode(TFT_BLK, OUTPUT);
    digitalWrite(TFT_BLK, LOW);
    gpio_hold_en((gpio_num_t)TFT_BLK);
    gpio_deep_sleep_hold_en();
}

void display_wake(void) {
    gpio_deep_sleep_hold_dis();
    gpio_hold_dis((gpio_num_t)TFT_BLK);

    s_tft.writecommand(0x11); // SLPOUT
    delay(120);
    s_tft.fillScreen(TFT_BLACK);
    s_tft.writecommand(0x29); // DISPON

    ledcAttachPin(TFT_BLK, BACKLIGHT_LEDC_CH);
    display_set_backlight(s_current_brightness_duty);
}

// ============================================================================
// GIF PLAYBACK FUNCTIONS
// ============================================================================

static void show_slot_message(uint8_t slot, const char* title, uint16_t titleColor) {
    s_tft.fillScreen(TFT_BLACK);
    s_tft.drawCircle(120, 120, 110, TFT_DARKGREY);
    s_tft.drawCircle(120, 120, 112, TFT_NAVY);

    s_tft.setTextDatum(MC_DATUM);
    s_tft.setTextColor(titleColor, TFT_BLACK);
    s_tft.drawString(title, 120, 95, 4);

    s_tft.setTextColor(TFT_WHITE, TFT_BLACK);
    s_tft.drawString("HOLD 2.5s -> WIFI", 120, 130, 2);

    uint16_t mv  = battery_get_mv();
    uint8_t  pct = battery_get_percentage();
    char buf[32];
    snprintf(buf, sizeof(buf), "BAT: %u.%02uV (%u%%)", mv / 1000, (mv % 1000) / 10, pct);
    s_tft.setTextColor(TFT_GREEN, TFT_BLACK);
    s_tft.drawString(buf, 120, 165, 2);
}

void display_show_placeholder(uint8_t slot) {
    char buf[24];
    snprintf(buf, sizeof(buf), "SLOT 0%u EMPTY", slot);
    show_slot_message(slot, buf, TFT_CYAN);
}

void display_open_slot(uint8_t slot) {
    if (s_is_gif_open) {
        s_gif.close();
        s_is_gif_open = false;
    }
    if (s_gifFile) s_gifFile.close();

    s_gif_error_count = 0;
    s_current_slot    = slot;

    if (slot == SLOT_SYSINFO) {
        display_show_system_info();
        return;
    }

    char pathGif[16];
    char pathBin[16];
    snprintf(pathGif, sizeof(pathGif), "/slot%u.gif", slot);
    snprintf(pathBin, sizeof(pathBin), "/slot%u.bin", slot);

    if (LittleFS.exists(pathGif)) {
        if (s_frameBuffer) {
            memset(s_frameBuffer, 0, 240 * 240 * sizeof(uint16_t));
        }
        s_tft.fillScreen(TFT_BLACK);
        if (s_gif.open(pathGif, GIF_open, GIF_close, GIF_read, GIF_seek, GIF_draw)) {
            s_is_gif_open   = true;
            s_next_frame_ms = millis();
            return;
        }
    } else if (LittleFS.exists(pathBin)) {
        File f = LittleFS.open(pathBin, "r");
        if (f && !f.isDirectory()) {
            if (s_frameBuffer && f.size() >= (240 * 240 * 2)) {
                f.read((uint8_t*)s_frameBuffer, 240 * 240 * 2);
                push_full_framebuffer();
            } else {
                s_tft.fillScreen(TFT_BLACK);
                s_tft.startWrite();
                s_tft.setAddrWindow(0, 0, 240, 240);
                for (int y = 0; y < 240 && f.available() >= 480; y++) {
                    f.read((uint8_t*)s_lineBuffer, 480);
                    s_tft.pushColors(s_lineBuffer, 240, false);
                }
                s_tft.endWrite();
            }
            f.close();
            return;
        }
        if (f) f.close();
    }

    display_show_placeholder(slot);
}

void display_update_playback(void) {
    if (!s_is_gif_open) return;

    uint32_t now = millis();
    if ((int32_t)(now - s_next_frame_ms) >= 0) {
        int frame_delay_ms = 0;
        int res = s_gif.playFrame(false, &frame_delay_ms);

        if (res == 1) {
            push_full_framebuffer();
            s_gif_error_count = 0;
            s_next_frame_ms = now + (frame_delay_ms > 0 ? frame_delay_ms : 100);
        } else if (res == 0) {
            push_full_framebuffer();
            s_gif_error_count = 0;
            s_gif.reset();
            s_next_frame_ms = now + (frame_delay_ms > 0 ? frame_delay_ms : 100);
        } else {
            s_gif_error_count++;
            if (s_gif_error_count < 5) {
                s_gif.reset();
                s_next_frame_ms = now + 100;
            } else {
                s_gif_error_count = 0;
                s_gif.close();
                s_is_gif_open = false;
                show_slot_message(s_current_slot, "CORRUPT GIF", TFT_RED);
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
    uint8_t qrcodeData[qrcode_getBufferSize(4)];
    qrcode_initText(&qrcode, qrcodeData, 4, 0, payload);

    const int scale  = 3;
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
    s_tft.drawString(title, 120, 18, 2);

    s_tft.setTextColor(TFT_WHITE, TFT_BLACK);
    s_tft.drawString(subtitle, 120, 184, 2);

    s_tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
    s_tft.drawString(hint, 120, 202, 1);

    s_tft.setTextColor(TFT_YELLOW, TFT_BLACK);
    s_tft.drawString("HOLD >2.5s : EXIT WIFI", 120, 215, 1);
}

void display_show_qr(QrViewMode mode) {
    if (s_is_gif_open) {
        s_gif.close();
        s_is_gif_open = false;
    }
    if (s_gifFile) s_gifFile.close();

    display_set_temp_backlight(BACKLIGHT_DUTY_PORTAL);

    if (mode == QR_MODE_WIFI) {
        static_assert(sizeof("WIFI:S:" AP_SSID ";T:WPA;P:" AP_PASS ";;") <= 78, "Wi-Fi QR payload exceeds v4 capacity");
        const char *wifiPayload = "WIFI:S:" AP_SSID ";T:WPA;P:" AP_PASS ";;";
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

    uint16_t mv  = battery_get_mv();
    uint8_t  pct = battery_get_percentage();
    bool     chg = battery_is_charging();
    char buf[32];

    snprintf(buf, sizeof(buf), "   %u%%   ", pct);
    s_tft.setTextColor(chg ? COL_CYBER_CYAN : TFT_GREEN, TFT_BLACK);
    s_tft.drawString(buf, 120, 36, 4);

    snprintf(buf, sizeof(buf), chg ? " %u.%02uV [CHG] " : "VOLTAGE: %u.%02uV",
             mv / 1000, (mv % 1000) / 10);
    s_tft.setTextColor(TFT_WHITE, TFT_BLACK);
    s_tft.drawString(buf, 120, 68, 2);

    uint8_t bright_pct = (uint8_t)((s_current_brightness_duty * 100 + 127) / 255);
    snprintf(buf, sizeof(buf), "BRIGHTNESS: %u%%", bright_pct);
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

    draw_mini_heart(120, 200, 3, COL_LAIN_PINK);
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
        draw_mini_heart(hx, hy, 4, 0xFE19);
    } else {
        draw_mini_heart(hx, hy, 3, COL_LAIN_PINK);
    }

    if (s_beat_phase == 0) {
        uint16_t mv  = battery_get_mv();
        uint8_t  pct = battery_get_percentage();
        bool     chg = battery_is_charging();
        char buf[32];

        s_tft.fillRect(52, 66, 136, 18, TFT_BLACK);
        s_tft.setTextDatum(TC_DATUM);

        snprintf(buf, sizeof(buf), "   %u%%   ", pct);
        s_tft.setTextColor(chg ? COL_CYBER_CYAN : TFT_GREEN, TFT_BLACK);
        s_tft.drawString(buf, 120, 36, 4);

        snprintf(buf, sizeof(buf), chg ? "%u.%02uV [CHG]" : "VOLTAGE: %u.%02uV",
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
static uint8_t  s_chg_last_hl_seg  = 255;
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
    s_chg_last_hl_seg = 255;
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
    if (now - s_chg_last_frame < 33) return;
    s_chg_last_frame = now;

    uint16_t mv      = battery_get_mv();
    uint8_t  pct     = battery_get_percentage();
    bool     is_full = battery_is_full();

    float phase    = (now % 2000) * (2.0f * PI / 2000.0f);
    uint8_t breath = (uint8_t)((sinf(phase) + 1.0f) * 127.5f);

    uint8_t filled_segs = is_full ? 20 : (uint8_t)((pct + 4) / 5);
    if (filled_segs > 20) filled_segs = 20;
    if (pct == 0) filled_segs = 0;

    uint16_t base_seg_col = is_full ? COL_MINT_MID : COL_DEEP_CYAN;

    if (filled_segs != s_chg_cached_segs || is_full != s_chg_cached_full) {
        for (uint8_t i = 0; i < 20; i++) {
            draw_reactor_segment(i, (i < filled_segs) ? base_seg_col : COL_HUD_DIM);
        }
        s_chg_cached_segs = filled_segs;
        s_chg_last_hl_seg = 255;
    }

    if (is_full) {
        uint8_t highlight_seg = (now / 80) % 20;
        if (s_chg_last_hl_seg < 20 && s_chg_last_hl_seg != highlight_seg) {
            draw_reactor_segment(s_chg_last_hl_seg, COL_MINT_MID);
        }
        draw_reactor_segment(highlight_seg, COL_MINT_GLOW);
        s_chg_last_hl_seg = highlight_seg;
    } else if (filled_segs > 0) {
        uint8_t active_idx = filled_segs - 1;
        uint16_t pulse_col = blend_rgb565(COL_CYBER_CYAN, TFT_WHITE, breath);
        draw_reactor_segment(active_idx, pulse_col);
    }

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

    uint16_t core_col = is_full
        ? blend_rgb565(COL_MINT_MID, COL_MINT_GLOW, breath)
        : blend_rgb565(COL_DARK_CYAN, COL_LAIN_PINK, breath / 2);
    s_tft.drawArc(120, 120, 88, 86, 0,   180, core_col, TFT_BLACK, false);
    s_tft.drawArc(120, 120, 88, 86, 180, 360, core_col, TFT_BLACK, false);

    uint16_t bolt_col = is_full
        ? blend_rgb565(COL_MINT_GLOW, TFT_WHITE, breath)
        : blend_rgb565(COL_CYBER_CYAN, TFT_WHITE, breath);
    s_tft.fillTriangle(124, 48, 113, 62, 121, 62, bolt_col);
    s_tft.fillTriangle(116, 74, 127, 60, 119, 60, bolt_col);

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

    if (abs((int32_t)mv - (int32_t)s_chg_cached_mv) >= 5 || is_full != s_chg_cached_full) {
        s_chg_cached_mv = mv;
        char v_buf[16];
        snprintf(v_buf, sizeof(v_buf), " %u.%02u V ", mv / 1000, (mv % 1000) / 10);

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

        s_tft.fillRect(72, 156, 96, 20, TFT_BLACK);
        s_tft.setTextDatum(MC_DATUM);

        if (is_full) {
            s_tft.setTextColor(COL_LAIN_PINK, TFT_BLACK);
            s_tft.drawString("FULL", 112, 166, 2);
            draw_mini_heart(138, 165, 2, COL_LAIN_PINK);
        } else {
            const char* bars[4] = { "[ >   ]", "[ >>  ]", "[ >>> ]", "[  >> ]" };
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
    static uint8_t  s_last_stage   = 0;
    uint32_t now = millis();
    if (now - s_last_draw_ms < 25) return;
    s_last_draw_ms = now;

    if (hold_ms < BTN_SHORT_PRESS_MS) {
        s_last_stage = 0;
        return;
    }

    uint16_t color;
    uint16_t deg   = 0;
    uint8_t  stage = 1;

    if (hold_ms < BTN_LONG_PRESS_MS) {
        float progress = (float)(hold_ms - BTN_SHORT_PRESS_MS) / (float)(BTN_LONG_PRESS_MS - BTN_SHORT_PRESS_MS);
        if (progress > 1.0f) progress = 1.0f;
        deg   = (uint16_t)(progress * 359);
        color = TFT_CYAN;
        stage = 1;
    } else {
        float progress = (float)(hold_ms - BTN_LONG_PRESS_MS) / (float)(BTN_DEEP_SLEEP_MS - BTN_LONG_PRESS_MS);
        if (progress > 1.0f) progress = 1.0f;
        deg   = (uint16_t)(progress * 359);
        color = TFT_RED;
        stage = (hold_ms >= (BTN_DEEP_SLEEP_MS - 1200)) ? 3 : 2;
    }

    uint16_t start_angle = 180;
    uint16_t end_angle   = (180 + deg) % 360;

    if (deg > 0) {
        s_tft.drawArc(120, 120, 119, 117, start_angle, end_angle, color, TFT_BLACK, false);
    }

    if (deg >= 358) {
        s_tft.drawCircle(120, 120, 119, color);
        s_tft.drawCircle(120, 120, 118, color);
        s_tft.drawCircle(120, 120, 117, color);
    }

    if (stage >= 2 && stage != s_last_stage) {
        s_last_stage = stage;
        s_tft.fillRoundRect(68, 102, 104, 36, 8, 0x1082);
        s_tft.drawRoundRect(68, 102, 104, 36, 8, (stage == 3) ? TFT_RED : TFT_CYAN);
        s_tft.setTextDatum(MC_DATUM);
        s_tft.setTextColor((stage == 3) ? TFT_RED : TFT_CYAN, 0x1082);
        s_tft.drawString((stage == 3) ? "SLEEP..." : "RELEASE: WIFI", 120, 120, 2);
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
    s_osd_active    = true;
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
    s_tft.drawLine(cx, cy + 13, cx, cy + 20, color_rays);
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

    if ((int32_t)(millis() - s_osd_expire_ms) >= 0) {
        s_osd_active = false;
        if (s_is_gif_open) {
            if (s_frameBuffer) {
                push_full_framebuffer();
            } else {
                s_tft.fillCircle(120, 120, 45, TFT_BLACK);
                s_gif.reset();
                s_next_frame_ms = millis();
            }
        } else {
            s_tft.fillCircle(120, 120, 45, TFT_BLACK);
            if (s_current_slot == SLOT_SYSINFO) {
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

    for (int step = 20; step >= 0; step--) {
        uint8_t duty = (uint8_t)((step * step * s_current_brightness_duty) / 400);
        ledcWrite(BACKLIGHT_LEDC_CH, duty);
        delay(8);
    }

    display_sleep();
}
void display_show_low_battery_sleep(void) {
    s_tft.fillScreen(TFT_BLACK);
    s_tft.drawCircle(120, 120, 115, TFT_RED);
    s_tft.drawCircle(120, 120, 113, COL_DEEP_PINK);

    // Иконка разряженной батареи по центру сверху
    s_tft.drawRoundRect(92, 62, 52, 26, 4, TFT_RED);
    s_tft.fillRect(144, 69, 4, 12, TFT_RED);
    s_tft.fillRect(96, 66, 7, 18, TFT_RED);

    s_tft.setTextDatum(MC_DATUM);
    s_tft.setTextColor(TFT_RED, TFT_BLACK);
    s_tft.drawString("LOW BATTERY", 120, 114, 4);

    uint16_t mv = battery_get_mv();
    char buf[24];
    snprintf(buf, sizeof(buf), "%u.%02uV - CHARGE ME", mv / 1000, (mv % 1000) / 10);
    s_tft.setTextColor(TFT_WHITE, TFT_BLACK);
    s_tft.drawString(buf, 120, 146, 2);

    delay(1600);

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