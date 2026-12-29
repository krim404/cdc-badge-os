# CDC Badge OS - Agent debug interface (DBG serial command)
# Sources are built in the cdc_badge_agent env only.

set(agent_debug_srcs "")
if(CDC_AGENT_DEBUG)
    set(agent_debug_srcs
        "src/AgentDebug.cpp"
        "src/AgentTask.cpp"
        "src/BootCount.cpp"
        "src/BootGuard.cpp"
        "src/ChargerDecode.cpp"
        "src/CryptoCommands.cpp"
        "src/DiagCommands.cpp"
        "src/EventRing.cpp"
        "src/FrameCodec.cpp"
        "src/FtmCommands.cpp"
        "src/KeySpec.cpp"
        "src/QueryCommands.cpp"
        "src/StripCommands.cpp"
    )
endif()

idf_component_register(
    SRCS
        ${agent_debug_srcs}
    INCLUDE_DIRS
        "include"
    REQUIRES
        cdc_core
        cdc_hal
        cdc_ui
        serial_cmd
        cdc_log
        mbedtls
        esp_timer
        esp_rom
        esp_system
        heap
)

# Dependencies of the agent sources; linked in the cdc_badge_agent env only.
if(CDC_AGENT_DEBUG)
    target_link_libraries(${COMPONENT_LIB} PRIVATE
        idf::cdc_os_ui
        idf::plugin_manager
        idf::usb_badge
        idf::cdc_scard
        idf::espcoredump
        idf::esp_app_format
        idf::esp_driver_gpio
        idf::esp_driver_rmt
        idf::esp_pm
    )
endif()
