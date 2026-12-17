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
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#define GPIO_POWER_HOLD 4
#define GPIO_BUZZER 2
#define GPIO_LED_IR 19
#define GPIO_LCD_BACKLIGHT 27
/* Display is unused, but its controller is powered. Keep it in reset and its
 * interface lines inactive so it cannot draw idle/leakage current. */
#define GPIO_LCD_CS 5
#define GPIO_LCD_RST 12
#define GPIO_LCD_SCK 13
#define GPIO_LCD_DC 14
#define GPIO_LCD_MOSI 15
#define IDLE_SLEEP_MS (CONFIG_APP_IDLE_SLEEP_SECONDS * 1000)

static const char *TAG = "dictation";

static TaskHandle_t s_power_task;
static volatile bool s_a_held;
static volatile bool s_a_down_sent;
static volatile bool s_b_pending;

static void board_early_init(void)
{
    /* Release any pad holds left from a previous deep-sleep cycle before
     * reconfiguring the power-hold pin. */
    gpio_deep_sleep_hold_dis();
    gpio_hold_dis(GPIO_POWER_HOLD);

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

    const gpio_config_t lcd = {
        .pin_bit_mask = (1ULL << GPIO_LCD_CS) | (1ULL << GPIO_LCD_RST) |
                        (1ULL << GPIO_LCD_SCK) | (1ULL << GPIO_LCD_DC) |
                        (1ULL << GPIO_LCD_MOSI),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&lcd));
    ESP_ERROR_CHECK(gpio_set_level(GPIO_LCD_RST, 0));
    ESP_ERROR_CHECK(gpio_set_level(GPIO_LCD_CS, 1));
    ESP_ERROR_CHECK(gpio_set_level(GPIO_LCD_SCK, 0));
    ESP_ERROR_CHECK(gpio_set_level(GPIO_LCD_DC, 0));
    ESP_ERROR_CHECK(gpio_set_level(GPIO_LCD_MOSI, 0));
}

static void idle_activity_touch(void)
{
    if (s_power_task) {
        xTaskNotifyGive(s_power_task);
    }
}

static void power_task(void *arg)
{
    (void)arg;
    for (;;) {
        /* Any button event restarts the full idle timeout. */
        uint32_t activity = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(IDLE_SLEEP_MS));
        if (activity > 0) {
            continue;
        }

        /* StickC Plus2 has no dedicated VBUS pin; this is inferred from the
         * battery voltage trend / near-full voltage. Stay awake while external
         * power is likely present instead of running the sleep countdown. */
        if (battery_external_power_likely()) {
            ESP_LOGI(TAG, "external power detected; staying awake (next check in %d s)",
                     CONFIG_APP_IDLE_SLEEP_SECONDS);
            continue;
        }

        ESP_LOGI(TAG, "idle for %d s; entering deep sleep (press A to wake)",
                 CONFIG_APP_IDLE_SLEEP_SECONDS);

        /* Tell the host the link is going away instead of leaving it to time
         * out, then let the radio settle before powering down. */
        ble_hid_prepare_sleep();

        /* Keep the power latch asserted in deep sleep. Holding all digital
         * pads also keeps backlight/LED/buzzer/LCD low. */
        esp_err_t hold_err = gpio_hold_en(GPIO_POWER_HOLD);
        if (hold_err != ESP_OK) {
            ESP_LOGE(TAG, "power hold failed: %s", esp_err_to_name(hold_err));
        }
        gpio_deep_sleep_hold_en();

        /* ESP32 EXT1 cannot wake on "either pin low" (only ALL_LOW or
         * ANY_HIGH), so use EXT0 on button A, which is the main control.
         * Button B works again as soon as the device is awake. */
        esp_err_t wake_err = esp_sleep_enable_ext0_wakeup(
            (gpio_num_t)BUTTON_A_GPIO_NUM, 0);
        if (wake_err != ESP_OK) {
            ESP_LOGE(TAG, "cannot arm wakeup: %s", esp_err_to_name(wake_err));
            gpio_deep_sleep_hold_dis();
            gpio_hold_dis(GPIO_POWER_HOLD);
            continue;
        }
        esp_deep_sleep_start();
    }
}

static void power_manager_init(void)
{
    BaseType_t ok = xTaskCreate(power_task, "power", 3072, NULL, 2, &s_power_task);
    configASSERT(ok == pdPASS);
}

/* Runs in the NimBLE host task when the encrypted link becomes ready. */
static void on_hid_ready(void)
{
    if (s_a_held && !s_a_down_sent) {
        if (ble_hid_send_f13(true) == ESP_OK) {
            s_a_down_sent = true;
            ESP_LOGI(TAG, "F13 down (queued from wake/connect)");
        }
    }
    if (s_b_pending) {
        if (ble_hid_send_enter() == ESP_OK) {
            s_b_pending = false;
            ESP_LOGI(TAG, "sent Enter (queued while connecting)");
        }
    }
}

static void on_button(bool pressed)
{
    idle_activity_touch();
    s_a_held = pressed;

    if (pressed) {
        if (ble_hid_send_f13(true) == ESP_OK) {
            s_a_down_sent = true;
            ESP_LOGI(TAG, "F13 down");
        } else {
            s_a_down_sent = false;
            ESP_LOGW(TAG, "F13 down queued until link is ready");
        }
    } else if (s_a_down_sent) {
        s_a_down_sent = false;
        if (ble_hid_send_f13(false) == ESP_OK) {
            ESP_LOGI(TAG, "F13 up");
        }
    } else if (ble_hid_ready()) {
        /* Down was never sent (released before reconnect); clear host state. */
        ble_hid_send_f13(false);
        ESP_LOGI(TAG, "F13 up (no queued down)");
    } else {
        ESP_LOGI(TAG, "F13 release ignored: no down was sent");
    }
}

static void on_button_b_click(void)
{
    idle_activity_touch();
    if (ble_hid_send_enter() == ESP_OK) {
        ESP_LOGI(TAG, "sent Enter");
    } else {
        s_b_pending = true;
        ESP_LOGW(TAG, "Enter queued until link is ready");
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
        } else if (c == 'e') {
            ESP_LOGI(TAG, "TEST: B click action");
            on_button_b_click();
        }
    }
}
#endif

void app_main(void)
{
    board_early_init();

    const esp_sleep_wakeup_cause_t wake_cause = esp_sleep_get_wakeup_cause();
    if (wake_cause == ESP_SLEEP_WAKEUP_EXT0) {
        ESP_LOGI(TAG, "woke from deep sleep by button A");
    } else if (wake_cause != ESP_SLEEP_WAKEUP_UNDEFINED) {
        ESP_LOGI(TAG, "wakeup cause: %d", (int)wake_cause);
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    /* Between BLE events the CPU drops to 10 MHz (XTAL/4) instead of 40 MHz,
     * and ramps to 80 MHz whenever the Bluetooth controller is active. Light
     * sleep is intentionally disabled: the ESP32 needs an external 32 kHz
     * clock for BLE modem sleep plus light sleep, and the StickC Plus2 does
     * not wire one to the ESP32. Bluetooth modem sleep itself is enabled in
     * sdkconfig. Fall back to higher minimum frequencies if a value is
     * rejected so a bad PM config can never brick the boot. */
    esp_pm_config_t pm = {
        .max_freq_mhz = 80,
        .min_freq_mhz = 10,
        .light_sleep_enable = false,
    };
    esp_err_t pm_err = esp_pm_configure(&pm);
    if (pm_err != ESP_OK) {
        ESP_LOGW(TAG, "min CPU 10 MHz rejected (%s); trying 20 MHz",
                 esp_err_to_name(pm_err));
        pm.min_freq_mhz = 20;
        pm_err = esp_pm_configure(&pm);
    }
    if (pm_err != ESP_OK) {
        ESP_LOGW(TAG, "min CPU 20 MHz rejected (%s); using 40 MHz",
                 esp_err_to_name(pm_err));
        pm.min_freq_mhz = 40;
        pm_err = esp_pm_configure(&pm);
    }
    if (pm_err != ESP_OK) {
        ESP_LOGW(TAG, "power management config failed: %s",
                 esp_err_to_name(pm_err));
    } else {
        ESP_LOGI(TAG, "CPU frequency range: %d-%d MHz", pm.min_freq_mhz,
                 pm.max_freq_mhz);
    }

    battery_init();
    ble_hid_set_ready_callback(on_hid_ready);
    ble_hid_init();
    power_manager_init();
    button_init(on_button, on_button_b_click);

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

    ESP_LOGI(TAG, "ready: hold A = F13; B click = Enter; idle sleep = %d s",
             CONFIG_APP_IDLE_SLEEP_SECONDS);
}
