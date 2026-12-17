#include "battery.h"
#include "ble_hid.h"
#include "ota_ble.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "esp_bt.h"
#include "esp_hidd.h"
#include "esp_pm.h"
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host/ble_gap.h"
#include "host/ble_hs.h"
#include "host/ble_hs_adv.h"
#include "host/ble_l2cap.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"

#define DEVICE_NAME "StickC2 Dictate"
#define HID_REPORT_ID_KEYBOARD 1
#define HID_KEY_F13 0x68
#define HID_KEY_ENTER 0x28

/* Linux stores the last parameters a peripheral got accepted (in
 * /var/lib/bluetooth/.../info [ConnectionParameters]) and reuses them for
 * every later host-initiated connect. With anything but its defaults stored
 * (tested 97 ms/lat 10 and 75 ms/lat 0) those connects hang in BT_CONNECT and
 * the Stick never reconnects; established links also dropped with
 * supervision timeouts. So by default the Stick keeps the host's own
 * parameters (30-50 ms, latency 0) and never requests an update. With light
 * sleep disabled the CPU dominates idle draw, so little battery is lost; the
 * real saving is deep sleep after the idle timeout. */
#define REQUEST_IDLE_CONN_PARAMS 0

/* Idle-link parameters, only used when REQUEST_IDLE_CONN_PARAMS is set. */
#define IDLE_CONN_ITVL_MIN_MS 50
#define IDLE_CONN_ITVL_MAX_MS 75
#define IDLE_CONN_LATENCY 0
#define IDLE_CONN_TIMEOUT_MS 5000

/* Conservative fallback if the host rejects the first request. */
#define FALLBACK_CONN_ITVL_MIN_MS 30
#define FALLBACK_CONN_ITVL_MAX_MS 50
#define FALLBACK_CONN_LATENCY 0
#define FALLBACK_CONN_TIMEOUT_MS 5000

/* Fast parameters used while an OTA upload is in progress. */
#define FAST_CONN_ITVL_MIN_MS 15
#define FAST_CONN_ITVL_MAX_MS 30
#define FAST_CONN_LATENCY 0
#define FAST_CONN_TIMEOUT_MS 4000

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
static esp_timer_handle_t s_idle_conn_timer;
static ble_hid_ready_callback_t s_ready_callback;
static volatile bool s_sleeping;
static bool s_fallback_tried;
static uint16_t s_conn_itvl_ms;
static uint8_t s_conn_latency;
static uint16_t s_conn_timeout_ms;
static int s_update_rc;
static int s_update_events;
static int s_update_status;
static int s_update_attempts;
static bool s_ota_fast;

void ble_store_config_init(void);

static void advertise(bool fast);
static int gap_event(struct ble_gap_event *event, void *arg);
static void request_conn_params(uint16_t conn_handle, bool fallback);
static void request_fast_conn(uint16_t conn_handle);
static void snapshot_conn(void);
static void idle_conn_timer_cb(void *arg);

static void l2cap_update_cb(uint16_t conn_handle, int status, void *arg)
{
    (void)arg;
    s_update_events++;
    s_update_status = status;
    if (status == 0) {
        ESP_LOGI(TAG, "L2CAP connection update accepted");
        return;
    }
    ESP_LOGW(TAG, "L2CAP connection update failed: %d", status);
    if (!s_fallback_tried && !s_ota_fast) {
        s_fallback_tried = true;
        request_conn_params(conn_handle, true);
    }
}

static void l2cap_fast_cb(uint16_t conn_handle, int status, void *arg)
{
    (void)conn_handle;
    (void)arg;
    s_update_events++;
    s_update_status = status;
    if (status == 0) {
        ESP_LOGI(TAG, "L2CAP fast connection update accepted");
    } else {
        ESP_LOGW(TAG, "L2CAP fast connection update failed: %d", status);
    }
}

/* Wait until HOG service discovery / encryption setup is done before
 * requesting the high-latency idle link; otherwise GATT setup stalls. */
static void idle_conn_timer_cb(void *arg)
{
    (void)arg;
    if (!s_sleeping && !s_ota_fast && s_conn_handle != BLE_HS_CONN_HANDLE_NONE &&
        ble_hid_ready()) {
        s_fallback_tried = false;
        snapshot_conn();
        request_conn_params(s_conn_handle, false);
    }
}

static void request_fast_conn(uint16_t conn_handle)
{
    struct ble_l2cap_sig_update_params params = {
        .itvl_min = BLE_GAP_CONN_ITVL_MS(FAST_CONN_ITVL_MIN_MS),
        .itvl_max = BLE_GAP_CONN_ITVL_MS(FAST_CONN_ITVL_MAX_MS),
        .slave_latency = FAST_CONN_LATENCY,
        .timeout_multiplier = BLE_GAP_SUPERVISION_TIMEOUT_MS(FAST_CONN_TIMEOUT_MS),
    };
    int rc = ble_l2cap_sig_update(conn_handle, &params, l2cap_fast_cb, NULL);
    s_update_rc = rc;
    s_update_attempts++;
    if (rc != 0) {
        ESP_LOGW(TAG, "L2CAP fast update request failed: %d", rc);
    }
}

static void battery_update(void *arg)
{
    (void)arg;
    if (!s_hid_dev) {
        return;
    }
    uint8_t level = battery_percent();
    (void)battery_external_power_likely();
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
        /* Keep the fallback interval sparse enough to save radio power, but
         * short enough that hosts reliably discover/reconnect (2-3 s was too
         * sparse and made connection attempts time out). */
        params.itvl_min = BLE_GAP_ADV_ITVL_MS(300);
        params.itvl_max = BLE_GAP_ADV_ITVL_MS(500);
    }

    /* NimBLE expects BLE_HS_FOREVER (not 0) for no advertising timeout;
     * passing 0 caused slow advertising to expire immediately on every call. */
    rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, NULL,
                           fast ? 30000 : BLE_HS_FOREVER,
                           &params, gap_event, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "advertising start failed: %d", rc);
    } else {
        ESP_LOGI(TAG, "advertising (%s)", fast ? "fast, 30 s" : "slow");
    }
}

static void snapshot_conn(void)
{
    struct ble_gap_conn_desc desc;
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE &&
        ble_gap_conn_find(s_conn_handle, &desc) == 0) {
        s_conn_itvl_ms = (uint16_t)((desc.conn_itvl * 5U) / 4U);
        s_conn_latency = desc.conn_latency;
        s_conn_timeout_ms = (uint16_t)(desc.supervision_timeout * 10U);
    }
}

static void request_conn_params(uint16_t conn_handle, bool fallback)
{
    /* Linux's LL_CONNECTION_PARAM_REQ handler caps the requested maximum
     * interval at the host's own value, so use the standard peripheral
     * L2CAP connection parameter update request. Linux validates only the
     * generic BLE parameter constraints for L2CAP and then applies them via
     * its own controller. */
    struct ble_l2cap_sig_update_params params = {
        .itvl_min = BLE_GAP_CONN_ITVL_MS(fallback ? FALLBACK_CONN_ITVL_MIN_MS
                                                  : IDLE_CONN_ITVL_MIN_MS),
        .itvl_max = BLE_GAP_CONN_ITVL_MS(fallback ? FALLBACK_CONN_ITVL_MAX_MS
                                                  : IDLE_CONN_ITVL_MAX_MS),
        .slave_latency = fallback ? FALLBACK_CONN_LATENCY : IDLE_CONN_LATENCY,
        .timeout_multiplier = BLE_GAP_SUPERVISION_TIMEOUT_MS(
            fallback ? FALLBACK_CONN_TIMEOUT_MS : IDLE_CONN_TIMEOUT_MS),
    };
    int rc = ble_l2cap_sig_update(conn_handle, &params, l2cap_update_cb, NULL);
    s_update_rc = rc;
    s_update_attempts++;
    if (rc != 0) {
        ESP_LOGW(TAG, "L2CAP update request (%s) failed: %d",
                 fallback ? "fallback" : "idle", rc);
        if (!fallback && !s_fallback_tried) {
            s_fallback_tried = true;
            request_conn_params(conn_handle, true);
        }
    } else {
        ESP_LOGI(TAG, "sent %s L2CAP connection parameter request",
                 fallback ? "fallback" : "idle");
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
            s_ota_fast = false;
            s_fallback_tried = false;
            ESP_LOGI(TAG, "connected, handle=%u", s_conn_handle);
        } else {
            ESP_LOGW(TAG, "connect failed: %d", event->connect.status);
            if (!ble_gap_adv_active()) {
                advertise(false);
            }
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "disconnected, reason=0x%x", event->disconnect.reason);
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_connected = false;
        s_encrypted = false;
        s_ota_fast = false;
        if (s_idle_conn_timer) {
            esp_timer_stop(s_idle_conn_timer);
        }
        ota_ble_on_disconnect();
        if (!s_sleeping) {
            advertise(true);
        }
        return 0;

    case BLE_GAP_EVENT_ENC_CHANGE:
        s_encrypted = (event->enc_change.status == 0);
        ESP_LOGI(TAG, "encryption %s, status=%d",
                 s_encrypted ? "enabled" : "not enabled",
                 event->enc_change.status);
        if (s_encrypted) {
            battery_update(NULL);
            if (s_ready_callback) {
                s_ready_callback();
            }
            snapshot_conn();
            if (REQUEST_IDLE_CONN_PARAMS && !s_ota_fast && s_idle_conn_timer) {
                esp_timer_stop(s_idle_conn_timer);
                esp_timer_start_once(s_idle_conn_timer, 4000LL * 1000);
                ESP_LOGI(TAG, "idle connection parameters scheduled in 4 s");
            }
        }
        return 0;

    case BLE_GAP_EVENT_CONN_UPDATE: {
        const uint16_t conn_handle = event->conn_update.conn_handle;
        s_update_events++;
        s_update_status = event->conn_update.status;
        if (event->conn_update.status != 0) {
            ESP_LOGW(TAG, "connection update rejected, status=%d",
                     event->conn_update.status);
            if (REQUEST_IDLE_CONN_PARAMS && !s_fallback_tried && !s_ota_fast) {
                s_fallback_tried = true;
                request_conn_params(conn_handle, true);
            }
            return 0;
        }
        s_update_status = 0;
        snapshot_conn();
        ESP_LOGI(TAG,
                 "connection updated: interval=%u ms latency=%u timeout=%u ms",
                 s_conn_itvl_ms, s_conn_latency, s_conn_timeout_ms);
        return 0;
    }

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
    const esp_timer_create_args_t idle_args = {
        .callback = idle_conn_timer_cb,
        .name = "idle_conn",
    };
    ESP_ERROR_CHECK(esp_timer_create(&idle_args, &s_idle_conn_timer));

    ESP_ERROR_CHECK(esp_nimble_enable(host_task));
}

bool ble_hid_ready(void)
{
    return s_connected && s_encrypted;
}

void ble_hid_set_ready_callback(ble_hid_ready_callback_t callback)
{
    s_ready_callback = callback;
}

void ble_hid_request_fast_conn(void)
{
    s_ota_fast = true;
    if (s_idle_conn_timer) {
        esp_timer_stop(s_idle_conn_timer);
    }
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        request_fast_conn(s_conn_handle);
    }
}

void ble_hid_request_idle_conn(void)
{
    s_ota_fast = false;
    if (s_idle_conn_timer) {
        esp_timer_stop(s_idle_conn_timer);
    }
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        /* Leaving OTA mode: go back to host-default-like params (30-50 ms,
         * latency 0) unless high-latency idle params are enabled. */
        s_fallback_tried = !REQUEST_IDLE_CONN_PARAMS;
        snapshot_conn();
        request_conn_params(s_conn_handle, !REQUEST_IDLE_CONN_PARAMS);
    }
}

void ble_hid_prepare_sleep(void)
{
    s_sleeping = true;
    if (s_idle_conn_timer) {
        esp_timer_stop(s_idle_conn_timer);
    }
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        int rc = ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        ESP_LOGI(TAG, "requested clean disconnect before sleep: %d", rc);
    }
    /* Give the controller a moment to send the terminate indication so the
     * host does not hold a stale link while the Stick is asleep. */
    vTaskDelay(pdMS_TO_TICKS(200));
}

void ble_hid_diag(char *out, size_t len)
{
    if (!out || len == 0) {
        return;
    }
    snapshot_conn();
    esp_pm_config_t pm = {0};
    int pm_ok = (esp_pm_get_configuration(&pm) == ESP_OK);
    snprintf(out, len,
             "conn=%u,%u,%u ready=%d sleeping=%d vbat=%d ext_power=%d "
             "idle=%u cpu=%d-%d upd=%d/%d/%d/%d/%d ota=%d",
             s_conn_itvl_ms, s_conn_latency, s_conn_timeout_ms,
             ble_hid_ready() ? 1 : 0, s_sleeping ? 1 : 0,
             battery_millivolts(), battery_external_power_likely() ? 1 : 0,
             (unsigned)CONFIG_APP_IDLE_SLEEP_SECONDS,
             pm_ok ? pm.min_freq_mhz : -1, pm_ok ? pm.max_freq_mhz : -1,
             s_update_rc, s_update_events, s_update_status, s_update_attempts,
             s_fallback_tried ? 1 : 0, s_ota_fast ? 1 : 0);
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
