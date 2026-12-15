# BLE client devices: the badge as central and GATT client of paired devices
# (registry, pairing, reconnects, driver interface).

idf_component_register(
    SRCS
        "src/BleClientManager.cpp"
        "src/BleClientRegistry.cpp"
        "src/AdvMatch.cpp"
    INCLUDE_DIRS
        "include"
    REQUIRES
        cdc_core
        cdc_hal
        cdc_log
        nvs_flash
        esp_timer
)
