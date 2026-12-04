#pragma once
#include <Arduino.h>

// --- 1. DISPLAY HARDWARE SPI PINOUT (GC9A01 240x240) ---
#define TFT_SCLK          4   // SPI Clock (SCK)
#define TFT_MOSI          6   // SPI MOSI / SDA
#define TFT_CS            7   // SPI Chip Select (CS)
#define TFT_DC            5   // Data / Command (DC)
#define TFT_RST           3   // Hardware Reset (RES)
#define TFT_BLK           2   // Backlight LED (LEDC PWM)

// --- 2. INPUTS & TELEMETRY PINOUT ---
#define PIN_BUTTON        10  // Tactile push button to GND (INPUT_PULLUP)
#define PIN_BAT_ADC       0   // ADC1_CH0 (Battery voltage divider 100k / 100k)

// --- 3. BATTERY ADC CALIBRATION ---
// При 3.70В по мультиметру сырой АЦП выдавал 3.95В -> смещение -250 мВ
#define BAT_ADC_CAL_OFFSET_MV      (-250)
#define BAT_ADC_CAL_SCALE_PERMILLE 1000   // 1000 = 1.000 (подстройка наклона при необходимости)

// --- 4. HARDWARE PWM BACKLIGHT (LEDC) ---
#define BACKLIGHT_LEDC_CH       0
#define BACKLIGHT_LEDC_FREQ     5000  // 5 kHz prevents audible coil whine
#define BACKLIGHT_LEDC_RES      8     // 8-bit resolution (0..255)
#define BACKLIGHT_DUTY_PLAYBACK 102   // 40% duty cycle
#define BACKLIGHT_DUTY_PORTAL   200   // ~78% duty cycle for QR scanning
#define BACKLIGHT_DUTY_CHARGING 115  // ~45% duty cycle for charging HUD
#define BACKLIGHT_DUTY_OFF      0     // 0% (off)

// --- 5. WI-FI & CAPTIVE PORTAL CONSTANTS ---
#define AP_SSID           "WIRED_KEYCHAIN"
#define AP_PASS           "love_keychain"
#define AP_IP_STR         "192.168.4.1"
#define HTTP_PORT         80
#define PORTAL_TIMEOUT_MS 300000UL    // 5 minutes auto-timeout

// --- 6. TIMING CONSTANTS & THRESHOLDS ---
#define BTN_DEBOUNCE_MS       30UL    // Button contact debounce threshold
#define BTN_SHORT_PRESS_MS    500UL   // Short click (< 500ms)
#define BTN_LONG_PRESS_MS     2500UL  // Long press (2.5s) to enter/exit Portal mode
#define BTN_DEEP_SLEEP_MS     7000UL  // Extra-long press (> 7.0s) to enter Sleep

// --- 7. STORAGE & SLOTS ---
// --- 7. STORAGE & SLOTS ---
#define MEDIA_SLOTS       3   // Слоты 1..3 для GIF / BIN
#define SLOT_SYSINFO      4   // Слот 4 — экран System Info
#define TOTAL_SLOTS       4
// --- 8. BATTERY PROTECTION (LOW-BATTERY AUTO-SLEEP) ---
#define BAT_LOW_CUTOFF_MV         3260    // Порог автосна под нагрузкой (3.26 В = 0%)
#define BAT_LOW_EMERGENCY_MV      3150    // Аварийный порог (даже в Wi-Fi портале, защита от brownout)
#define BAT_LOW_WAKE_HYST_MV      3340    // Гистерезис пробуждения после автосна по разряду (3.34 В)
#define BAT_LOW_CONFIRM_MS        8000UL  // Непрерывное время ниже порога (8 сек)