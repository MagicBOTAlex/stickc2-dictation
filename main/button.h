#pragma once

#include <stdbool.h>

typedef void (*button_callback_t)(bool pressed);

/* Configure button A (GPIO37, active low) and start its edge-triggered task. */
void button_init(button_callback_t callback);
