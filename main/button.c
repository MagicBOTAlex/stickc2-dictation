#include "button.h"

#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define BUTTON_GPIO GPIO_NUM_37
#define DEBOUNCE_MS 20

static const char *TAG = "button";

static TaskHandle_t s_button_task;
static button_callback_t s_callback;

static void IRAM_ATTR button_isr(void *arg)
{
    BaseType_t higher_priority_task_woken = pdFALSE;
    (void)arg;
    xTaskNotifyFromISR(s_button_task, 1, eSetValueWithoutOverwrite, &higher_priority_task_woken);
    if (higher_priority_task_woken) {
        portYIELD_FROM_ISR();
    }
}

static bool button_raw_pressed(void)
{
    return gpio_get_level(BUTTON_GPIO) == 0;
}

static void button_task(void *arg)
{
    (void)arg;
    bool pressed = false;

    for (;;) {
        /* Block indefinitely while idle; the GPIO edge wakes this task. */
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        bool first = button_raw_pressed();
        vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_MS));
        bool second = button_raw_pressed();
        if (first != second) {
            /* Edge during the debounce window; let the new edge wake us. */
            continue;
        }

        if (second != pressed) {
            pressed = second;
            ESP_LOGI(TAG, "button A %s", pressed ? "pressed" : "released");
            s_callback(pressed);
        }
    }
}

void button_init(button_callback_t callback)
{
    s_callback = callback;

    const gpio_config_t io = {
        .pin_bit_mask = 1ULL << BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        /* GPIO37 is input-only and has no internal pull-up; the board has an
         * external 10 kOhm pull-up. */
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_ANYEDGE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));

    BaseType_t ok = xTaskCreate(button_task, "button", 3072, NULL, 10, &s_button_task);
    configASSERT(ok == pdPASS);

    ESP_ERROR_CHECK(gpio_install_isr_service(0));
    ESP_ERROR_CHECK(gpio_isr_handler_add(BUTTON_GPIO, button_isr, NULL));
}
