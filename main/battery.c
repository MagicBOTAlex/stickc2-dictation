#include "battery.h"

#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"

/* M5StickC Plus2: VBAT -> 1:1 resistor divider -> GPIO38 (ADC1 channel 2). */
#define BATTERY_ADC_UNIT ADC_UNIT_1
#define BATTERY_ADC_CHANNEL ADC_CHANNEL_2
#define BATTERY_SAMPLES 16
/* Approximate full scale at 12 dB attenuation, in millivolts. */
#define ADC_FULL_SCALE_MV 3100

/* External-power heuristic thresholds (millivolts at the battery). */
#define POWER_FULL_MV 4100
#define POWER_RISE_MV 30
#define POWER_DROP_MV 80

static const char *TAG = "battery";
static adc_oneshot_unit_handle_t s_adc;

static bool s_power_likely;
static int s_anchor_mv = -1;
static int s_peak_mv = -1;

static int read_vbat_mv(void)
{
    if (!s_adc) {
        return -1;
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
        return -1;
    }

    /* Divider is 1:1. Raw 12-bit reading -> pin mV -> battery mV. */
    int pin_mv = (sum / valid) * ADC_FULL_SCALE_MV / 4095;
    return pin_mv * 2;
}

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
        return;
    }

    /* Establish the starting reference for the charging trend. */
    (void)battery_external_power_likely();
}

uint8_t battery_percent(void)
{
    int vbat_mv = read_vbat_mv();
    if (vbat_mv < 0) {
        return 0;
    }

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

bool battery_external_power_likely(void)
{
    int vbat_mv = read_vbat_mv();
    if (vbat_mv < 0) {
        return false;
    }

    if (!s_power_likely) {
        if (vbat_mv >= POWER_FULL_MV) {
            s_power_likely = true;
            s_peak_mv = vbat_mv;
            ESP_LOGI(TAG, "external power likely: vbat %d mV (near full)", vbat_mv);
            return true;
        }
        if (s_anchor_mv < 0 || vbat_mv <= s_anchor_mv) {
            s_anchor_mv = vbat_mv;
            s_peak_mv = vbat_mv;
            return false;
        }
        if (vbat_mv - s_anchor_mv >= POWER_RISE_MV) {
            s_power_likely = true;
            s_peak_mv = vbat_mv;
            ESP_LOGI(TAG, "external power likely: vbat %d mV (risen from %d mV)",
                     vbat_mv, s_anchor_mv);
            return true;
        }
        return false;
    }

    if (vbat_mv > s_peak_mv) {
        s_peak_mv = vbat_mv;
    }
    if (vbat_mv <= s_peak_mv - POWER_DROP_MV) {
        s_power_likely = false;
        s_anchor_mv = vbat_mv;
        s_peak_mv = vbat_mv;
        ESP_LOGI(TAG, "external power likely removed: vbat %d mV (peak %d mV)",
                 vbat_mv, s_peak_mv + POWER_DROP_MV);
        return false;
    }
    return true;
}

int battery_millivolts(void)
{
    return read_vbat_mv();
}
