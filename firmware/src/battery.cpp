#include "battery.h"
#include "config.h"
#include <Arduino.h>
#include <soc/usb_serial_jtag_reg.h>

// Подъём напряжения на клеммах под током TP4056 (для корректного расчёта процента)
#define CHARGE_VOLTAGE_RISE_MV   110

#define FAST_HIST_LEN            15

static uint16_t s_fast_mv                  = 3800;
static uint16_t s_slow_mv                  = 3800;
static uint16_t s_fast_hist[FAST_HIST_LEN] = {0};
static uint8_t  s_hist_idx                 = 0;

static bool     s_is_charging              = false;
static bool     s_is_full                  = false;
static uint32_t s_last_sample_ms           = 0;
static uint32_t s_last_sof_frame           = 0;
static uint8_t  s_pc_ticks                 = 0;

// Честный замер батареи без занижения калибровки
static uint16_t read_calibrated_bat_mv(void) {
    uint32_t sum = 0;
    for (int i = 0; i < 16; i++) {
        sum += analogReadMilliVolts(PIN_BAT_ADC);
    }
    // Делитель 100к / 100к делит ровно пополам, умножаем на 2:
    return (uint16_t)((sum / 16) * 2);
}

// Таблица перевода реальных вольт в процент емкости Li-Po 1S
static uint8_t ocv_to_percent(uint16_t ocv_mv) {
    if (ocv_mv >= 4180) return 100;
    if (ocv_mv <= 3300) return 0;

    static const uint16_t v_pts[] = { 3300, 3500, 3620, 3700, 3750, 3800, 3850, 3920, 4000, 4100, 4180 };
    static const uint8_t  p_pts[] = {    0,    5,   12,   22,   34,   48,   60,   72,   83,   94,  100 };
    const int n = sizeof(v_pts) / sizeof(v_pts[0]);

    for (int i = 0; i < n - 1; i++) {
        if (ocv_mv <= v_pts[i + 1]) {
            uint16_t v0 = v_pts[i], v1 = v_pts[i + 1];
            uint8_t  p0 = p_pts[i], p1 = p_pts[i + 1];
            return (uint8_t)(p0 + ((uint32_t)(ocv_mv - v0) * (p1 - p0)) / (v1 - v0));
        }
    }
    return 100;
}

void battery_init(void) {
    pinMode(PIN_BAT_ADC, INPUT);
    analogSetAttenuation(ADC_11db);

    uint16_t init_mv = read_calibrated_bat_mv();
    s_fast_mv = init_mv;
    s_slow_mv = init_mv;
    for (int i = 0; i < FAST_HIST_LEN; i++) {
        s_fast_hist[i] = init_mv;
    }

    s_last_sof_frame = READ_PERI_REG(USB_SERIAL_JTAG_FRAM_NUM_REG) & 0x7FF;
    s_last_sample_ms = millis();
}

void battery_update(void) {
    uint32_t now = millis();
    if (now - s_last_sample_ms < 100) return;
    s_last_sample_ms = now;

    // 1. Сглаживание показаний батареи
    uint16_t raw_mv = read_calibrated_bat_mv();
    s_fast_mv = (uint16_t)((s_fast_mv * 3 + raw_mv) / 4);
    s_slow_mv = (uint16_t)((s_slow_mv * 15 + raw_mv) / 16);

    uint16_t oldest_mv = s_fast_hist[s_hist_idx];
    s_fast_hist[s_hist_idx] = s_fast_mv;
    s_hist_idx = (s_hist_idx + 1) % FAST_HIST_LEN;

    int32_t delta_1500ms = (int32_t)s_fast_mv - (int32_t)oldest_mv;

    // 2. ДЕТЕКТОР ПК / НОУТБУКА (через SOF и регистры встроенного USB)
    uint32_t sof_now = READ_PERI_REG(USB_SERIAL_JTAG_FRAM_NUM_REG) & 0x7FF;
    if (sof_now != s_last_sof_frame) {
        s_last_sof_frame = sof_now;
        s_pc_ticks = 8; // держим флаг 800 мс
    } else if (s_pc_ticks > 0) {
        s_pc_ticks--;
    }
    bool pc_connected = (s_pc_ticks > 0);

    // 3. ДЕТЕКТОР БЛОКА ПИТАНИЯ / ЗАРЯДКИ (по динамике напряжения на B+)
    static bool s_volt_detected = false;

    if (!s_volt_detected) {
        // Подключение: резкий скачок вверх (+35 мВ) под током TP4056 или напряжение выше 4.14В
        if (delta_1500ms >= 35 || s_fast_mv >= 4140) {
            s_volt_detected = true;
        }
    } else {
        // Отключение: резкая просадка вниз (-35 мВ) при снятии зарядного тока
        if (delta_1500ms <= -35 && s_fast_mv < 4150) {
            s_volt_detected = false;
        }
    }

    // Итоговый статус зарядки
    s_is_charging = pc_connected || s_volt_detected;

    // Определение окончания заряда
    if (!s_is_charging) {
        s_is_full = false;
    } else if (s_slow_mv >= 4180) {
        s_is_full = true;
    } else if (s_slow_mv < 4120) {
        s_is_full = false;
    }
}

uint16_t battery_get_mv(void) {
    return s_slow_mv;
}

uint8_t battery_get_percentage(void) {
    if (s_is_full) return 100;

    int32_t ocv_mv = (int32_t)s_slow_mv;
    // Когда идёт зарядка, вычитаем поправку на скачок под током, чтобы проценты не прыгали
    if (s_is_charging && ocv_mv < 4180) {
        ocv_mv -= CHARGE_VOLTAGE_RISE_MV;
        if (ocv_mv < 3300) ocv_mv = 3300;
    }

    return ocv_to_percent((uint16_t)ocv_mv);
}

bool battery_is_charging(void) {
    return s_is_charging;
}

bool battery_is_full(void) {
    return s_is_full;
}