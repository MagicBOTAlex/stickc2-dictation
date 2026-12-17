#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Configure the battery voltage divider ADC (GPIO38 / ADC1 channel 2). */
void battery_init(void);

/* Approximate Li-ion state of charge, 0..100, from the divider voltage. */
uint8_t battery_percent(void);

/* Latest battery voltage estimate in millivolts (or -1 if ADC unavailable). */
int battery_millivolts(void);

/*
 * Best-effort external-power/charging detection.
 *
 * The StickC Plus2 has no VBUS or charger-status signal wired to the ESP32,
 * so this tracks the battery voltage: a sustained rise, or a voltage near the
 * 4.2 V full/float level, is treated as external power. It exits that state
 * when the voltage falls well below the peak seen while charging.
 */
bool battery_external_power_likely(void);
