/**
 * Feature Flags - Compile-time feature toggles
 *
 * Set to 0 to completely disable a feature (zero overhead).
 * When disabled, related code is not compiled at all.
 */

#pragma once

#include "sdkconfig.h"

// ============================================================================
// Security Features
// ============================================================================

// Secure Serial (require PIN for serial commands)
// Maps from Kconfig CONFIG_SECURE_SERIAL
#ifdef CONFIG_SECURE_SERIAL
#define FEATURE_SECURE_SERIAL 1
#else
#ifndef FEATURE_SECURE_SERIAL
#define FEATURE_SECURE_SERIAL 0
#endif
#endif

// NVS Editor destructive actions (privileged tool)
#ifndef FEATURE_NVS_EDIT
#define FEATURE_NVS_EDIT 0
#endif

// TROPIC01 pairing-key provisioning over serial (TR01 PAIR_WRITE /
// PAIR_INVALIDATE). Default OFF: these drive IRREVERSIBLE one-shot pairing-slot
// operations and must not exist in a normal build, so they cannot be triggered
// by accident over serial. Enable only for a dedicated provisioning firmware
// built explicitly with -DFEATURE_PROVISIONING=1 (see tools/provision.py), then
// reflash the normal release image. See the production hardening guide
// (website/src/content/docs/dev/production-hardening.md).
#ifndef FEATURE_PROVISIONING
#define FEATURE_PROVISIONING 0
#endif

// Plugin AOT (ahead-of-time native code). Default off: AOT artifacts run as
// native machine code and bypass the WASM bounds-checked sandbox, so only
// interpreted bytecode is loaded/accepted unless this is explicitly enabled.
#ifndef FEATURE_PLUGIN_AOT
#define FEATURE_PLUGIN_AOT 0
#endif

// Lock the on-device system folder (plugins, i18n) read-only/hidden/system at
// mount. Default off: an opt-in security feature so a USB-MSC host cannot modify
// or delete system files. Off by default so plugin upload/overwrite/delete over
// serial work normally without read-only attributes blocking them.
#ifndef FEATURE_PLUGIN_SYSTEM_LOCK
#define FEATURE_PLUGIN_SYSTEM_LOCK 0
#endif

// Default plugin shop source: the https base URL of a site that serves the
// plugin catalog as catalog.json (plugin_manager/ShopCatalog.h).
#ifndef FEATURE_PLUGIN_SHOP_URL
#define FEATURE_PLUGIN_SHOP_URL "https://krim404.github.io/cdc-badge-plugins/"
#endif

// Default language catalog base: the https URL of the folders that serve the
// language catalog per firmware version, `<base><version>/catalog.json`
// (plugin_manager/LanguageCatalog.h).
#ifndef FEATURE_LANG_CATALOG_URL
#define FEATURE_LANG_CATALOG_URL "https://krim404.github.io/cdc-badge-os/i18n/"
#endif

// ============================================================================
// Content Viewers (image decode + Markdown rendering)
// ============================================================================

// Image viewer decoders. Each format is gated independently so an over-budget
// decoder can be dropped without code changes (flash measured via idf.py size).
#ifndef FEATURE_IMG_JPEG
#define FEATURE_IMG_JPEG 1
#endif
#ifndef FEATURE_IMG_PNG
#define FEATURE_IMG_PNG 1
#endif

// Markdown rendering in the scrollable text viewer.
#ifndef FEATURE_MARKDOWN
#define FEATURE_MARKDOWN 1
#endif

// ============================================================================
// Display / E-Paper Refresh Policy
// ============================================================================
// The panel escalates refreshes to bound ghosting while minimising visible
// flashing: after FEATURE_EPD_MAX_PARTIALS_BEFORE_FAST consecutive partial
// updates the next refresh is promoted to FAST (single flash cycle), and after
// FEATURE_EPD_MAX_FASTS_BEFORE_FULL fast refreshes the next one is promoted to
// FULL (multi-flash OTP waveform, complete clean). PARTIAL_LIGHT updates never
// count. A screen that stays on the panel for a long time (the lock screen)
// gets a FULL refresh once FEATURE_EPD_SETTLE_AFTER_REFRESHES refreshes ran
// since the last FULL. A long-press on key '5' forces a manual FULL refresh at
// any time.

// Escalate to a FAST refresh after this many consecutive PARTIAL updates.
#ifndef FEATURE_EPD_MAX_PARTIALS_BEFORE_FAST
#define FEATURE_EPD_MAX_PARTIALS_BEFORE_FAST 50
#endif

// Escalate to a FULL refresh after this many FAST refreshes.
#ifndef FEATURE_EPD_MAX_FASTS_BEFORE_FULL
#define FEATURE_EPD_MAX_FASTS_BEFORE_FULL 10
#endif

// Settle a long-lived screen with a FULL refresh when at least this many
// PARTIAL or FAST refreshes ran since the last FULL. A bare unlock and relock
// with an 8-digit PIN (PIN entry, one refresh per digit, confirm, unlocked
// screen) stays below it.
#ifndef FEATURE_EPD_SETTLE_AFTER_REFRESHES
#define FEATURE_EPD_SETTLE_AFTER_REFRESHES 12
#endif

// Enable the hardware FAST refresh waveform. 0 = FAST requests fall back to FULL.
#ifndef FEATURE_EPD_FAST_REFRESH
#define FEATURE_EPD_FAST_REFRESH 1
#endif

// Long-press key '5' triggers a manual FULL refresh (anti-ghosting).
#ifndef FEATURE_EPD_LONGPRESS_FULL_REFRESH
#define FEATURE_EPD_LONGPRESS_FULL_REFRESH 1
#endif

// ============================================================================
// Battery Policy (cdc_core/BatteryPolicy.h)
// ============================================================================
// Battery voltage from the BQ25895 ADC (BATV, 20 mV per step, TI SLUSC88C),
// sampled every 30 s while awake and at every light-sleep timer wakeup, only
// without USB power. Cell: PKCELL LP503562, LiPo 3.7 V nominal, 4.2 V full,
// 1200 mAh. The charger regulates the system to at least 3300 mV
// (BQ25895Power.cpp, BQ_SYS_MIN_MV) and gives no ADC result on battery below
// it; the firmware refuses flash and secure-element writes below 3400 mV
// (BQ_WRITE_MIN_BATTERY_MV).

// LOW: notice to connect USB, 150 mV before writes stop.
#ifndef FEATURE_BATTERY_LOW_MV
#define FEATURE_BATTERY_LOW_MV 3550
#endif

// CRITICAL: lock and deep sleep with key and alarm wakeup. Above the write
// limit, so locking still runs on a supply that carries a write.
#ifndef FEATURE_BATTERY_CRITICAL_MV
#define FEATURE_BATTERY_CRITICAL_MV 3450
#endif

// EMPTY: lock and deep sleep with key wakeup only; an alarm would draw the
// cell below its cut-off. Two ADC steps above the minimum system voltage, the
// lowest reading the ADC still gives on battery.
#ifndef FEATURE_BATTERY_EMPTY_MV
#define FEATURE_BATTERY_EMPTY_MV 3340
#endif

// A level is left once a sample reaches its threshold plus this margin: two
// ADC steps, so ADC noise and the voltage recovery after a load step do not
// toggle the level.
#ifndef FEATURE_BATTERY_HYSTERESIS_MV
#define FEATURE_BATTERY_HYSTERESIS_MV 40
#endif

// Consecutive samples below a threshold before its level is entered, so a
// short voltage dip under a radio burst does not act.
#ifndef FEATURE_BATTERY_CONFIRM_SAMPLES
#define FEATURE_BATTERY_CONFIRM_SAMPLES 3
#endif

// ============================================================================
// Secure Element (TROPIC01)
// ============================================================================
// Lowest TROPIC01 application (RISC-V) firmware that masks the Secure Clock
// frequency monitor across the sleep stand-by window (ts-tr01-app CHANGELOG
// 2.2.0); older firmware can raise a false alarm around sleep. Below this
// version the secure element is never put to sleep and the badge recommends a
// firmware update.
#define FEATURE_TR01_RISCV_FW_MIN_MAJOR 2
#define FEATURE_TR01_RISCV_FW_MIN_MINOR 2
#define FEATURE_TR01_RISCV_FW_MIN_PATCH 0

// Debug Mode: extra development diagnostics (CTAPHID packet logs, main-task
// stack watermark). It changes no lockout and no log gate: INFO and DEBUG lines
// reach a console only while its serial session is authenticated.
#ifndef DEBUG_MODE
#define DEBUG_MODE 1
#endif

// Agent debug interface (DBG command): screen, key injection, state queries.
// Default off; only the cdc_badge_agent environment enables it.
#ifndef FEATURE_AGENT_DEBUG
#define FEATURE_AGENT_DEBUG 0
#endif
#if FEATURE_AGENT_DEBUG && !DEBUG_MODE
#error "FEATURE_AGENT_DEBUG requires DEBUG_MODE"
#endif
#if FEATURE_AGENT_DEBUG && !FEATURE_SECURE_SERIAL
#error "FEATURE_AGENT_DEBUG requires FEATURE_SECURE_SERIAL (CONFIG_SECURE_SERIAL=y)"
#endif

// Build profile byte. A mismatch between the byte stored in NVS and the
// byte compiled into the running firmware triggers the full wipe (NVS, key store,
// FAT and core-dump partitions, TROPIC01 R-Memory + ECC slots) at boot, see
// cdc_core/FactoryReset.h. Only FEATURE_SECURE_SERIAL and DEBUG_MODE are part
// of the byte; the other flags and the pairing key change no wipe (ADR-0012).
// This
// is the beta-phase software guard; bypass-resistant enforcement against an
// active attacker requires Secure Boot v2 with anti-rollback and is on the
// 1.0 roadmap (see website/src/content/docs/security/caveats.md).
#define BUILD_PROFILE_BYTE \
    ((FEATURE_SECURE_SERIAL ? 0x02 : 0x00) | (DEBUG_MODE ? 0x01 : 0x00))
