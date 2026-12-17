#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

/* Bring up the BLE HID keyboard and start advertising. */
void ble_hid_init(void);

/* True once connected to the bonded host and the link is encrypted. */
bool ble_hid_ready(void);

/*
 * Send the push-to-talk key (F13, USB HID usage 0x68).
 * pressed=true sends key-down; pressed=false sends key-up.
 * Sending one key-down and one key-up per hold gives push-to-talk semantics
 * while the host sees an ordinary keyboard.
 */
esp_err_t ble_hid_send_f13(bool pressed);

/* Send Enter (key down, short hold, key up). */
esp_err_t ble_hid_send_enter(void);

/* Request fast connection parameters for the duration of an OTA transfer,
 * then restore the idle low-power parameters on abort/failure. */
void ble_hid_request_fast_conn(void);
void ble_hid_request_idle_conn(void);

/* Disconnect cleanly and stop advertising before entering deep sleep. */
void ble_hid_prepare_sleep(void);

/* Human-readable diagnostics for the GATT diagnostic characteristic. */
void ble_hid_diag(char *out, size_t len);

/* Called once the link is connected and encrypted (also after a reconnect). */
typedef void (*ble_hid_ready_callback_t)(void);
void ble_hid_set_ready_callback(ble_hid_ready_callback_t callback);
