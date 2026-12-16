#include "button.h"

#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define BUTTON_A_GPIO ((gpio_num_t)BUTTON_A_GPIO_NUM)
#define BUTTON_B_GPIO ((gpio_num_t)BUTTON_B_GPIO_NUM)
#define DEBOUNCE_MS 20

static const char *TAG = "button";

static TaskHandle_t s_a_task;
static TaskHandle_t s_b_task;
static button_callback_t s_a_callback;
static button_action_callback_t s_b_click_callback;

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
    bool pressed = button_a_raw_pressed();
    if (pressed) {
        /* Deep-sleep wake: the press happened while the ESP32 was off, so
         * there is no edge to wait for. Report it immediately. */
        ESP_LOGI(TAG, "button A already held at startup");
        s_a_callback(true);
    }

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

/* Button B: one debounced press = one action. Release only re-arms it. */
static void button_b_task(void *arg)
{
    (void)arg;
    bool pressed = button_b_raw_pressed();
    if (pressed) {
        /* Deep-sleep wake by clicking B: there is no press edge after boot. */
        ESP_LOGI(TAG, "button B already held at startup");
        s_b_click_callback();
    }

    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        bool first = button_b_raw_pressed();
        vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_MS));
        bool second = button_b_raw_pressed();
        if (first != second) {
            continue;
        }

        if (second != pressed) {
            pressed = second;
            if (pressed) {
                ESP_LOGI(TAG, "button B click");
                s_b_click_callback();
            }
        }
    }
}

void button_init(button_callback_t a_callback,
                 button_action_callback_t b_click_callback)
{
    s_a_callback = a_callback;
    s_b_click_callback = b_click_callback;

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
