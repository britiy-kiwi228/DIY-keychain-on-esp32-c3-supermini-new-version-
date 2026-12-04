#include <Arduino.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <esp_sleep.h>
#include <driver/gpio.h>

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

static Preferences s_prefs;

static SystemState s_state               = STATE_PLAYBACK;
static uint8_t     s_active_slot         = 1;
static uint8_t     s_saved_slot          = 1;
static QrViewMode  s_qr_mode             = QR_MODE_WIFI;
static uint32_t    s_portal_start_ms     = 0;
static bool        s_charging_dismissed  = false;
static uint8_t     s_brightness_level    = 0; // 0=40%, 1=75%, 2=100%

// Button engine state
static uint32_t s_btn_press_ms       = 0;
static bool     s_btn_is_pressed     = false;
static bool     s_btn_ignore_rel     = false;
static uint32_t s_btn_cooldown_until = 0;

static uint8_t get_saved_brightness_duty(void) {
    if (s_brightness_level == 1) return 190; // ~75%
    if (s_brightness_level == 2) return 255; // 100%
    return BACKLIGHT_DUTY_PLAYBACK;          // 102 (40%)
}

static void save_settings_if_changed(void) {
    if (s_prefs.getUChar("slot", 1) != s_active_slot) {
        s_prefs.putUChar("slot", s_active_slot);
    }
    if (s_prefs.getUChar("bright", 0) != s_brightness_level) {
        s_prefs.putUChar("bright", s_brightness_level);
    }
    s_saved_slot = s_active_slot;
}

// ============================================================================
// POWER ACTIONS & SLEEP
// ============================================================================

static bool s_slept_due_to_low_bat = false;

static void enter_sleep_mode(bool due_to_low_battery) {
    Serial.println(due_to_low_battery
        ? F("[POWER] Critical low battery! Entering protective Sleep...")
        : F("[SYSTEM] Saving state and entering Sleep..."));

    s_slept_due_to_low_bat = due_to_low_battery;
    save_settings_if_changed();
    s_prefs.end();

    if (due_to_low_battery) {
        display_show_low_battery_sleep();
    } else {
        display_show_sleep_animation();
    }
    web_portal_stop();

    while (digitalRead(PIN_BUTTON) == LOW) {
        delay(20);
    }
    delay(120);

#if (PIN_BUTTON >= 0 && PIN_BUTTON <= 5)
    gpio_pullup_en((gpio_num_t)PIN_BUTTON);
    gpio_pulldown_dis((gpio_num_t)PIN_BUTTON);
    gpio_hold_en((gpio_num_t)PIN_BUTTON);
    esp_deep_sleep_enable_gpio_wakeup(1ULL << PIN_BUTTON, ESP_GPIO_WAKEUP_GPIO_LOW);
    esp_deep_sleep_start();
#else
    gpio_wakeup_enable((gpio_num_t)PIN_BUTTON, GPIO_INTR_LOW_LEVEL);
    esp_sleep_enable_gpio_wakeup();
    esp_light_sleep_start();
    gpio_wakeup_disable((gpio_num_t)PIN_BUTTON);

    while (digitalRead(PIN_BUTTON) == LOW) {
        delay(20);
    }
    delay(100);

    s_prefs.begin("keychain", false);
    battery_resync();
    display_wake();

    // Если уснули по разряду, кабель не подключили и АКБ всё ещё ниже порога гистерезиса —
    // показываем предупреждение и сразу возвращаемся в сон без риска краша
    if (s_slept_due_to_low_bat && !battery_is_charging() && battery_get_mv() < BAT_LOW_WAKE_HYST_MV) {
        enter_sleep_mode(true);
        return;
    }

    s_slept_due_to_low_bat = false;
    display_transition_in();
    set_state_playback();
#endif
}

// ============================================================================
// FSM TRANSITIONS
// ============================================================================

static void set_state_playback(void) {
    if (s_state == STATE_PORTAL && battery_is_charging()) {
        s_charging_dismissed = true;
    }

    s_state = STATE_PLAYBACK;
    web_portal_stop();
    save_settings_if_changed();
    display_set_backlight(get_saved_brightness_duty());
    display_open_slot(s_active_slot);
    s_btn_cooldown_until = millis() + 350;
    Serial.printf("[FSM] -> STATE_PLAYBACK (Slot %u)\n", s_active_slot);
}

static void set_state_portal(void) {
    s_state = STATE_PORTAL;
    s_portal_start_ms = millis();
    s_qr_mode = QR_MODE_WIFI;

    web_portal_start(&s_active_slot);
    display_show_qr(s_qr_mode);
    s_btn_cooldown_until = millis() + 350;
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
    save_settings_if_changed();
    uint8_t duty = get_saved_brightness_duty();
    display_set_backlight(duty);
    display_show_brightness_osd(s_brightness_level);
    battery_notify_load_change(1200);
    Serial.printf("[BRIGHTNESS] Set to level %u (PWM %u)\n", s_brightness_level, duty);
}

static void button_update(void) {
    uint32_t now = millis();
    static uint32_t s_last_release_ms = 0;
    static uint8_t  s_pending_clicks  = 0;

    if ((int32_t)(s_btn_cooldown_until - now) > 0) {
        s_btn_is_pressed = false;
        s_pending_clicks = 0;
        return;
    }

    bool raw_pressed = (digitalRead(PIN_BUTTON) == LOW);

    if (raw_pressed && !s_btn_is_pressed) {
        s_btn_is_pressed = true;
        s_btn_press_ms   = now;
        s_btn_ignore_rel = false;
    }
    else if (raw_pressed && s_btn_is_pressed) {
        uint32_t duration = now - s_btn_press_ms;

        if (duration >= BTN_SHORT_PRESS_MS && !s_btn_ignore_rel) {
            s_pending_clicks = 0;
            display_draw_hold_progress(duration);
        }

        if (duration >= BTN_DEEP_SLEEP_MS && !s_btn_ignore_rel) {
            s_btn_ignore_rel = true;
            s_pending_clicks = 0;
            enter_sleep_mode(false);
        }
    }
    else if (!raw_pressed && s_btn_is_pressed) {
        uint32_t duration = now - s_btn_press_ms;
        s_btn_is_pressed  = false;

        if (!s_btn_ignore_rel) {
            // 1. Короткий клик (30 мс .. 500 мс)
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
                if (s_state == STATE_PLAYBACK || s_state == STATE_CHARGING) {
                    set_state_portal();
                } else if (s_state == STATE_PORTAL) {
                    set_state_playback();
                }
            }
        }
    }

    if (s_pending_clicks > 0 && !s_btn_is_pressed && (now - s_last_release_ms > 300)) {
        if (s_pending_clicks == 1) {
            display_transition_out();
            s_active_slot = (s_active_slot % TOTAL_SLOTS) + 1;
            save_settings_if_changed();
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
    setCpuFrequencyMhz(80);
    Serial.begin(115200);
    Serial.setTxTimeoutMs(0);

    gpio_hold_dis((gpio_num_t)PIN_BUTTON);
    pinMode(PIN_BUTTON, INPUT_PULLUP);

    bool woke_from_deep_sleep = (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_GPIO);
    if (woke_from_deep_sleep) {
        while (digitalRead(PIN_BUTTON) == LOW) {
            delay(20);
        }
        delay(80);
    } else {
        delay(400);
    }

    s_prefs.begin("keychain", false);
    s_active_slot = s_prefs.getUChar("slot", 1);
    if (s_active_slot < 1 || s_active_slot > TOTAL_SLOTS) s_active_slot = 1;
    s_saved_slot = s_active_slot;

    s_brightness_level = s_prefs.getUChar("bright", 0);
    if (s_brightness_level > 2) s_brightness_level = 0;

    battery_init();
    display_init();
    display_set_backlight(get_saved_brightness_duty());

    if (!LittleFS.begin(true, "/littlefs", 10, "littlefs")) {
        Serial.println(F("[FS] LittleFS Mount Failed! Formatted new partition."));
    }

    if (woke_from_deep_sleep) {
        display_transition_in();
    }

    if (battery_is_charging()) {
        set_state_charging();
    } else {
        set_state_playback();
    }
}

void loop() {
    uint32_t now = millis();

    // --- 1. TELEMETRY & CHARGING FSM ---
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
    // --- 1.5. LOW-BATTERY PROTECTIVE AUTO-SLEEP ---
    if (!battery_is_charging() && battery_is_critical_low()) {
        if (s_state != STATE_PORTAL || battery_get_mv() <= BAT_LOW_EMERGENCY_MV) {
            enter_sleep_mode(true);
            return;
        }
    }

    display_update_osd();

    // --- 2. TACTILE BUTTON ENGINE ---
    button_update();

    // --- 3. DETERMINISTIC FSM EXECUTION ---
    switch (s_state) {
        case STATE_PLAYBACK: {
            if ((!s_btn_is_pressed || (now - s_btn_press_ms < BTN_SHORT_PRESS_MS)) && !display_is_osd_active()) {
                if (s_active_slot == SLOT_SYSINFO) {
                    display_update_system_info();
                } else {
                    display_update_playback();
                }
            }
            break;
        }

        case STATE_PORTAL: {
            web_portal_update();
            if (s_active_slot != s_saved_slot) {
                save_settings_if_changed();
            }
            if (!web_portal_has_clients()) {
                if (now - s_portal_start_ms > PORTAL_TIMEOUT_MS) {
                    Serial.println(F("[PORTAL] Auto-timeout elapsed. Exiting portal."));
                    set_state_playback();
                }
            } else {
                s_portal_start_ms = now;
            }
            if (web_portal_should_exit()) {
                Serial.println(F("[PORTAL] Exit requested from web UI"));
                web_portal_stop();
                display_transition_out();
                display_transition_in();
                set_state_playback();
                return;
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