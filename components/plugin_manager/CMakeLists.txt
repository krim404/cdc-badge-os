# Plugin Manager - loads WASM plugins from the /plugins FAT-FS partition,
# instantiates them in the WAMR runtime, and routes host API calls.

# Timing of the HTTP transfers for DBG NET, in the cdc_badge_agent env only.
set(agent_srcs "")
if(CDC_AGENT_DEBUG)
    set(agent_srcs "src/HttpStats.cpp")
endif()

idf_component_register(
    SRCS
        ${agent_srcs}
        "src/PluginManager.cpp"
        "src/PluginStorage.cpp"
        "src/PluginManifest.cpp"
        "src/CapabilityChecker.cpp"
        "src/Prerequisites.cpp"
        "src/PluginListView.cpp"
        "src/PluginInfoView.cpp"
        "src/PluginInstall.cpp"
        "src/PluginShop.cpp"
        "src/PluginShopView.cpp"
        "src/ShopCatalog.cpp"
        "src/ShopJob.cpp"
        "src/ShopUi.cpp"
        "src/LanguageCatalog.cpp"
        "src/LanguageDownload.cpp"
        "src/LanguageDownloadView.cpp"
        "src/PluginCounts.cpp"
        "src/Plugin.cpp"
        "src/PluginCallGuard.cpp"
        "src/WamrImports.cpp"
        "src/plugin_log_bridge.cpp"
        "src/host_api_log.cpp"
        "src/host_api_time.cpp"
        "src/host_api_power.cpp"
        "src/host_api_ui.cpp"
        "src/host_api_ui_views.cpp"
        "src/host_api_canvas.cpp"
        "src/PluginUiState.cpp"
        "src/PluginDescription.cpp"
        "src/host_api_i18n.cpp"
        "src/host_api_nvs.cpp"
        "src/host_api_fs.cpp"
        "src/host_api_event.cpp"
        "src/host_api_gpio.cpp"
        "src/host_api_wifi.cpp"
        "src/host_api_http.cpp"
        "src/HttpDeadline.cpp"
        "src/host_api_socket.cpp"
        "src/host_api_crypto.cpp"
        "src/host_api_se.cpp"
        "src/host_api_sysinfo.cpp"
        "src/host_api_cmd.cpp"
        "src/CmdReply.cpp"
        "src/host_api_ble.cpp"
        "src/host_api_msg.cpp"
        "src/host_api_net.cpp"
        "src/host_api_lifecycle.cpp"
        "src/host_api_ext_feature.cpp"
        "src/host_api_vcard.cpp"
        "src/host_api_qr.cpp"
        "src/host_api_image.cpp"
        "src/host_api_surface.cpp"
        "src/host_api_display.cpp"
        "src/host_api_keypad.cpp"
        "src/host_api_usb.cpp"
        "src/host_api_pixel_strip.cpp"
        "src/host_api_uart.cpp"
        "src/PluginTrigger.cpp"
        "src/UartTrigger.cpp"
        "src/GpioTrigger.cpp"
        "src/host_api_spi.cpp"
        "src/host_api_lockscreen.cpp"
        "src/host_api_alarm.cpp"
        "src/host_api_key.cpp"
        "src/SshAuthBlob.cpp"
        "src/host_api_strings.cpp"
        "src/host_str_conv.cpp"
        "src/PluginSerialCommands.cpp"
        "src/GpioSerialCommands.cpp"
    INCLUDE_DIRS
        "include"
    PRIV_INCLUDE_DIRS
        "src"
    REQUIRES
        cdc_core
        cdc_keyboard
        cdc_hal
        cdc_log
        cdc_ui
        cdc_views
        cdc_os_ui
        cdc_msg
        mod_vcard
        mod_2fa
        mod_sao
        cdc_image
        serial_cmd
        wamr_runtime
        fatfs
        wear_levelling
        nvs_flash
        spi_flash
        espressif__cjson
        esp_timer
        esp_driver_gpio
        esp_driver_spi
        esp_driver_uart
        esp_adc
        esp_http_client
        tcp_transport
        esp-tls
        lwip
        mbedtls
        espressif__led_strip
        usb_badge
)

# HttpDeadline.cpp ends reads of an expired HTTP exchange. -u keeps its object in the link.
target_link_libraries(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=esp_transport_read" "-u __wrap_esp_transport_read")
if(CDC_AGENT_DEBUG)
    target_link_libraries(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=esp_transport_poll_read" "-Wl,--wrap=mbedtls_net_recv")
endif()
