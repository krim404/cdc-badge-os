# CDC Badge OS - Hardware Abstraction Layer

idf_component_register(
    SRCS
        "src/EpaperDisplay.cpp"
        "src/GfxClip.cpp"
        "src/SpiBus.cpp"
        "src/I2cBus.cpp"
        "src/GroveI2c.cpp"
        "src/TCA9535Keypad.cpp"
        "src/EspHardware.cpp"
        "src/Rtc.cpp"
        "src/Ds3231.cpp"
        "src/TlsTrust.cpp"
        "src/SleepController.cpp"
        "src/PowerScaling.cpp"
        "src/Tropic01Element.cpp"
        "src/BQ25895Power.cpp"
        "src/libtropic_port_esp32.cpp"
        "src/WifiController.cpp"
        "src/BluetoothController.cpp"
        "src/BleAdvParser.cpp"
    INCLUDE_DIRS
        "include"
    REQUIRES
        cdc_core
        cdc_log
        esp_driver_gpio
        esp_driver_i2c
        esp_driver_ledc
        esp_driver_spi
        esp_driver_tsens
        esp_driver_uart
        nvs_flash
        freertos
        CalEPD
        libtropic_sdk
        mbedtls
        esp_wifi
        esp_netif
        esp_phy
        esp_pm
        bt
)

# NimBLE installs its own bond store callbacks whenever it initializes the
# store; BluetoothController.cpp wraps the initializer.
target_link_libraries(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=ble_store_config_init" "-u __wrap_ble_store_config_init")
