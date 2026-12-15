cmake_minimum_required(VERSION 3.16.0)

set(PATCH_DIR "${CMAKE_SOURCE_DIR}/patches")
include("${PATCH_DIR}/apply_patch.cmake")

# Patch CalEPD for CDC Badge (MISO support + minimal build)
set(CALEPD_DIR "${CMAKE_SOURCE_DIR}/components/CalEPD")

# Overwrite CMakeLists.txt with minimal version (only GDEY029T94)
configure_file("${PATCH_DIR}/calepd_CMakeLists.txt" "${CALEPD_DIR}/CMakeLists.txt" COPYONLY)

# Share the SPI bus that SpiBus initializes first for the TROPIC01; the MISO
# pin in this patch has no effect because the first initialization wins.
apply_patch("${CALEPD_DIR}" "${PATCH_DIR}/calepd_spi_miso.patch")

# Patch CalEPD fast refresh: adds Gdey029T94::updateFast(), a single-flash
# full-screen refresh using the temperature-override waveform from the
# official Good Display demo (middle stage of the HAL refresh escalation)
apply_patch("${CALEPD_DIR}" "${PATCH_DIR}/calepd_fast_refresh.patch")

# Patch CalEPD mono-buffer accessor: adds Gdey029T94::monoBuffer(), read-only
# access to the 1-bit framebuffer (source of the agent debug frame capture)
apply_patch("${CALEPD_DIR}" "${PATCH_DIR}/calepd_mono_buffer_accessor.patch")

# Patch CalEPD busy-wait: each BUSY wait blocks on the falling-edge interrupt
# of the BUSY line (polled every tick only if the interrupt cannot be set up)
# and ends after 5 s, which outlasts the SSD1680 full-refresh waveform (~2 s).
# A timeout is recorded and reported by Gdey029T94::takeBusyTimeout(); while
# it is recorded, further waits return at once. Diffed against the tree with
# the three patches above applied.
apply_patch("${CALEPD_DIR}" "${PATCH_DIR}/calepd_busy_timeout.patch")

# Patch CalEPD partial refresh: it ends with the SSD1680 in deep sleep mode 1
# like the full and fast refreshes; the next refresh wakes it with the
# hardware reset in _wakeUp(). Diffed against the tree with the four patches
# above applied.
apply_patch("${CALEPD_DIR}" "${PATCH_DIR}/calepd_partial_sleep.patch")

# Patch CalEPD pin setup: EpdSpi::init() selects the GPIO function of the CS,
# DC, RST and BUSY pads with gpio_reset_pin() before it sets their direction.
apply_patch("${CALEPD_DIR}" "${PATCH_DIR}/calepd_gpio_func.patch")

# Patch CalEPD partial refresh: RAM2 gets the image the previous partial
# refresh sent, kept in Gdey029T94::_panel_buffer, so the partial waveform
# drives only the pixels that change. After Gdey029T94::forgetPanelImage()
# and before the first whole-panel partial, RAM2 gets the inverse of the new
# image and every pixel is driven. Diffed against the tree with the six
# patches above applied.
apply_patch("${CALEPD_DIR}" "${PATCH_DIR}/calepd_partial_previous_image.patch")

# Patch CalEPD full refresh: the mono branch of Gdey029T94::update() sends the
# row past _mono_buffer as 0x00 like updateFast(), without reading past the
# buffer. Diffed against the tree with the seven patches above applied.
apply_patch("${CALEPD_DIR}" "${PATCH_DIR}/calepd_update_mono_bound.patch")

# Patch Adafruit-GFX: removes the printf of every character drawn in the
# built-in font from Adafruit_GFX::write(). The build stops while
# Adafruit_GFX.cpp still contains an active printf.
set(GFX_DIR "${CMAKE_SOURCE_DIR}/components/Adafruit-GFX")
apply_patch("${GFX_DIR}" "${PATCH_DIR}/gfx_no_write_printf.patch")
file(STRINGS "${GFX_DIR}/Adafruit_GFX.cpp" GFX_PRINTF REGEX "^[ \t]*printf\\(")
if(GFX_PRINTF)
    message(FATAL_ERROR "Adafruit-GFX: Adafruit_GFX.cpp still prints: ${GFX_PRINTF}")
endif()

# Patch WAMR ESP-IDF platform port: os_self_thread() must work from any
# FreeRTOS task, not only pthreads
apply_patch("${CMAKE_SOURCE_DIR}/components/wamr_runtime/wasm-micro-runtime"
            "${PATCH_DIR}/wamr_espidf_self_thread.patch")

# Patch WAMR ESP-IDF platform port: os_mremap() zeroes the old linear memory
# block before it goes back to the heap when a plugin's memory grows
apply_patch("${CMAKE_SOURCE_DIR}/components/wamr_runtime/wasm-micro-runtime"
            "${PATCH_DIR}/wamr_espidf_mremap_zero.patch")

# Exclude upstream or legacy components
set(EXCLUDE_COMPONENTS libtropic)

# Global include directories (for tusb_config.h)
include_directories(BEFORE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/main
)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# lwIP SNTP accepts only an answer from the server it asked that echoes the
# transmit timestamp of the request (sntp_opts.h, level 2)
idf_build_set_property(COMPILE_DEFINITIONS "SNTP_CHECK_RESPONSE=2" APPEND)

project(cdc-badge-os)

# Patch TinyUSB DWC2 device driver: the interrupt handler fills an IN
# endpoint's TX FIFO, updates DIEPEMPMSK and schedules EP0 packets under the
# spinlock that dcd_edpt_xfer() holds, and dcd_edpt_stall() flushes the TX
# FIFO under it, so the two cores never interleave register accesses with a
# FIFO write. The patch is reapplied whenever the component manager fetches
# the component again.
# Managed components exist only once project() has fetched them.
idf_component_get_property(TINYUSB_DIR espressif__tinyusb COMPONENT_DIR)
apply_patch("${TINYUSB_DIR}" "${PATCH_DIR}/tinyusb_dwc2_txfifo_lock.patch")

# Patch TinyUSB CDC device class: an application read arms the OUT endpoint
# through a function call deferred to the USBD task, so a new OUT transfer
# never starts before cdcd_xfer_cb() has moved the previous packet from the
# endpoint buffer into the RX FIFO.
apply_patch("${TINYUSB_DIR}" "${PATCH_DIR}/tinyusb_cdc_rx_prep.patch")
