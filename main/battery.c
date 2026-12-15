#include "battery.h"

#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"

/* M5StickC Plus2: VBAT -> 1:1 resistor divider -> GPIO38 (ADC1 channel 2). */
#define BATTERY_ADC_UNIT ADC_UNIT_1
#define BATTERY_ADC_CHANNEL ADC_CHANNEL_2
#define BATTERY_SAMPLES 16
/* Approximate full scale at 12 dB attenuation, in millivolts. */
#define ADC_FULL_SCALE_MV 3100

static const char *TAG = "battery";
static adc_oneshot_unit_handle_t s_adc;

void battery_init(void)
{
    const adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = BATTERY_ADC_UNIT,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    esp_err_t err = adc_oneshot_new_unit(&unit_cfg, &s_adc);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ADC init failed: %s", esp_err_to_name(err));
        s_adc = NULL;
        return;
    }
    const adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    err = adc_oneshot_config_channel(s_adc, BATTERY_ADC_CHANNEL, &chan_cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ADC channel config failed: %s", esp_err_to_name(err));
    }
}

uint8_t battery_percent(void)
{
    if (!s_adc) {
        return 0;
    }

    int sum = 0;
    int valid = 0;
    for (int i = 0; i < BATTERY_SAMPLES; i++) {
        int raw = 0;
        if (adc_oneshot_read(s_adc, BATTERY_ADC_CHANNEL, &raw) == ESP_OK) {
            sum += raw;
            valid++;
        }
    }
    if (valid == 0) {
        return 0;
    }

    /* Divider is 1:1. Raw 12-bit reading -> pin mV -> battery mV. */
    int pin_mv = (sum / valid) * ADC_FULL_SCALE_MV / 4095;
    int vbat_mv = pin_mv * 2;

    static const struct {
        int mv;
        uint8_t pct;
    } curve[] = {
        {4200, 100}, {4100, 90}, {4000, 80}, {3900, 70}, {3800, 60},
        {3700, 50},  {3600, 35}, {3500, 20}, {3400, 10}, {3300, 5},
        {3200, 0},
    };
    const int n = sizeof(curve) / sizeof(curve[0]);
    if (vbat_mv >= curve[0].mv) {
        return 100;
    }
    for (int i = 1; i < n; i++) {
        if (vbat_mv >= curve[i].mv) {
            int span = curve[i - 1].mv - curve[i].mv;
            int off = vbat_mv - curve[i].mv;
            int pct = curve[i].pct + off * (curve[i - 1].pct - curve[i].pct) / span;
            return (uint8_t)pct;
        }
    }
    return 0;
}
