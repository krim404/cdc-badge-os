# USB Badge Component - TinyUSB CDC Serial

idf_component_register(
    SRCS "usb_cdc.cpp" "usb_hid.cpp" "usb_msc.cpp"
    INCLUDE_DIRS "include" "."
    REQUIRES cdc_core cdc_log freertos esp_driver_gpio espressif__tinyusb
    PRIV_REQUIRES esp_hw_support soc
)
