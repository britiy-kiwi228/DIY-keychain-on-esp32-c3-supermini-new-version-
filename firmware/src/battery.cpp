#include "battery.h"
#include "config.h"
#include <Arduino.h>
#include <soc/usb_serial_jtag_reg.h>

// Фиксированная точка Q10 (1 мВ = 1024 единицы) — полностью исключает замерзание EMA-фильтра
static int32_t  s_fast_q10          = 3800 << 10;
static int32_t  s_slow_q10          = 3800 << 10;
static uint16_t s_charge_peak_mv    = 3800;
static uint16_t s_discharge_min_mv  = 3800;

static uint8_t  s_display_percent   = 50;
static bool     s_is_charging       = false;
static bool     s_is_full           = false;
static bool     s_critical_low      = false;

static uint32_t s_last_sof_frame    = 0;
static uint32_t s_last_poll_ms      = 0;
static uint32_t s_last_pct_tick     = 0;
static uint32_t s_blank_until_ms    = 0;
static uint32_t s_last_cpu_mhz      = 80;

static uint8_t  s_pc_ticks          = 0;
static bool     s_prev_pc_conn      = false;

// Счётчики подтверждения
static uint8_t  s_plug_step_cnt     = 0;
static uint8_t  s_plug_rise_cnt     = 0;
static uint8_t  s_unplug_step_cnt   = 0;
static uint8_t  s_unplug_peak_cnt   = 0;
static uint8_t  s_full_hold_ticks   = 0;
static uint16_t s_low_bat_ticks     = 0;

static inline uint16_t q10_to_mv(int32_t q10) {
    if (q10 <= 0) return 0;
    return (uint16_t)((q10 + 512) >> 10);
}

// Усечённое среднее по 32 замерам (отбрасываем 8 мин. и 8 макс. выбросов)
// Напряжение АКБ = напряжение на GPIO 0 * 2
static uint16_t read_hardware_bat_mv(void) {
    constexpr int N = 32;
    uint16_t samples[N];

    for (int i = 0; i < N; i++) {
        samples[i] = (uint16_t)analogReadMilliVolts(PIN_BAT_ADC);
    }

    for (int i = 1; i < N; i++) {
        uint16_t key = samples[i];
        int j = i - 1;
        while (j >= 0 && samples[j] > key) {
            samples[j + 1] = samples[j];
            j--;
        }
        samples[j + 1] = key;
    }

    uint32_t sum = 0;
    for (int i = 8; i < 24; i++) {
        sum += samples[i];
    }

    uint32_t pin_mv = (sum + 8) / 16;
    uint32_t bat_mv = pin_mv * 2;
    if (bat_mv > 5000) bat_mv = 5000;
    return (uint16_t)bat_mv;
}

// Кривая Li-Po (3.30 В .. 4.18 В)
static uint8_t raw_mv_to_percent(uint16_t mv, bool charging) {
    if (mv >= 4180) return 100;
    if (mv <= 3300) return 0;

    int32_t eff_mv = mv;
    if (charging) {
        int32_t rise = 70;
        if (eff_mv > 4050) {
            rise = ((4180 - eff_mv) * 70) / 130;
            if (rise < 0) rise = 0;
        }
        eff_mv -= rise;
        if (eff_mv < 3300) eff_mv = 3300;
    }

    static const uint16_t v_pts[] = { 3300, 3500, 3620, 3700, 3750, 3800, 3850, 3920, 4000, 4100, 4180 };
    static const uint8_t  p_pts[] = {    0,    5,   12,   22,   34,   48,   60,   72,   83,   94,  100 };
    const int n = sizeof(v_pts) / sizeof(v_pts[0]);

    for (int i = 0; i < n - 1; i++) {
        if (eff_mv <= v_pts[i + 1]) {
            uint16_t v0 = v_pts[i], v1 = v_pts[i + 1];
            uint8_t  p0 = p_pts[i], p1 = p_pts[i + 1];
            return (uint8_t)(p0 + ((uint32_t)(eff_mv - v0) * (p1 - p0)) / (v1 - v0));
        }
    }
    return 100;
}

static bool detect_usb_host_boot(void) {
    uint32_t sof1 = READ_PERI_REG(USB_SERIAL_JTAG_FRAM_NUM_REG) & 0x7FF;
    delay(5);
    uint32_t sof2 = READ_PERI_REG(USB_SERIAL_JTAG_FRAM_NUM_REG) & 0x7FF;
    s_last_sof_frame = sof2;
    return (sof1 != sof2);
}

static void reset_confirm_counters(void) {
    s_plug_step_cnt   = 0;
    s_plug_rise_cnt   = 0;
    s_unplug_step_cnt = 0;
    s_unplug_peak_cnt = 0;
}

static void enter_charging_state(uint16_t mv) {
    s_is_charging      = true;
    s_is_full          = false;
    s_critical_low     = false;
    s_low_bat_ticks    = 0;
    s_full_hold_ticks  = 0;
    s_slow_q10         = s_fast_q10;
    s_charge_peak_mv   = mv;
    reset_confirm_counters();
}

static void exit_charging_state(uint16_t mv) {
    s_is_charging      = false;
    s_is_full          = false;
    s_full_hold_ticks  = 0;
    s_slow_q10         = s_fast_q10;
    s_discharge_min_mv = mv;
    reset_confirm_counters();
}

extern "C" {

void battery_notify_load_change(uint32_t blank_ms) {
    uint32_t until = millis() + blank_ms;
    if ((int32_t)(until - s_blank_until_ms) > 0) {
        s_blank_until_ms = until;
    }
}

void battery_resync(void) {
    uint16_t v = read_hardware_bat_mv();
    s_fast_q10 = (int32_t)v << 10;
    s_slow_q10 = s_fast_q10;

    bool pc_now = detect_usb_host_boot();
    s_pc_ticks     = pc_now ? 3 : 0;
    s_prev_pc_conn = pc_now;

    s_is_charging      = pc_now || (v >= 4210);
    s_charge_peak_mv   = v;
    s_discharge_min_mv = v;
    s_is_full          = s_is_charging && (v >= 4185);
    s_full_hold_ticks  = s_is_full ? 4 : 0;
    s_display_percent  = s_is_full ? 100 : raw_mv_to_percent(v, s_is_charging);

    s_low_bat_ticks    = 0;
    s_critical_low     = false;
    reset_confirm_counters();

    uint32_t now = millis();
    s_last_poll_ms  = now;
    s_last_pct_tick = now;
    s_last_cpu_mhz  = getCpuFrequencyMhz();
    battery_notify_load_change(1200);
}

void battery_init(void) {
    pinMode(PIN_BAT_ADC, INPUT);
    analogSetAttenuation(ADC_11db);
    battery_resync();
}

void battery_update(void) {
    uint32_t now = millis();
    uint32_t dt  = now - s_last_poll_ms;
    if (dt < 80) return;
    s_last_poll_ms = now;

    if (dt > 2000) {
        battery_resync();
        return;
    }

    uint32_t cpu_mhz = getCpuFrequencyMhz();
    if (cpu_mhz != s_last_cpu_mhz) {
        s_last_cpu_mhz = cpu_mhz;
        battery_notify_load_change(2000);
    }

    uint16_t raw_mv = read_hardware_bat_mv();
    int32_t  raw_q10 = (int32_t)raw_mv << 10;

    // Быстрый фильтр (тау ~0.25с)
    s_fast_q10 += (raw_q10 - s_fast_q10) >> 2;
    uint16_t fast_mv = q10_to_mv(s_fast_q10);

    // 1. Цифровой детектор USB-хоста (ПК / ноутбук) по кадрам SOF
    uint32_t sof_now = READ_PERI_REG(USB_SERIAL_JTAG_FRAM_NUM_REG) & 0x7FF;
    if (sof_now != s_last_sof_frame) {
        s_last_sof_frame = sof_now;
        s_pc_ticks = 3;
    } else if (s_pc_ticks > 0) {
        s_pc_ticks--;
    }
    bool pc_connected      = (s_pc_ticks > 0);
    bool pc_unplugged_edge = (s_prev_pc_conn && !pc_connected);
    s_prev_pc_conn         = pc_connected;

    if (pc_connected && !s_is_charging) {
        enter_charging_state(fast_mv);
    } else if (pc_unplugged_edge && s_is_charging) {
        exit_charging_state(fast_mv);
        battery_notify_load_change(1500);
    }

    // 2. Аналоговый детектор для сетевых ЗУ и повербанков
    bool blanked = ((int32_t)(s_blank_until_ms - now) > 0);

    if (blanked) {
        s_slow_q10         = s_fast_q10;
        s_charge_peak_mv   = fast_mv;
        s_discharge_min_mv = fast_mv;
        reset_confirm_counters();
    } else {
        uint16_t slow_mv = q10_to_mv(s_slow_q10);
        int32_t  step_mv = (int32_t)fast_mv - (int32_t)slow_mv;

        if (!s_is_charging) {
            if (fast_mv < s_discharge_min_mv) {
                s_discharge_min_mv = fast_mv;
            }

            int32_t plug_thresh   = (slow_mv >= 4050) ? 15 : 24;
            int32_t rise_from_min = (int32_t)fast_mv - (int32_t)s_discharge_min_mv;

            if (step_mv >= plug_thresh) s_plug_step_cnt++;
            else                        s_plug_step_cnt = 0;

            if (rise_from_min >= 25)    s_plug_rise_cnt++;
            else                        s_plug_rise_cnt = 0;

            if (s_plug_step_cnt >= 2 || s_plug_rise_cnt >= 5) {
                enter_charging_state(fast_mv);
            } else if (s_plug_step_cnt == 0) {
                s_slow_q10 += (s_fast_q10 - s_slow_q10) >> 7;
            }
        } else if (!pc_connected) {
            if (fast_mv > s_charge_peak_mv) {
                s_charge_peak_mv = fast_mv;
            }

            int32_t drop_from_peak = (int32_t)s_charge_peak_mv - (int32_t)fast_mv;

            if (step_mv <= -20)       s_unplug_step_cnt++;
            else                      s_unplug_step_cnt = 0;

            if (drop_from_peak >= 18) s_unplug_peak_cnt++;
            else                      s_unplug_peak_cnt = 0;

            if (s_unplug_step_cnt >= 2 || s_unplug_peak_cnt >= 3 || fast_mv < 3220) {
                exit_charging_state(fast_mv);
                battery_notify_load_change(1500);
            } else if (s_unplug_step_cnt == 0 && s_unplug_peak_cnt == 0) {
                s_slow_q10 += (s_fast_q10 - s_slow_q10) >> 7;
            }
        } else {
            if (fast_mv > s_charge_peak_mv) {
                s_charge_peak_mv = fast_mv;
            }
            s_slow_q10 += (s_fast_q10 - s_slow_q10) >> 7;
        }
    }

    // 3. Защита от глубокого разряда (без ложных срабатываний от просадок)
    if (s_is_charging || pc_connected) {
        s_low_bat_ticks = 0;
        s_critical_low  = false;
    } else if (!blanked) {
        uint16_t slow_mv = q10_to_mv(s_slow_q10);
        constexpr uint16_t target_ticks = (uint16_t)(BAT_LOW_CONFIRM_MS / 80);

        if (fast_mv <= BAT_LOW_EMERGENCY_MV) {
            // Аварийный порог (защита от brownout) — подтверждается за ~2 сек
            s_low_bat_ticks += 4;
        } else if (fast_mv <= BAT_LOW_CUTOFF_MV && slow_mv <= (BAT_LOW_CUTOFF_MV + 20)) {
            // Устойчивый разряд — требуем 8 секунд подряд ниже порога
            s_low_bat_ticks++;
        } else if (fast_mv > (BAT_LOW_CUTOFF_MV + 15)) {
            // Напряжение отскочило вверх (была просто кратковременная просадка) — сброс!
            s_low_bat_ticks = 0;
            s_critical_low  = false;
        }

        if (s_low_bat_ticks >= target_ticks) {
            s_low_bat_ticks = target_ticks;
            s_critical_low  = true;
        }
    }

    // 4. Плавный монотонный расчёт процентов (раз в 1.5с)
    if (now - s_last_pct_tick >= 1500) {
        s_last_pct_tick = now;

        if (s_is_charging && fast_mv >= 4170) {
            if (s_full_hold_ticks < 4) s_full_hold_ticks++;
            if (s_full_hold_ticks >= 4) {
                s_is_full = true;
                s_display_percent = 100;
                return;
            }
        } else if (!s_is_charging || fast_mv < 4135) {
            s_is_full = false;
            s_full_hold_ticks = 0;
        }

        uint8_t target_pct = raw_mv_to_percent(fast_mv, s_is_charging);
        if (s_is_charging) {
            if (target_pct > s_display_percent) s_display_percent++;
        } else {
            if (target_pct < s_display_percent) s_display_percent--;
        }
    }
}

uint16_t battery_get_mv(void) {
    return q10_to_mv(s_fast_q10);
}

uint8_t battery_get_percentage(void) {
    return s_display_percent;
}

bool battery_is_charging(void) {
    return s_is_charging;
}

bool battery_is_full(void) {
    return s_is_full;
}

bool battery_is_critical_low(void) {
    return s_critical_low;
}

} // extern "C"