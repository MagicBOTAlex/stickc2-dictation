#pragma once

#include <stdbool.h>

/*
 * BLE OTA GATT service (128-bit UUIDs):
 *   6f74612d-7374-6963-6b32-000000000001  service
 *   6f74612d-7374-6963-6b32-000000000002  control  (write, encrypted)
 *   6f74612d-7374-6963-6b32-000000000003  data     (write, encrypted)
 *   6f74612d-7374-6963-6b32-000000000004  status   (read, encrypted)
 *   6f74612d-7374-6963-6b32-000000000005  diag     (read, encrypted)
 *
 * Control payloads (little-endian):
 *   01 <size:u32>   START OTA, exact image size in bytes
 *   02              END, validate image, set boot partition, reboot
 *   03              ABORT an in-progress update
 * Data payload: raw application image bytes, in order.
 * Status payload (13 bytes + ASCII diagnostics): state:u8, last_error:u16,
 *   reserved:u16, bytes_written:u32, expected_size:u32, then e.g.
 *   "conn=60,10,8000 ready=1 ...".
 */

/* Register the service. Must run after esp_hidd_dev_init() and before the
 * NimBLE host is enabled. */
void ota_ble_init(void);

/* Abort an in-progress update when the BLE link drops. */
void ota_ble_on_disconnect(void);
