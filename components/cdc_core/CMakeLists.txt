# CDC Badge OS - Core Component
# ServiceRegistry, EventBus

# Agent debug sources (cdc_badge_agent env only)
set(agent_debug_srcs "")
if(CDC_AGENT_DEBUG)
    set(agent_debug_srcs "src/DebugProbe.cpp" "src/SleepTrace.cpp")
endif()

idf_component_register(
    SRCS
        "src/AttestationKeyService.cpp"
        "src/ServiceRegistry.cpp"
        "src/Cp437.cpp"
        "src/JsonWriter.cpp"
        "src/CpuStats.cpp"
        "src/EventBus.cpp"
        "src/Feedback.cpp"
        "src/MainWatchdog.cpp"
        "src/KeyStore.cpp"
        "src/NvsSpace.cpp"
        "src/PinManager.cpp"
        "src/ModuleRegistry.cpp"
        "src/SleepBackstop.cpp"
        "src/SystemLock.cpp"
        "src/TropicStorage.cpp"
        "src/TropicSlotMap.cpp"
        "src/Crypto.cpp"
        "src/Rsa.cpp"
        "src/X509.cpp"
        "src/KeyFingerprint.cpp"
        "src/UsbManager.cpp"
        "src/UsbServiceManager.cpp"
        "src/UsbKeepUnlocked.cpp"
        "src/IKeyboardProvider.cpp"
        "src/pin_storage_c.cpp"
        "src/FactoryReset.cpp"
        ${agent_debug_srcs}
    INCLUDE_DIRS
        "include"
    REQUIRES
        freertos
        esp_timer
        esp_hal_wdt
        esp_hw_support
        nvs_flash
        esp_partition
        cdc_hal
        cdc_log
        mbedtls
        espressif__libsodium
)
