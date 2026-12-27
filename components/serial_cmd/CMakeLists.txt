# CDC Badge OS - Serial Command Interface
# Modular command registration and processing

idf_component_register(
    SRCS
        "src/A11yKeyboard.cpp"
        "src/A11yOutput.cpp"
        "src/ListNavCommand.cpp"
        "src/CommandRegistry.cpp"
        "src/Console.cpp"
        "src/LineEditor.cpp"
        "src/SerialCmd.cpp"
    INCLUDE_DIRS
        "include"
    REQUIRES
        cdc_core
        cdc_hal
        bootloader_support
        efuse
        esp_driver_gpio
        esp_driver_uart
        freertos
        esp_timer
        usb_badge
        cdc_log
        cdc_os_ui
        cdc_views
        cdc_ui
        mbedtls
)
