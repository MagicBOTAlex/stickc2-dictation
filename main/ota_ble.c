#include "ota_ble.h"

#include <inttypes.h>
#include <stdint.h>
#include <string.h>

#include "ble_hid.h"

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "host/ble_att.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/ble_uuid.h"
#include "os/os_mbuf.h"

#define OTA_CTRL_START 0x01
#define OTA_CTRL_END 0x02
#define OTA_CTRL_ABORT 0x03
#define OTA_MAX_CHUNK 512
#define OTA_REBOOT_DELAY_US (1000 * 1000)

enum {
    OTA_CHR_CTRL = 1,
    OTA_CHR_DATA = 2,
    OTA_CHR_STATUS = 3,
    OTA_CHR_DIAG = 4,
};

enum {
    OTA_STATE_IDLE = 0,
    OTA_STATE_ACTIVE = 1,
    OTA_STATE_DONE = 2,
    OTA_STATE_FAILED = 3,
};

static const char *TAG = "ota_ble";

/* NimBLE takes 128-bit UUIDs in little-endian byte order (reverse of the
 * printable form shown in ota_ble.h). */
static const ble_uuid128_t s_svc_uuid = BLE_UUID128_INIT(
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x32, 0x6b,
    0x63, 0x69, 0x74, 0x73, 0x2d, 0x61, 0x74, 0x6f);
static const ble_uuid128_t s_ctrl_uuid = BLE_UUID128_INIT(
    0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x32, 0x6b,
    0x63, 0x69, 0x74, 0x73, 0x2d, 0x61, 0x74, 0x6f);
static const ble_uuid128_t s_data_uuid = BLE_UUID128_INIT(
    0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x32, 0x6b,
    0x63, 0x69, 0x74, 0x73, 0x2d, 0x61, 0x74, 0x6f);
static const ble_uuid128_t s_status_uuid = BLE_UUID128_INIT(
    0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x32, 0x6b,
    0x63, 0x69, 0x74, 0x73, 0x2d, 0x61, 0x74, 0x6f);
static const ble_uuid128_t s_diag_uuid = BLE_UUID128_INIT(
    0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x32, 0x6b,
    0x63, 0x69, 0x74, 0x73, 0x2d, 0x61, 0x74, 0x6f);

static int ota_access(uint16_t conn_handle, uint16_t attr_handle,
                      struct ble_gatt_access_ctxt *ctxt, void *arg);

static const struct ble_gatt_chr_def s_ota_chrs[] = {
    {
        .uuid = &s_ctrl_uuid.u,
        .access_cb = ota_access,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC,
        .arg = (void *)(uintptr_t)OTA_CHR_CTRL,
    },
    {
        .uuid = &s_data_uuid.u,
        .access_cb = ota_access,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC,
        .arg = (void *)(uintptr_t)OTA_CHR_DATA,
    },
    {
        .uuid = &s_status_uuid.u,
        .access_cb = ota_access,
        .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC,
        .arg = (void *)(uintptr_t)OTA_CHR_STATUS,
    },
    {
        .uuid = &s_diag_uuid.u,
        .access_cb = ota_access,
        .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC,
        .arg = (void *)(uintptr_t)OTA_CHR_DIAG,
    },
    {0},
};

static const struct ble_gatt_svc_def s_ota_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_svc_uuid.u,
        .characteristics = s_ota_chrs,
    },
    {0},
};

static esp_ota_handle_t s_handle;
static const esp_partition_t *s_update_partition;
static bool s_active;
static uint8_t s_state = OTA_STATE_IDLE;
static esp_err_t s_last_error;
static size_t s_expected;
static size_t s_written;
static size_t s_next_log;
static esp_timer_handle_t s_reboot_timer;

static void reboot_cb(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "rebooting into the new image");
    esp_restart();
}

static int ota_fail(esp_err_t err, const char *what)
{
    s_last_error = err;
    s_state = OTA_STATE_FAILED;
    ESP_LOGE(TAG, "%s failed: %s", what, esp_err_to_name(err));
    return BLE_ATT_ERR_UNLIKELY;
}

static uint32_t ota_read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void ota_put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void abort_active(void)
{
    if (s_active) {
        esp_ota_abort(s_handle);
        s_active = false;
    }
}

static int handle_control(const uint8_t *buf, size_t len, uint16_t conn_handle)
{
    if (len < 1) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }

    switch (buf[0]) {
    case OTA_CTRL_START: {
        if (len != 5) {
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }
        abort_active();
        s_last_error = ESP_OK;
        s_state = OTA_STATE_IDLE;
        s_update_partition = esp_ota_get_next_update_partition(NULL);
        if (!s_update_partition) {
            return ota_fail(ESP_ERR_NOT_FOUND, "find update partition");
        }
        size_t size = ota_read_le32(buf + 1);
        if (size == 0 || size > s_update_partition->size) {
            return ota_fail(ESP_ERR_INVALID_SIZE, "check image size");
        }
        esp_err_t err = esp_ota_begin(s_update_partition, size, &s_handle);
        if (err != ESP_OK) {
            return ota_fail(err, "esp_ota_begin");
        }
        s_expected = size;
        s_written = 0;
        s_next_log = 64 * 1024;
        s_active = true;
        s_state = OTA_STATE_ACTIVE;
        ESP_LOGI(TAG, "update started: %u bytes into partition '%s' at 0x%"
                 PRIx32, (unsigned)size, s_update_partition->label,
                 s_update_partition->address);

        /* Faster connection (15-30 ms, no latency) for the transfer. The
         * host may ignore or override this; failures are harmless. */
        const struct ble_gap_upd_params fast = {
            .itvl_min = BLE_GAP_CONN_ITVL_MS(15),
            .itvl_max = BLE_GAP_CONN_ITVL_MS(30),
            .latency = 0,
            .supervision_timeout = BLE_GAP_SUPERVISION_TIMEOUT_MS(4000),
            .min_ce_len = 0,
            .max_ce_len = 0,
        };
        int rc = ble_gap_update_params(conn_handle, &fast);
        if (rc != 0) {
            ESP_LOGW(TAG, "fast connection request failed: %d", rc);
        }
        return 0;
    }

    case OTA_CTRL_END: {
        if (len != 1) {
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }
        if (!s_active) {
            return ota_fail(ESP_ERR_INVALID_STATE, "END without active update");
        }
        s_active = false;
        if (s_written != s_expected) {
            abort_active();
            return ota_fail(ESP_ERR_INVALID_SIZE, "size mismatch");
        }
        esp_err_t err = esp_ota_end(s_handle);
        if (err != ESP_OK) {
            s_state = OTA_STATE_FAILED;
            s_last_error = err;
            ESP_LOGE(TAG, "image validation failed: %s", esp_err_to_name(err));
            return BLE_ATT_ERR_UNLIKELY;
        }
        err = esp_ota_set_boot_partition(s_update_partition);
        if (err != ESP_OK) {
            return ota_fail(err, "esp_ota_set_boot_partition");
        }
        s_state = OTA_STATE_DONE;
        s_last_error = ESP_OK;
        ESP_LOGI(TAG, "update valid (%u bytes); rebooting in 1 s",
                 (unsigned)s_written);
        const esp_timer_create_args_t args = {
            .callback = reboot_cb,
            .name = "ota_reboot",
        };
        if (s_reboot_timer == NULL) {
            esp_err_t terr = esp_timer_create(&args, &s_reboot_timer);
            if (terr != ESP_OK) {
                ESP_LOGW(TAG, "timer create failed: %s; rebooting now",
                         esp_err_to_name(terr));
                esp_restart();
            }
        }
        esp_timer_stop(s_reboot_timer);
        esp_timer_start_once(s_reboot_timer, OTA_REBOOT_DELAY_US);
        return 0;
    }

    case OTA_CTRL_ABORT:
        if (len != 1) {
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }
        abort_active();
        s_state = OTA_STATE_IDLE;
        s_last_error = ESP_OK;
        ESP_LOGI(TAG, "update aborted by host");
        return 0;

    default:
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
}

static int handle_data(const uint8_t *buf, size_t len)
{
    if (!s_active) {
        return ota_fail(ESP_ERR_INVALID_STATE, "data without active update");
    }
    if (len == 0 || len > OTA_MAX_CHUNK || s_written + len > s_expected) {
        abort_active();
        s_state = OTA_STATE_FAILED;
        s_last_error = ESP_ERR_INVALID_SIZE;
        ESP_LOGE(TAG, "bad data chunk: len=%u written=%u expected=%u",
                 (unsigned)len, (unsigned)s_written, (unsigned)s_expected);
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    esp_err_t err = esp_ota_write(s_handle, buf, len);
    if (err != ESP_OK) {
        abort_active();
        return ota_fail(err, "esp_ota_write");
    }
    s_written += len;
    if (s_written >= s_next_log || s_written == s_expected) {
        ESP_LOGI(TAG, "written %u / %u bytes (%u%%)", (unsigned)s_written,
                 (unsigned)s_expected,
                 (unsigned)(s_written * 100 / s_expected));
        s_next_log += 64 * 1024;
    }
    return 0;
}

static int ota_access(uint16_t conn_handle, uint16_t attr_handle,
                      struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr_handle;
    uintptr_t chr = (uintptr_t)arg;

    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        if (chr == OTA_CHR_DIAG) {
            char diag[160];
            ble_hid_diag(diag, sizeof(diag));
            int rc = os_mbuf_append(ctxt->om, diag, strlen(diag));
            return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        if (chr != OTA_CHR_STATUS) {
            return BLE_ATT_ERR_READ_NOT_PERMITTED;
        }
        uint8_t status[13] = {0};
        status[0] = s_state;
        status[1] = (uint8_t)(s_last_error & 0xff);
        status[2] = (uint8_t)((s_last_error >> 8) & 0xff);
        ota_put_le32(status + 5, (uint32_t)s_written);
        ota_put_le32(status + 9, (uint32_t)s_expected);
        int rc = os_mbuf_append(ctxt->om, status, sizeof(status));
        if (rc != 0) {
            return BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        /* Append ASCII diagnostics after the fixed 13-byte status. Older
         * uploaders decode the first 13 bytes and ignore the tail. */
        char diag[160];
        ble_hid_diag(diag, sizeof(diag));
        rc = os_mbuf_append(ctxt->om, diag, strlen(diag));
        return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }

    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
    if (len == 0 || len > OTA_MAX_CHUNK) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    uint8_t buf[OTA_MAX_CHUNK];
    if (os_mbuf_copydata(ctxt->om, 0, len, buf) != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    if (chr == OTA_CHR_CTRL) {
        return handle_control(buf, len, conn_handle);
    }
    if (chr == OTA_CHR_DATA) {
        return handle_data(buf, len);
    }
    return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
}

void ota_ble_init(void)
{
    int rc = ble_gatts_count_cfg(s_ota_svcs);
    if (rc != 0) {
        ESP_LOGE(TAG, "count GATT config failed: %d", rc);
        return;
    }
    rc = ble_gatts_add_svcs(s_ota_svcs);
    if (rc != 0) {
        ESP_LOGE(TAG, "add GATT service failed: %d", rc);
        return;
    }
    ESP_LOGI(TAG, "OTA GATT service registered");
}

void ota_ble_on_disconnect(void)
{
    if (s_active) {
        ESP_LOGW(TAG, "BLE link dropped mid-update; aborting");
        abort_active();
        s_state = OTA_STATE_IDLE;
        s_last_error = ESP_OK;
    }
}
