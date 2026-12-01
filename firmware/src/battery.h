#pragma once
#include <Arduino.h>

#ifdef __cplusplus
extern "C" {
#endif

void     battery_init(void);
void     battery_update(void);
uint16_t battery_get_mv(void);
uint8_t  battery_get_percentage(void);
bool     battery_is_charging(void);
bool     battery_is_full(void);

#ifdef __cplusplus
}
#endif