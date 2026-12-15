#include "button.h"

#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define BUTTON_A_GPIO GPIO_NUM_37
#define BUTTON_B_GPIO GPIO_NUM_39
#define DEBOUNCE_MS 20
#define DOUBLE_CLICK_MS 350

static const char *TAG = "button";

static TaskHandle_t s_a_task;
static TaskHandle_t s_b_task;
static button_callback_t s_a_callback;
static button_action_callback_t s_b_single_callback;
static button_action_callback_t s_b_double_callback;

static void IRAM_ATTR button_a_isr(void *arg)
{
    BaseType_t higher_priority_task_woken = pdFALSE;
    (void)arg;
    xTaskNotifyFromISR(s_a_task, 1, eSetValueWithoutOverwrite,
                       &higher_priority_task_woken);
    if (higher_priority_task_woken) {
        portYIELD_FROM_ISR();
    }
}

static void IRAM_ATTR button_b_isr(void *arg)
{
    BaseType_t higher_priority_task_woken = pdFALSE;
    (void)arg;
    xTaskNotifyFromISR(s_b_task, 1, eSetValueWithoutOverwrite,
                       &higher_priority_task_woken);
    if (higher_priority_task_woken) {
        portYIELD_FROM_ISR();
    }
}

static bool button_a_raw_pressed(void)
{
    return gpio_get_level(BUTTON_A_GPIO) == 0;
}

static bool button_b_raw_pressed(void)
{
    return gpio_get_level(BUTTON_B_GPIO) == 0;
}

static void button_a_task(void *arg)
{
    (void)arg;
    bool pressed = false;

    for (;;) {
        /* Block indefinitely while idle; the GPIO edge wakes this task. */
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        bool first = button_a_raw_pressed();
        vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_MS));
        bool second = button_a_raw_pressed();
        if (first != second) {
            /* Edge during the debounce window; let the new edge wake us. */
            continue;
        }

        if (second != pressed) {
            pressed = second;
            ESP_LOGI(TAG, "button A %s", pressed ? "pressed" : "released");
            s_a_callback(pressed);
        }
    }
}

/*
 * Button B state machine (clicks: 0 = none, 1 = first click released and
 * waiting for a second press, 2 = double click press, waiting for release).
 * A single click fires after DOUBLE_CLICK_MS of no second press; a double
 * click fires on the second press so Enter is immediate.
 */
static void button_b_task(void *arg)
{
    (void)arg;
    bool stable_pressed = false;
    int clicks = 0;
    TickType_t first_release_tick = 0;
    const TickType_t window = pdMS_TO_TICKS(DOUBLE_CLICK_MS);

    for (;;) {
        TickType_t wait = portMAX_DELAY;
        if (clicks == 1 && !stable_pressed) {
            TickType_t elapsed = xTaskGetTickCount() - first_release_tick;
            wait = (elapsed < window) ? (window - elapsed) : 0;
        }

        uint32_t notified = ulTaskNotifyTake(pdTRUE, wait);
        if (notified == 0) {
            if (clicks == 1 && !stable_pressed) {
                clicks = 0;
                ESP_LOGI(TAG, "button B single click");
                s_b_single_callback();
            }
            continue;
        }

        bool first = button_b_raw_pressed();
        vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_MS));
        bool second = button_b_raw_pressed();
        if (first != second) {
            continue;
        }
        if (second == stable_pressed) {
            continue;
        }
        stable_pressed = second;

        if (stable_pressed) {
            if (clicks == 0) {
                clicks = 1;
            } else if (clicks == 1) {
                clicks = 2;
                ESP_LOGI(TAG, "button B double click");
                s_b_double_callback();
            }
        } else {
            if (clicks == 1) {
                first_release_tick = xTaskGetTickCount();
            } else if (clicks == 2) {
                clicks = 0;
            }
        }
    }
}

void button_init(button_callback_t a_callback,
                 button_action_callback_t b_single_callback,
                 button_action_callback_t b_double_callback)
{
    s_a_callback = a_callback;
    s_b_single_callback = b_single_callback;
    s_b_double_callback = b_double_callback;

    const gpio_config_t io = {
        .pin_bit_mask = (1ULL << BUTTON_A_GPIO) | (1ULL << BUTTON_B_GPIO),
        .mode = GPIO_MODE_INPUT,
        /* GPIO37/GPIO39 are input-only and have no internal pull-ups; the
         * board has external 10 kOhm pull-ups on both buttons. */
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_ANYEDGE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));

    BaseType_t ok = xTaskCreate(button_a_task, "button_a", 3072, NULL, 10, &s_a_task);
    configASSERT(ok == pdPASS);
    ok = xTaskCreate(button_b_task, "button_b", 3072, NULL, 10, &s_b_task);
    configASSERT(ok == pdPASS);

    ESP_ERROR_CHECK(gpio_install_isr_service(0));
    ESP_ERROR_CHECK(gpio_isr_handler_add(BUTTON_A_GPIO, button_a_isr, NULL));
    ESP_ERROR_CHECK(gpio_isr_handler_add(BUTTON_B_GPIO, button_b_isr, NULL));
}
