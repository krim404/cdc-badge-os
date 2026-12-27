# CDC UI Framework - Core UI infrastructure (I18n, keyboard layout settings, ViewStack, IView)

# Agent debug sources (cdc_badge_agent env only)
set(agent_debug_srcs "")
if(CDC_AGENT_DEBUG)
    set(agent_debug_srcs "src/JsonDescribeSink.cpp")
endif()

idf_component_register(
    SRCS
        "src/I18n.cpp"
        "src/ViewStack.cpp"
        "src/KeyboardInput.cpp"
        "src/TextDescribeSink.cpp"
        "src/AltText.cpp"
        "src/A11yAnnouncer.cpp"
        "src/A11ySetting.cpp"
        "src/A11yStatus.cpp"
        "src/TextCapture.cpp"
        "src/Describe.cpp"
        "src/DescriptionRecorder.cpp"
        "src/ListNav.cpp"
        "src/LayoutSetting.cpp"
        "src/DescriptionAmends.cpp"
        ${agent_debug_srcs}
    INCLUDE_DIRS
        "include"
    EMBED_TXTFILES
        "../../assets/i18n/lang_de.json"
        "../../assets/i18n/kbd_de.json"
    REQUIRES
        cdc_core
        cdc_keyboard
        cdc_hal
        cdc_log
        nvs_flash
        esp_timer
        freertos
        espressif__cjson
        fatfs
        mbedtls
)
