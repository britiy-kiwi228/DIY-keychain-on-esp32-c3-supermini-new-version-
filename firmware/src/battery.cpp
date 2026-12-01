#include "battery.h"
#include "config.h"
#include <Arduino.h>

void battery_init(void) {
    // Настраиваем АЦП на GPIO 0 с ослаблением 11dB (диапазон до ~2.6В на пине)
    pinMode(PIN_BAT_ADC, INPUT);
    analogSetAttenuation(ADC_11db);
}

uint16_t battery_get_mv(void) {
    // Делаем 16 быстрых аппаратных замеров для устранения шумов
    uint32_t sum_mv = 0;
    for (int i = 0; i < 16; i++) {
        sum_mv += analogReadMilliVolts(PIN_BAT_ADC);
    }
    uint16_t pin_mv = sum_mv / 16;

    // Умножаем на 2 (так как делитель 100к / 100к делит напряжение пополам)
    uint16_t bat_mv = pin_mv * 2;

    return bat_mv;
}

uint8_t battery_get_percentage(void) {
    uint16_t mv = battery_get_mv();

    // Характеристика разряда стандартного Li-Po (1S):
    // 4.15V+ = 100%
    // 3.85V  = ~60% (номинал хранения)
    // 3.65V  = ~20%
    // 3.30V  = 0% (полный разряд)
    if (mv >= 4150) return 100;
    if (mv <= 3300) return 0;

    if (mv > 3850) {
        return 60 + ((mv - 3850) * 40) / (4150 - 3850);
    } else if (mv > 3650) {
        return 20 + ((mv - 3650) * 40) / (3850 - 3650);
    } else {
        return ((mv - 3300) * 20) / (3650 - 3300);
    }
}

bool battery_is_charging(void) {
    // Заглушка до подключения VBUS к GPIO 1
    return false;
}