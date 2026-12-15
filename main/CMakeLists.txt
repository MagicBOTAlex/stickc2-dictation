set(srcs "main.c" "button.c" "battery.c" "ble_hid.c" "ota_ble.c")
set(include_dirs ".")
set(priv_requires app_update esp_adc esp_driver_gpio esp_pm esp_timer nvs_flash esp_hid bt)

idf_component_register(SRCS "${srcs}"
                       INCLUDE_DIRS "${include_dirs}"
                       PRIV_REQUIRES ${priv_requires})
