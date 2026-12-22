# BLE Serial Module - Serial commands over Bluetooth Low Energy

idf_component_register(
    SRCS
        "src/BleSerialModule.cpp"
        "src/BleUartService.cpp"
    INCLUDE_DIRS
        "include"
    REQUIRES
        cdc_core
        cdc_hal
        cdc_log
        cdc_ui
        serial_cmd
        freertos
)
