# RTC Module (DS3231 on the expansion bus)

idf_component_register(
    SRCS
        "src/RtcModule.cpp"
    INCLUDE_DIRS
        "include"
    REQUIRES
        cdc_core
        cdc_ui
        cdc_views
        cdc_os_ui
        cdc_hal
        cdc_log
)
