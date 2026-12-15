#include "sdkconfig.h"

#include <inttypes.h>
#include <stdio.h>

#include "battery.h"
#include "button.h"
#include "ble_hid.h"

#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_pm.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#define GPIO_POWER_HOLD 4
#define GPIO_BUZZER 2
#define GPIO_LED_IR 19
#define GPIO_LCD_BACKLIGHT 27

static const char *TAG = "dictation";

static void board_early_init(void)
{
    /* M5StickC Plus2 switches off on battery unless GPIO4 is held high. */
    const gpio_config_t hold = {
        .pin_bit_mask = 1ULL << GPIO_POWER_HOLD,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&hold));
    ESP_ERROR_CHECK(gpio_set_level(GPIO_POWER_HOLD, 1));

    /* Keep the display backlight, red LED/IR emitter and buzzer off. */
    const gpio_config_t quiet = {
        .pin_bit_mask = (1ULL << GPIO_BUZZER) | (1ULL << GPIO_LED_IR) |
                        (1ULL << GPIO_LCD_BACKLIGHT),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&quiet));
    ESP_ERROR_CHECK(gpio_set_level(GPIO_BUZZER, 0));
    ESP_ERROR_CHECK(gpio_set_level(GPIO_LED_IR, 0));
    ESP_ERROR_CHECK(gpio_set_level(GPIO_LCD_BACKLIGHT, 0));
}

static void on_button(bool pressed)
{
    esp_err_t err = ble_hid_send_f13(pressed);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "F13 %s", pressed ? "down" : "up");
    } else if (err == ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "F13 %s skipped: not connected/encrypted",
                 pressed ? "down" : "up");
    }
}

static void on_button_b_single(void)
{
    esp_err_t err = ble_hid_send_select_all_delete();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "sent Ctrl+A then Backspace");
    } else if (err == ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "select-all+backspace skipped: not connected/encrypted");
    }
}

static void on_button_b_double(void)
{
    esp_err_t err = ble_hid_send_enter();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "sent Enter");
    } else if (err == ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "Enter skipped: not connected/encrypted");
    }
}

#if CONFIG_APP_TEST_CONSOLE
static void test_console_task(void *arg)
{
    (void)arg;
    setvbuf(stdin, NULL, _IONBF, 0);

    for (;;) {
        int c = fgetc(stdin);
        if (c == EOF) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (c == 'd') {
            ESP_LOGI(TAG, "TEST: F13 down");
            on_button(true);
        } else if (c == 'u') {
            ESP_LOGI(TAG, "TEST: F13 up");
            on_button(false);
        } else if (c == 't') {
            ESP_LOGI(TAG, "TEST: F13 tap");
            on_button(true);
            vTaskDelay(pdMS_TO_TICKS(100));
            on_button(false);
        } else if (c == 's') {
            ESP_LOGI(TAG, "TEST: B single-click action");
            on_button_b_single();
        } else if (c == 'e') {
            ESP_LOGI(TAG, "TEST: B double-click action");
            on_button_b_double();
        }
    }
}
#endif

void app_main(void)
{
    board_early_init();

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    /* CPU runs at 40 MHz idle and ramps to 80 MHz for BLE/UI work. Light sleep
     * is intentionally disabled: the ESP32 needs an external 32 kHz clock for
     * BLE modem sleep plus light sleep, and the StickC Plus2 does not wire one
     * to the ESP32. Bluetooth modem sleep itself is enabled in sdkconfig. */
    esp_pm_config_t pm = {
        .max_freq_mhz = 80,
        .min_freq_mhz = 40,
        .light_sleep_enable = false,
    };
    ESP_ERROR_CHECK(esp_pm_configure(&pm));

    battery_init();
    ble_hid_init();
    button_init(on_button, on_button_b_single, on_button_b_double);

    /* With rollback enabled a freshly OTA'd image boots as PENDING_VERIFY.
     * Mark it valid once the peripherals and tasks above are up. */
    esp_err_t ota_err = esp_ota_mark_app_valid_cancel_rollback();
    if (ota_err != ESP_OK) {
        ESP_LOGD(TAG, "rollback confirm not needed: %s", esp_err_to_name(ota_err));
    } else {
        ESP_LOGI(TAG, "application marked valid (OTA rollback cancelled)");
    }
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running) {
        ESP_LOGI(TAG, "running partition: %s at 0x%" PRIx32, running->label,
                 running->address);
    }

#if CONFIG_APP_TEST_CONSOLE
    BaseType_t ok = xTaskCreate(test_console_task, "test_console", 3072, NULL, 5, NULL);
    configASSERT(ok == pdPASS);
#endif

    ESP_LOGI(TAG,
             "ready: hold A = F13; B single = Ctrl+A Backspace; B double = Enter");
}
