#include "battery.h"
#include "ble_hid.h"
#include "ota_ble.h"

#include <inttypes.h>
#include <string.h>

#include "esp_bt.h"
#include "esp_hidd.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host/ble_gap.h"
#include "host/ble_hs.h"
#include "host/ble_hs_adv.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"

#define DEVICE_NAME "StickC2 Dictate"
#define HID_REPORT_ID_KEYBOARD 1
#define HID_KEY_F13 0x68
#define HID_KEY_A 0x04
#define HID_KEY_ENTER 0x28
#define HID_KEY_BACKSPACE 0x2A
#define HID_MOD_LEFT_CTRL 0x01

/* Standard boot-keyboard report map: 8-byte input report (report ID 1):
 * modifiers, reserved, 6 key slots; plus the 5-bit LED output report. */
static const uint8_t keyboard_report_map[] = {
    0x05, 0x01,        // Usage Page (Generic Desktop)
    0x09, 0x06,        // Usage (Keyboard)
    0xA1, 0x01,        // Collection (Application)
    0x85, 0x01,        //   Report ID (1)
    0x05, 0x07,        //   Usage Page (Keyboard/Keypad)
    0x19, 0xE0,        //   Usage Minimum (Left Control)
    0x29, 0xE7,        //   Usage Maximum (Right GUI)
    0x15, 0x00,        //   Logical Minimum (0)
    0x25, 0x01,        //   Logical Maximum (1)
    0x75, 0x01,        //   Report Size (1)
    0x95, 0x08,        //   Report Count (8)
    0x81, 0x02,        //   Input (Data, Variable, Absolute)
    0x95, 0x01,        //   Report Count (1)
    0x75, 0x08,        //   Report Size (8)
    0x81, 0x03,        //   Input (Constant)
    0x95, 0x05,        //   Report Count (5)
    0x75, 0x01,        //   Report Size (1)
    0x05, 0x08,        //   Usage Page (LEDs)
    0x19, 0x01,        //   Usage Minimum (Num Lock)
    0x29, 0x05,        //   Usage Maximum (Kana)
    0x91, 0x02,        //   Output (Data, Variable, Absolute)
    0x95, 0x01,        //   Report Count (1)
    0x75, 0x03,        //   Report Size (3)
    0x91, 0x03,        //   Output (Constant)
    0x95, 0x06,        //   Report Count (6)
    0x75, 0x08,        //   Report Size (8)
    0x15, 0x00,        //   Logical Minimum (0)
    0x25, 0x73,        //   Logical Maximum (0x73, includes F13-F24)
    0x05, 0x07,        //   Usage Page (Keyboard/Keypad)
    0x19, 0x00,        //   Usage Minimum (0)
    0x29, 0x73,        //   Usage Maximum (0x73, includes F13-F24)
    0x81, 0x00,        //   Input (Data, Array)
    0xC0,              // End Collection
};

static esp_hid_raw_report_map_t s_report_maps[] = {
    {
        .data = keyboard_report_map,
        .len = sizeof(keyboard_report_map),
    },
};

static const esp_hid_device_config_t s_hid_config = {
    .vendor_id = 0x303A,
    .product_id = 0x8201,
    .version = 0x0100,
    .device_name = DEVICE_NAME,
    .manufacturer_name = "M5Stack",
    .serial_number = "StickC2-Dictate",
    .report_maps = s_report_maps,
    .report_maps_len = 1,
};

static const char *TAG = "ble_hid";

static esp_hidd_dev_t *s_hid_dev;
static volatile bool s_connected;
static volatile bool s_encrypted;
static bool s_adv_fast = true;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static esp_timer_handle_t s_battery_timer;

void ble_store_config_init(void);

static void advertise(bool fast);
static int gap_event(struct ble_gap_event *event, void *arg);

static void battery_update(void *arg)
{
    (void)arg;
    if (!s_hid_dev) {
        return;
    }
    uint8_t level = battery_percent();
    esp_err_t err = esp_hidd_dev_battery_set(s_hid_dev, level);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "battery level update failed: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "battery reported: %u%%", level);
    }
}

static void advertise(bool fast)
{
    static ble_uuid16_t hid_uuid = BLE_UUID16_INIT(0x1812);
    struct ble_hs_adv_fields fields;
    struct ble_gap_adv_params params;
    int rc;

    s_adv_fast = fast;
    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.appearance = ESP_HID_APPEARANCE_KEYBOARD;
    fields.appearance_is_present = 1;
    fields.tx_pwr_lvl_is_present = 1;
    fields.tx_pwr_lvl = BLE_HS_ADV_TX_PWR_LVL_AUTO;
    fields.name = (const uint8_t *)DEVICE_NAME;
    fields.name_len = strlen(DEVICE_NAME);
    fields.name_is_complete = 1;
    fields.uuids16 = &hid_uuid;
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 1;

    rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "advertising fields failed: %d", rc);
        return;
    }

    memset(&params, 0, sizeof(params));
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    if (fast) {
        /* Fast discovery / reconnect for 30 s, then fall back to slow. */
        params.itvl_min = BLE_GAP_ADV_ITVL_MS(30);
        params.itvl_max = BLE_GAP_ADV_ITVL_MS(50);
    } else {
        params.itvl_min = BLE_GAP_ADV_ITVL_MS(1000);
        params.itvl_max = BLE_GAP_ADV_ITVL_MS(1500);
    }

    rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, NULL, fast ? 30000 : 0,
                           &params, gap_event, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "advertising start failed: %d", rc);
    } else {
        ESP_LOGI(TAG, "advertising (%s)", fast ? "fast, 30 s" : "slow");
    }
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;

    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            s_connected = true;
            s_encrypted = false;
            ESP_LOGI(TAG, "connected, handle=%u", s_conn_handle);
        } else {
            ESP_LOGW(TAG, "connect failed: %d", event->connect.status);
            advertise(false);
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "disconnected, reason=0x%x", event->disconnect.reason);
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_connected = false;
        s_encrypted = false;
        ota_ble_on_disconnect();
        advertise(true);
        return 0;

    case BLE_GAP_EVENT_ENC_CHANGE:
        s_encrypted = (event->enc_change.status == 0);
        ESP_LOGI(TAG, "encryption %s, status=%d",
                 s_encrypted ? "enabled" : "not enabled",
                 event->enc_change.status);
        if (s_encrypted) {
            battery_update(NULL);
            /* Ask for a power-friendly HID connection: 30-50 ms interval,
             * latency 4, 2 s supervision timeout. The host may choose
             * different values; failures are harmless. */
            struct ble_gap_upd_params params = {
                .itvl_min = BLE_GAP_CONN_ITVL_MS(30),
                .itvl_max = BLE_GAP_CONN_ITVL_MS(50),
                .latency = 4,
                .supervision_timeout = BLE_GAP_SUPERVISION_TIMEOUT_MS(2000),
                .min_ce_len = 0,
                .max_ce_len = 0,
            };
            int rc = ble_gap_update_params(event->enc_change.conn_handle, &params);
            if (rc != 0) {
                ESP_LOGW(TAG, "connection update request failed: %d", rc);
            }
        }
        return 0;

    case BLE_GAP_EVENT_CONN_UPDATE:
        ESP_LOGI(TAG, "connection updated, status=%d", event->conn_update.status);
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        ESP_LOGI(TAG, "advertising complete, reason=%d", event->adv_complete.reason);
        advertise(false);
        return 0;

    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        /* The host forgot the bond and is pairing again: drop our old bond
         * and let it proceed. */
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
            ble_store_util_delete_peer(&desc.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }

    default:
        return 0;
    }
}

static void hid_event(void *handler_args, esp_event_base_t base, int32_t id,
                      void *event_data)
{
    (void)handler_args;
    (void)base;
    const esp_hidd_event_data_t *param = event_data;

    switch ((esp_hidd_event_t)id) {
    case ESP_HIDD_START_EVENT:
        ESP_LOGI(TAG, "HID device started");
        battery_update(NULL);
        advertise(true);
        break;
    case ESP_HIDD_CONNECT_EVENT:
        ESP_LOGI(TAG, "HID connect event");
        break;
    case ESP_HIDD_DISCONNECT_EVENT:
        ESP_LOGI(TAG, "HID disconnect event, reason=0x%x", param->disconnect.reason);
        break;
    case ESP_HIDD_PROTOCOL_MODE_EVENT:
        ESP_LOGI(TAG, "protocol mode: %s",
                 param->protocol_mode.protocol_mode ? "report" : "boot");
        break;
    case ESP_HIDD_CONTROL_EVENT:
        ESP_LOGI(TAG, "control: %s", param->control.control ? "exit suspend" : "suspend");
        break;
    case ESP_HIDD_OUTPUT_EVENT:
        ESP_LOGI(TAG, "output report id=%u len=%u",
                 param->output.report_id, param->output.length);
        break;
    default:
        break;
    }
}

static void host_task(void *param)
{
    (void)param;
    ESP_LOGI(TAG, "NimBLE host task started");
    nimble_port_run();
    nimble_port_freertos_deinit();
}

void ble_hid_init(void)
{
    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT));

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    bt_cfg.mode = ESP_BT_MODE_BLE;
    ESP_ERROR_CHECK(esp_bt_controller_init(&bt_cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_BLE));
    ESP_ERROR_CHECK(esp_nimble_init());

    /* Just Works pairing with LE Secure Connections and persistent bonding.
     * There is no keyboard/display on the Stick, and after pairing only the
     * bonded desktop is expected to connect. */
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ID | BLE_SM_PAIR_KEY_DIST_ENC;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ID | BLE_SM_PAIR_KEY_DIST_ENC;

    ble_store_config_init();
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;

    ESP_ERROR_CHECK(esp_hidd_dev_init(&s_hid_config, ESP_HID_TRANSPORT_BLE,
                                     hid_event, &s_hid_dev));
    ESP_ERROR_CHECK(ble_svc_gap_device_name_set(DEVICE_NAME) == 0 ? ESP_OK : ESP_FAIL);
    ota_ble_init();

    /* Refresh the HID battery level once a minute; a one-shot ADC read and a
     * GATT value update cost very little compared with the BLE connection. */
    const esp_timer_create_args_t timer_args = {
        .callback = battery_update,
        .name = "battery",
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_battery_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(s_battery_timer, 60LL * 1000 * 1000));

    ESP_ERROR_CHECK(esp_nimble_enable(host_task));
}

bool ble_hid_ready(void)
{
    return s_connected && s_encrypted;
}

static esp_err_t send_keyboard_report(uint8_t modifier, uint8_t key)
{
    if (!s_hid_dev || !ble_hid_ready()) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t report[8] = {0};
    report[0] = modifier;
    report[2] = key;
    esp_err_t err = esp_hidd_dev_input_set(s_hid_dev, 0, HID_REPORT_ID_KEYBOARD,
                                           report, sizeof(report));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "keyboard report failed: %s", esp_err_to_name(err));
    }
    return err;
}

/* Press modifier+key, hold for hold_ms, then release both. */
static esp_err_t send_key_tap(uint8_t modifier, uint8_t key, uint32_t hold_ms)
{
    esp_err_t err = send_keyboard_report(modifier, key);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(hold_ms));
    err = send_keyboard_report(0, 0);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(hold_ms));
    return ESP_OK;
}

esp_err_t ble_hid_send_f13(bool pressed)
{
    if (!s_hid_dev || !ble_hid_ready()) {
        return ESP_ERR_INVALID_STATE;
    }

    return send_keyboard_report(0, pressed ? HID_KEY_F13 : 0);
}

esp_err_t ble_hid_send_enter(void)
{
    return send_key_tap(0, HID_KEY_ENTER, 40);
}

esp_err_t ble_hid_send_select_all_delete(void)
{
    esp_err_t err = send_key_tap(HID_MOD_LEFT_CTRL, HID_KEY_A, 40);
    if (err != ESP_OK) {
        return err;
    }
    /* Backspace is sent after select-all has been released, so the field's
     * selection is replaced by nothing (one key event instead of a backspace
     * storm). */
    return send_key_tap(0, HID_KEY_BACKSPACE, 40);
}
