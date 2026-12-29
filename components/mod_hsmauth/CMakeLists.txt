# YubiHSM Auth Module - credentials for a YubiHSM 2 over the shared CCID interface

idf_component_register(
    SRCS
        "src/HsmAuthModule.cpp"
        "src/HsmAuthApplet.cpp"
    INCLUDE_DIRS
        "include"
    PRIV_INCLUDE_DIRS
        "src"
    REQUIRES
        cdc_core
        cdc_scard
        cdc_log
    PRIV_REQUIRES
        cdc_ui
        cdc_views
        esp_timer
        nvs_flash
)
