# BLE keyboard module: HID over GATT host driver for external BLE keyboards
# on the BLE client layer (cdc_bleclient).

idf_component_register(
    SRCS
        "src/BleKeyboardModule.cpp"
        "src/BleKeyboardDriver.cpp"
        "src/HidReportParser.cpp"
        "src/KeyTranslator.cpp"
    INCLUDE_DIRS
        "include"
    REQUIRES
        cdc_core
        cdc_hal
        cdc_ui
        cdc_views
        cdc_log
        cdc_keyboard
        cdc_os_ui
        cdc_bleclient
        serial_cmd
        esp_timer
)
