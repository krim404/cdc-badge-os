#pragma once

// CDC Badge v1.0 Hardware Configuration
// All pin definitions in one place

#include "driver/gpio.h"

// === I2C Buses ===
// I2C0: Charging IC (BQ25895) + IO Expander (TCA9535). Also routed to header
// J3 pins 27/28: a device there can read key presses and write charger
// registers; the charger configuration service rewrites its registers every 10 s.
// Both I2C buses have external 10 kOhm pull-ups.
#define I2C0_SDA_PIN GPIO_NUM_17
#define I2C0_SCL_PIN GPIO_NUM_18

// I2C1: Expansion header
#define I2C1_SDA_PIN GPIO_NUM_47
#define I2C1_SCL_PIN GPIO_NUM_48

// === IO Expander (TCA9535) ===
#define EXPANDER_ADDR 0x20
#define EXP_IRQ_PIN GPIO_NUM_1     // External pull-up R9 10 kOhm

// === Power / Charging (BQ25895) ===
#define BQ25895_ADDR 0x6A
#define CHG_DSEL_PIN GPIO_NUM_21    // Unused: the charger runs no D+/D- detection (AUTO_DPDM_EN=0)
#define CHG_IRQ_PIN GPIO_NUM_39    // External pull-up R20 10 kOhm

// === Display (E-Paper GDEY029T94) ===
// Note: SPI pins configured via CalEPD Kconfig
#define EPD_LED_PIN GPIO_NUM_8      // Backlight/Frontlight
// Frontlight PWM (low-speed LEDC, XTAL clock), reserved for the firmware.
// Users include driver/ledc.h.
#define EPD_LED_LEDC_TIMER LEDC_TIMER_0
#define EPD_LED_LEDC_CHANNEL LEDC_CHANNEL_0
#define EPD_CS_PIN GPIO_NUM_41     // External pull-up R38 47 kOhm
#define EPD_DC_PIN GPIO_NUM_45
#define EPD_RST_PIN GPIO_NUM_46
#define EPD_BUSY_PIN GPIO_NUM_42

// === SPI Bus (shared: Display + TROPIC01) ===
#define SPI_SCLK_PIN GPIO_NUM_12
#define SPI_MISO_PIN GPIO_NUM_11   // External pull-up R3 47 kOhm
#define SPI_MOSI_PIN GPIO_NUM_13

// === TROPIC01 Secure Element ===
#define TR01_CS_PIN GPIO_NUM_10    // External pull-up R37 47 kOhm
#define TR01_IRQ_PIN GPIO_NUM_38   // Unused: TROPIC01 GPO, also header J3 pin 37; the firmware polls the chip

// === Buttons ===
#define FLASH_BTN_PIN GPIO_NUM_0    // Flash/Power button

// === Expansion Ports ===
// SAO (Shitty Add-On) Port
#define SAO_GPIO1_PIN GPIO_NUM_15
#define SAO_GPIO2_PIN GPIO_NUM_16
#define SAO_EEPROM_ADDR 0x50

// Grove Port
#define GROVE_0_PIN GPIO_NUM_2
#define GROVE_1_PIN GPIO_NUM_3
// I2C on the Grove port (GroveI2c.cpp). The badge has no pull-ups on these pins.
#define GROVE_I2C_SCL_PIN GROVE_0_PIN
#define GROVE_I2C_SDA_PIN GROVE_1_PIN
