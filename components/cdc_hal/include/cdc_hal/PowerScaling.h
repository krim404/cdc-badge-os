/**
 * \file PowerScaling.h
 * \brief Dynamic frequency scaling and CPU power-down in light sleep.
 *
 * Without a power management lock the CPU runs at kPmMinCpuMhz. ESP-IDF holds
 * an ESP_PM_CPU_FREQ_MAX lock for every core outside its idle task and takes
 * it on interrupt entry, so the minimum applies only while both cores idle.
 * The drivers take their own locks while they work: SPI master and I2C per
 * transfer, RMT without DMA while a channel is enabled, Bluetooth and Wi-Fi
 * while their radio is awake (ESP_PM_APB_FREQ_MAX, CPU at 80 MHz). RMT with DMA
 * takes none: the LED strip holds an ESP_PM_CPU_FREQ_MAX lock per frame. The
 * UART driver takes one only while it sends, so a UART that receives has to run
 * from the crystal (UART_SCLK_XTAL). The
 * TinyUSB stack takes none; the badge holds one ESP_PM_CPU_FREQ_MAX lock while
 * USB is present, so the USB classes (FIDO2, CCID, MSC, HID, CDC) run at a fixed
 * clock.
 * Automatic light sleep stays off; light sleep is entered only by the sleep
 * controller.
 */

#pragma once

namespace cdc::hal {

/** \brief Lowest CPU frequency in MHz: the 40 MHz crystal, without the PLL as CPU clock. */
inline constexpr int kPmMinCpuMhz = 40;

/**
 * \brief Starts frequency scaling between kPmMinCpuMhz and the configured CPU
 *        frequency, keeps the CPU powered down in light sleep and holds the USB
 *        lock until the first powerScalingSetUsbPresent() call.
 *
 * Call once at boot, before the drivers and radios start.
 *
 * \return true if frequency scaling runs; CPU power-down in light sleep is
 *         optional and only logged when it is unavailable.
 */
bool powerScalingInit();

/**
 * \brief Holds or releases the CPU frequency lock for USB.
 * \param usbPresent VBUS present or a USB host has enumerated the badge.
 */
void powerScalingSetUsbPresent(bool usbPresent);

}  // namespace cdc::hal
