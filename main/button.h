#pragma once

#include <stdbool.h>

typedef void (*button_callback_t)(bool pressed);
typedef void (*button_action_callback_t)(void);

/*
 * Button A (GPIO37): callback on press (true) / release (false).
 * Button B (GPIO39): single click action, fired on press.
 * Both buttons are active low with external 10 kOhm pull-ups.
 */
void button_init(button_callback_t a_callback,
                 button_action_callback_t b_click_callback);
