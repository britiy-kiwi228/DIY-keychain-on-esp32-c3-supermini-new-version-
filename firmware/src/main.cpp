#include <Arduino.h>
#include <LittleFS.h>
#include <esp_sleep.h>

#include "config.h"
#include "battery.h"
#include "display_player.h"
#include "web_portal.h"

static void set_state_playback(void);

enum SystemState {
    STATE_PLAYBACK,
    STATE_PORTAL,
    STATE_CHARGING
};

static SystemState s_state              = STATE_PLAYBACK;
static uint8_t     s_active_slot        = 1;
static QrViewMode  s_qr_mode            = QR_MODE_WIFI;
static uint32_t    s_portal_start_ms    = 0;
static bool        s_charging_dismissed = false;
static uint8_t     s_brightness_level   = 0; // 0=40%, 1=75%, 2=100%

// Button non-blocking debouncer state
static uint32_t s_btn_press_ms   = 0;
static bool     s_btn_is_pressed = false;
static bool     s_btn_ignore_rel = false;

static uint8_t get_saved_brightness_duty(void) {
    if (s_brightness_level == 1) return 190; // ~75%
    if (s_brightness_level == 2) return 255; // 100%
    return BACKLIGHT_DUTY_PLAYBACK;          // 102 (40%)
}

// ============================================================================
// POWER ACTIONS & LIGHT SLEEP
// ============================================================================

static void enter_deep_sleep(void) {
    Serial.println(F("[SYSTEM] Entering Low-Power Sleep..."));
    display_show_sleep_animation();
    web_portal_stop();

    while (digitalRead(PIN_BUTTON) == LOW) {
        delay(20);
    }
    delay(100);

    gpio_wakeup_enable((gpio_num_t)PIN_BUTTON, GPIO_INTR_LOW_LEVEL);
    esp_sleep_enable_gpio_wakeup();
    esp_light_sleep_start();
    gpio_wakeup_disable((gpio_num_t)PIN_BUTTON);

    while (digitalRead(PIN_BUTTON) == LOW) {
        delay(20);
    }
    delay(100);

    display_wake();
    display_transition_in();
    set_state_playback();
}

// ============================================================================
// FSM TRANSITIONS
// ============================================================================

static void set_state_playback(void) {
    s_state = STATE_PLAYBACK;
    web_portal_stop();
    display_set_backlight(get_saved_brightness_duty());
    display_open_slot(s_active_slot);
    Serial.printf("[FSM] -> STATE_PLAYBACK (Slot %u)\n", s_active_slot);
}

static void set_state_portal(void) {
    s_state = STATE_PORTAL;
    s_portal_start_ms = millis();
    s_qr_mode = QR_MODE_WIFI;

    web_portal_start(&s_active_slot);
    display_show_qr(s_qr_mode);
    Serial.println(F("[FSM] -> STATE_PORTAL (CPU 160MHz, SoftAP Live)"));
}

static void set_state_charging(void) {
    s_state = STATE_CHARGING;
    web_portal_stop();
    display_enter_charging();
    Serial.println(F("[FSM] -> STATE_CHARGING (Reactor HUD)"));
}

// ============================================================================
// NON-BLOCKING BUTTON ENGINE
// ============================================================================

static void cycle_brightness(void) {
    s_brightness_level = (s_brightness_level + 1) % 3;
    uint8_t duty = get_saved_brightness_duty();
    display_set_backlight(duty);
    display_show_brightness_osd(s_brightness_level);
    Serial.printf("[BRIGHTNESS] Set to level %u (PWM %u)\n", s_brightness_level, duty);
}

static void button_update(void) {
    bool raw_pressed = (digitalRead(PIN_BUTTON) == LOW);
    uint32_t now = millis();
    static uint32_t s_last_release_ms = 0;
    static uint8_t  s_pending_clicks  = 0;

    if (raw_pressed && !s_btn_is_pressed) {
        s_btn_is_pressed = true;
        s_btn_press_ms   = now;
        s_btn_ignore_rel = false;
    } 
    else if (raw_pressed && s_btn_is_pressed) {
        uint32_t duration = now - s_btn_press_ms;

        if (duration >= BTN_SHORT_PRESS_MS && !s_btn_ignore_rel) {
            display_draw_hold_progress(duration);
        }

        if (duration >= BTN_DEEP_SLEEP_MS && !s_btn_ignore_rel) {
            s_btn_ignore_rel = true;
            s_pending_clicks = 0;
            enter_deep_sleep();
        }
    } 
    else if (!raw_pressed && s_btn_is_pressed) {
        uint32_t duration = now - s_btn_press_ms;
        s_btn_is_pressed  = false;

        if (s_btn_ignore_rel) return;

        // 1. Короткий клик (< 500 мс)
        if (duration >= BTN_DEBOUNCE_MS && duration < BTN_SHORT_PRESS_MS) {
            if (s_state == STATE_PLAYBACK) {
                s_pending_clicks++;
                s_last_release_ms = now;
            } else if (s_state == STATE_PORTAL) {
                s_qr_mode = (s_qr_mode == QR_MODE_WIFI) ? QR_MODE_URL : QR_MODE_WIFI;
                display_show_qr(s_qr_mode);
            } else if (s_state == STATE_CHARGING) {
                s_charging_dismissed = true;
                display_transition_out();
                display_transition_in();
                set_state_playback();
            }
        } 
        // 2. Отмена удержания (0.5с .. 2.5с)
        else if (duration >= BTN_SHORT_PRESS_MS && duration < BTN_LONG_PRESS_MS) {
            s_pending_clicks = 0;
            if (s_state == STATE_PLAYBACK) {
                display_open_slot(s_active_slot);
            } else if (s_state == STATE_PORTAL) {
                display_show_qr(s_qr_mode);
            } else if (s_state == STATE_CHARGING) {
                display_enter_charging();
            }
        }
        // 3. Удержание 2.5с .. 7.0с — переключение Wi-Fi портала
        else if (duration >= BTN_LONG_PRESS_MS && duration < BTN_DEEP_SLEEP_MS) {
            s_pending_clicks = 0;
            if (s_state == STATE_PLAYBACK || s_state == STATE_CHARGING) set_state_portal();
            else if (s_state == STATE_PORTAL) set_state_playback();
        }
    }

    if (s_pending_clicks > 0 && (now - s_last_release_ms > 300)) {
        if (s_pending_clicks == 1) {
            display_transition_out();
            s_active_slot = (s_active_slot % TOTAL_SLOTS) + 1;
            Serial.printf("[BUTTON] Switch slot -> %u\n", s_active_slot);
            display_transition_in();
            display_open_slot(s_active_slot);
        } else if (s_pending_clicks >= 2) {
            cycle_brightness();
        }
        s_pending_clicks = 0;
    }
}

// ============================================================================
// ARDUINO SETUP & LOOP
// ============================================================================
void setup() {
    Serial.begin(115200);
    Serial.setTxTimeoutMs(0);
    delay(700);

    pinMode(PIN_BUTTON, INPUT_PULLUP);
    battery_init();
    display_init();

    if (!LittleFS.begin(true, "/littlefs", 10, "littlefs")) {
        Serial.println(F("[FS] LittleFS Mount Failed! Formatted new partition."));
    }

    if (battery_is_charging()) {
        set_state_charging();
    } else {
        set_state_playback();
    }
}

void loop() {
    uint32_t now = millis();

    // --- 1. TELEMETRY & SOFTWARE CHARGING DETECTION ---
    battery_update();

    static uint32_t s_last_charge_fsm_ms = 0;
    if (now - s_last_charge_fsm_ms >= 250) {
        s_last_charge_fsm_ms = now;
        bool is_charging = battery_is_charging();

        if (!is_charging) {
            s_charging_dismissed = false;
            if (s_state == STATE_CHARGING) {
                display_transition_out();
                display_transition_in();
                set_state_playback();
            }
        } else if (s_state == STATE_PLAYBACK && !s_charging_dismissed) {
            set_state_charging();
        }
    }

    display_update_osd();

    // --- 2. TACTILE BUTTON DEBOUNCER ---
    button_update();

    // --- 3. DETERMINISTIC FSM EXECUTION ---
    switch (s_state) {
        case STATE_PLAYBACK: {
            if ((!s_btn_is_pressed || (now - s_btn_press_ms < BTN_SHORT_PRESS_MS)) && !display_is_osd_active()) {
                if (s_active_slot == 4) {
                    display_update_system_info();
                } else {
                    display_update_playback();
                }
            }
            break;
        }

        case STATE_PORTAL: {
            web_portal_update();
            if (!web_portal_has_clients()) {
                if (now - s_portal_start_ms > PORTAL_TIMEOUT_MS) {
                    Serial.println(F("[PORTAL] Auto-timeout elapsed. Exiting portal."));
                    set_state_playback();
                }
            } else {
                s_portal_start_ms = now;
            }
            break;
        }

        case STATE_CHARGING: {
            if (!s_btn_is_pressed || (now - s_btn_press_ms < BTN_SHORT_PRESS_MS)) {
                display_update_charging();
            }
            break;
        }
    }
}