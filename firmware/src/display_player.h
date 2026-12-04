#pragma once
#include <Arduino.h>

enum QrViewMode {
    QR_MODE_WIFI = 0,
    QR_MODE_URL  = 1
};

void display_init(void);
void display_set_backlight(uint8_t duty);
void display_set_temp_backlight(uint8_t duty);
void display_sleep(void);
void display_wake(void);
void display_show_low_battery_sleep(void);
// Playback routines
void display_open_slot(uint8_t slot);
void display_update_playback(void);
void display_show_placeholder(uint8_t slot);

// QR Portal routines
void display_show_qr(QrViewMode mode);

// System Info (Slot 4)
void display_show_system_info(void);
void display_update_system_info(void);

// Charging Screen (Cyberpunk Reactor HUD)
void display_enter_charging(void);
void display_update_charging(void);

// Visual FX & OSD
void display_draw_hold_progress(uint32_t hold_ms);
void display_transition_out(void);
void display_transition_in(void);
void display_show_brightness_osd(uint8_t level);
void display_update_osd(void);
bool display_is_osd_active(void);
void display_show_sleep_animation(void);