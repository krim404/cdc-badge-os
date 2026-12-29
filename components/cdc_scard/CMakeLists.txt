# Smartcard Component - CCID transport, APDU parser, applet dispatcher

idf_component_register(
    SRCS
        "src/scard.cpp"
        "src/scard_usb.cpp"
        "src/ccid.cpp"
        "src/ccid_driver.cpp"
        "src/apdu.cpp"
        "src/resp_chain.cpp"
        "src/mgmt.cpp"
        "src/scp.cpp"
        "src/scp_crypto.cpp"
        "src/scp_keys.cpp"
        "src/sd.cpp"
    INCLUDE_DIRS
        "include"
    REQUIRES
        cdc_core
        cdc_log
        freertos
        espressif__tinyusb
    PRIV_REQUIRES
        cdc_hal
        esp_timer
        mbedtls
)
