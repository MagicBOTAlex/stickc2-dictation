#pragma once

#include <stdint.h>

/* Configure the battery voltage divider ADC (GPIO38 / ADC1 channel 2). */
void battery_init(void);

/* Approximate Li-ion state of charge, 0..100, from the divider voltage. */
uint8_t battery_percent(void);
