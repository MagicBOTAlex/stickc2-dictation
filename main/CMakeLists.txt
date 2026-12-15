set(srcs "main.c" "button.c" "ble_hid.c")
set(include_dirs ".")
set(priv_requires esp_driver_gpio esp_pm esp_timer nvs_flash esp_hid bt)

idf_component_register(SRCS "${srcs}"
                       INCLUDE_DIRS "${include_dirs}"
                       PRIV_REQUIRES ${priv_requires})
