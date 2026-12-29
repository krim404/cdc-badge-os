#pragma once

#include <cstdint>

// Compile-time TROPIC01 slot map (edit before build)
//
// You have 32 ECC slots and 512 R-Memory slots.
// Slot 0 (ECC and RMEM) is reserved: ECC slot 0 holds the attestation key
// (AttestationKeyService), R-Memory slot 0 the PIN device secret (PinManager).
// R-Memory slot RMEM_SLOT_JOURNAL is reserved for the record write journal.
//
// Syntax is always:
//   ECC_SLOT_<MODULENAME>_START / ECC_SLOT_<MODULENAME>_END
//   RMEM_SLOT_<MODULENAME>_START / RMEM_SLOT_<MODULENAME>_END
//
// Names of owners that are modules match their runtime names
// (IModule::getName()); mod_ca, mod_gpg_rsa and mod_plugins name slot owners
// that are not modules.

namespace cdc::tropic_map {

static constexpr uint8_t ECC_SLOT_MIN = 0;
static constexpr uint8_t ECC_SLOT_MAX = 31;
static constexpr uint8_t ECC_SLOT_RESERVED = 0;

static constexpr uint16_t RMEM_SLOT_MIN = 0;
static constexpr uint16_t RMEM_SLOT_MAX = 511;
static constexpr uint16_t RMEM_SLOT_RESERVED = 0;
static constexpr uint16_t RMEM_SLOT_MIN_ALLOC = 1;
// Write journal of ISecureElement::rmemWriteWithHeader. Holds a copy of the
// record being written until its own slot is complete. No module range may
// include it.
static constexpr uint16_t RMEM_SLOT_JOURNAL = 500;

// Module IDs (must be unique, 0-254). 255 is reserved for UNKNOWN.
// MODULE_ID values are permanent on-device identifiers; never reassign them.
// Add new modules with new IDs only, never reuse a freed slot/ID.
#define MODULE_ID_MOD_SYSTEM 0
#define MODULE_ID_MOD_GPG 2
#define MODULE_ID_MOD_CA 3
#define MODULE_ID_MOD_FIDO2 4
#define MODULE_ID_MOD_2FA 5
#define MODULE_ID_MOD_PASSWORD 6
#define MODULE_ID_PLUGIN_POOL 7
#define MODULE_ID_MOD_GPG_RSA 8
#define MODULE_ID_MOD_PIV 9
#define MODULE_ID_UNKNOWN 255

// ECC slot ranges
// mod_gpg: ECC 1 and 2 = the two banks of the SIG key, 3 and 4 = the two
// banks of the AUT key.
#define ECC_SLOT_MOD_GPG_START 1
#define ECC_SLOT_MOD_GPG_END 4
#define ECC_SLOT_MOD_CA_START 5
#define ECC_SLOT_MOD_CA_END 5
// mod_piv: ECC 6 = PIV key 9A, 7 = 9C, 8 = 9E (9D is a software key in
// R-Mem, TROPIC01 has no ECDH).
#define ECC_SLOT_MOD_PIV_START 6
#define ECC_SLOT_MOD_PIV_END 8
#define ECC_SLOT_MOD_FIDO2_START 9
#define ECC_SLOT_MOD_FIDO2_END 30
// Plugin ECC pool (single reserved slot, the last physical ECC slot).
#define ECC_SLOT_MOD_PLUGINS_START 31
#define ECC_SLOT_MOD_PLUGINS_END 31

// RMEM slot ranges (must be >= RMEM_SLOT_MIN_ALLOC)
// mod_gpg owns 1-3 (slots 1 and 2 = the two banks of the DEC key record,
// slot 3 = AES key of DO D5).
// mod_gpg_rsa owns 131-142: two banks per key role (SIG, DEC, AUT) of two
// slots each, an RSA-3072 or RSA-4096 blob spans both slots of its bank.
#define RMEM_SLOT_MOD_GPG_START 1
#define RMEM_SLOT_MOD_GPG_END 3
#define RMEM_SLOT_MOD_CA_START 4
#define RMEM_SLOT_MOD_CA_END 4
// Number of PIV retired keys (key references 82, 83, ...; NIST SP 800-73-4
// defines 20) with an R-Memory slot of mod_piv for a software P-256 key. All
// 20 retired slots of the card also take keys in the partition `keystore`.
// The FIDO2 R-Memory range starts behind the PIV range.
#define PIV_RETIRED_KEY_COUNT 2
static_assert(PIV_RETIRED_KEY_COUNT >= 1 && PIV_RETIRED_KEY_COUNT <= 20,
              "PIV defines 1 to 20 retired key slots");
// mod_piv: R-Mem 5 = piv_state (mgmt key, identifiers, key policies),
// 6 = 9D software key, 7 onward = PIV_RETIRED_KEY_COUNT software keys 82, 83, ...
#define RMEM_SLOT_MOD_PIV_START 5
#define RMEM_SLOT_MOD_PIV_END (RMEM_SLOT_MOD_PIV_START + 1 + PIV_RETIRED_KEY_COUNT)
#define RMEM_SLOT_MOD_FIDO2_START (RMEM_SLOT_MOD_PIV_END + 1)
#define RMEM_SLOT_MOD_FIDO2_END 30
static_assert(RMEM_SLOT_MOD_FIDO2_END - RMEM_SLOT_MOD_FIDO2_START >=
                  ECC_SLOT_MOD_FIDO2_END - ECC_SLOT_MOD_FIDO2_START,
              "FIDO2 needs one R-Memory slot per ECC slot");
#define RMEM_SLOT_MOD_2FA_START 31
#define RMEM_SLOT_MOD_2FA_END 130
#define RMEM_SLOT_MOD_GPG_RSA_START 131
#define RMEM_SLOT_MOD_GPG_RSA_END 142
#define RMEM_SLOT_MOD_PASSWORD_START 143
#define RMEM_SLOT_MOD_PASSWORD_END 499
// Plugin pool. The named sub-slots inside this range are assigned dynamically
// at runtime, but the range itself is part of the central map so it is bounds-
// and overlap-validated and consumers fetch it via the TropicSlotMap API.
#define RMEM_SLOT_MOD_PLUGINS_START 501
#define RMEM_SLOT_MOD_PLUGINS_END 511

// Slot map entries (do not include reserved slots)
#define TROPIC_ECC_SLOT_MAP(X) \
    X("mod_gpg", MODULE_ID_MOD_GPG, ECC_SLOT_MOD_GPG_START, ECC_SLOT_MOD_GPG_END) \
    X("mod_ca", MODULE_ID_MOD_CA, ECC_SLOT_MOD_CA_START, ECC_SLOT_MOD_CA_END) \
    X("mod_piv", MODULE_ID_MOD_PIV, ECC_SLOT_MOD_PIV_START, ECC_SLOT_MOD_PIV_END) \
    X("mod_fido2", MODULE_ID_MOD_FIDO2, ECC_SLOT_MOD_FIDO2_START, ECC_SLOT_MOD_FIDO2_END) \
    X("mod_plugins", MODULE_ID_PLUGIN_POOL, ECC_SLOT_MOD_PLUGINS_START, ECC_SLOT_MOD_PLUGINS_END)

#define TROPIC_RMEM_SLOT_MAP(X) \
    X("mod_gpg", MODULE_ID_MOD_GPG, RMEM_SLOT_MOD_GPG_START, RMEM_SLOT_MOD_GPG_END) \
    X("mod_ca", MODULE_ID_MOD_CA, RMEM_SLOT_MOD_CA_START, RMEM_SLOT_MOD_CA_END) \
    X("mod_piv", MODULE_ID_MOD_PIV, RMEM_SLOT_MOD_PIV_START, RMEM_SLOT_MOD_PIV_END) \
    X("mod_fido2", MODULE_ID_MOD_FIDO2, RMEM_SLOT_MOD_FIDO2_START, RMEM_SLOT_MOD_FIDO2_END) \
    X("mod_2fa", MODULE_ID_MOD_2FA, RMEM_SLOT_MOD_2FA_START, RMEM_SLOT_MOD_2FA_END) \
    X("mod_gpg_rsa", MODULE_ID_MOD_GPG_RSA, RMEM_SLOT_MOD_GPG_RSA_START, RMEM_SLOT_MOD_GPG_RSA_END) \
    X("mod_password", MODULE_ID_MOD_PASSWORD, RMEM_SLOT_MOD_PASSWORD_START, RMEM_SLOT_MOD_PASSWORD_END) \
    X("mod_plugins", MODULE_ID_PLUGIN_POOL, RMEM_SLOT_MOD_PLUGINS_START, RMEM_SLOT_MOD_PLUGINS_END)

} // namespace cdc::tropic_map
