/**
 * \file host_api_se.cpp
 * \brief TROPIC01 SecureElement host API with per-call slot capability checks.
 */

#include "cdc_hal/ISecureElement.h"
#include "plugin_manager/host_api.h"
#include "plugin_manager/Plugin.h"
#include "plugin_manager/PluginId.h"
#include "plugin_manager/PluginManager.h"
#include "cdc_core/TropicSlotMap.h"
#include "cdc_core/feedback_report.h"
#include "nvs.h"

#include <mbedtls/platform_util.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

extern "C" void* plg_get_active_plugin(void);
extern "C" void  plg_log_warn(const char* msg);

using cdc::hal::ISecureElement;
using cdc::hal::SeResult;
using cdc::hal::EccCurve;
using cdc::hal::getSecureElementInstance;

namespace {

// Plugin pool module id (matches MODULE_ID_PLUGIN_POOL in main/tropic_slot_map.h).
// The ECC and RMEM slot RANGES are fetched from the central TropicSlotMap
// (authority) via plugin_pool() below, never hardcoded here, so they cannot
// drift from the map.
//
// Every slot belongs to one plugin. An R-Mem record carries the rmem name in
// its header and starts its payload with the owner's plugin id (OWNER_FIELD_LEN
// bytes, NUL padded). An ECC slot is mapped in NVS namespace PLG_ECC_MAP_NS:
// key `s<slot>`, value `<owner id>/<ecc name>`. A plugin reaches only slots it
// owns; uninstalling the plugin erases them (plg_se_on_uninstall). Only an
// empty slot or an unmapped ECC slot is free: a read error never frees a slot.
constexpr uint8_t  PLG_POOL_MODULE_ID  = 7;
constexpr uint8_t  RMEM_NAME_FIELD_LEN = ISecureElement::RMEM_NAME_LEN;
constexpr size_t   OWNER_FIELD_LEN     = cdc::plugin_manager::PLUGIN_ID_MAX_LEN;
constexpr char     PLG_ECC_MAP_NS[]    = "pm_ecc_map";
constexpr char     ECC_OWNER_SEP       = '/';

// Plugin slot pool bounds, fetched from the central TropicSlotMap. An invalid
// or missing range yields an empty pool (start > end) so every caller fails
// safely (RMEM_FULL / NO_MEMORY) and never touches reserved slot 0.
struct PluginPool { uint16_t start; uint16_t end; };

PluginPool plugin_pool(cdc::core::TropicSlotMap::SlotType type) {
    cdc::core::TropicSlotMap::SlotRange r{};
    if (!cdc::core::TropicSlotMap::instance().getRangeByModuleId(PLG_POOL_MODULE_ID, type, &r)
        || !r.valid) {
        return { 1, 0 };  // empty: `slot <= end` is immediately false
    }
    return { r.start, r.end };
}

ISecureElement* se() { return getSecureElementInstance(); }

cdc::plugin_manager::Plugin* active() {
    return static_cast<cdc::plugin_manager::Plugin*>(plg_get_active_plugin());
}

// Reports a key operation of the calling plugin, named by the plugin, and
// returns its host result `rc`.
int report_key_op(feedback_op_t op, int rc) {
    auto* p = active();
    feedback_report_detail(FEEDBACK_SVC_PLUGIN, op, rc == HOST_OK ? FEEDBACK_OK : FEEDBACK_FAILED,
                           p ? cdc::plugin_manager::PluginManager::localizedName(p->manifest()).c_str() : nullptr);
    return rc;
}

bool declares(const std::vector<std::string>& names, const std::string& name) {
    for (const std::string& n : names) {
        if (n == name) return true;
    }
    return false;
}

// Id of the calling plugin if it declares rmem `name`, else nullptr.
const std::string* rmem_caller(const std::string& name) {
    auto* p = active();
    return (p && declares(p->manifest().capabilities.rmem, name)) ? &p->id() : nullptr;
}

// Id of the calling plugin if it declares ecc `name`, else nullptr.
const std::string* ecc_caller(const std::string& name) {
    auto* p = active();
    return (p && declares(p->manifest().capabilities.ecc, name)) ? &p->id() : nullptr;
}

// Payload bytes left for plugin data in one R-Mem slot.
uint16_t rmem_data_capacity(const ISecureElement& s) {
    const size_t overhead = sizeof(ISecureElement::RMemHeader) + OWNER_FIELD_LEN;
    const uint16_t slot = s.getRmemSlotSize();
    return slot > overhead ? static_cast<uint16_t>(slot - overhead) : 0;
}

// One plugin R-Mem record read from the chip. The payload buffer is wiped on
// destruction.
struct RmemRecord {
    ISecureElement::RMemHeader hdr{};
    uint8_t  payload[ISecureElement::RMEM_SLOT_SIZE_MAX] = {};
    uint16_t payload_len = 0;
    SeResult rc = SeResult::ERROR;

    RmemRecord(ISecureElement& s, uint16_t slot) {
        rc = s.rmemReadWithHeader(slot, &hdr, payload, sizeof(payload), &payload_len);
    }
    ~RmemRecord() { mbedtls_platform_zeroize(payload, sizeof(payload)); }

    bool ownedBy(const std::string& owner) const {
        if (rc != SeResult::OK || hdr.moduleId != PLG_POOL_MODULE_ID ||
            payload_len < OWNER_FIELD_LEN || owner.size() > OWNER_FIELD_LEN) {
            return false;
        }
        char field[OWNER_FIELD_LEN] = {};
        std::memcpy(field, owner.data(), owner.size());
        return std::memcmp(field, payload, OWNER_FIELD_LEN) == 0;
    }
    bool holds(const std::string& owner, const std::string& name) const {
        return ownedBy(owner) &&
               std::string(hdr.name, ::strnlen(hdr.name, RMEM_NAME_FIELD_LEN)) == name;
    }
    const uint8_t* data() const { return payload + OWNER_FIELD_LEN; }
    uint16_t dataLen() const { return static_cast<uint16_t>(payload_len - OWNER_FIELD_LEN); }
};

// Scan the plugin pool. `out_existing` is the slot holding `owner`'s `name`,
// or -1. `out_free` is the first empty slot, or -1.
void scan_plugin_pool(ISecureElement& s, const std::string& owner, const std::string& name,
                      int& out_existing, int& out_free) {
    out_existing = -1;
    out_free = -1;
    PluginPool pool = plugin_pool(cdc::core::TropicSlotMap::SlotType::RMEM);
    for (uint16_t slot = pool.start; slot <= pool.end; ++slot) {
        RmemRecord rec(s, slot);
        if (rec.rc == SeResult::SLOT_EMPTY) {
            if (out_free < 0) out_free = slot;
            continue;
        }
        if (rec.holds(owner, name)) {
            out_existing = slot;
            return;
        }
    }
}

std::string ecc_map_value(const std::string& owner, const std::string& name) {
    return owner + ECC_OWNER_SEP + name;
}

// Erase the ECC key in `slot`. False if the slot may still hold a key.
bool erase_ecc_key(ISecureElement& s, uint8_t slot) {
    return s.eccDelete(slot) == SeResult::OK || !s.eccSlotUsed(slot);
}

// Map `owner`'s ECC key `name` to a physical pool slot. Returns the slot, or
// -1 if the name is not mapped (and either assignment was not requested or no
// slot is free). When `assign` is set, claims an unmapped slot: wipes whatever
// key it still holds, then persists the mapping in NVS. A slot whose key cannot
// be wiped is not assigned.
int resolve_ecc_slot(const std::string& owner, const std::string& name, bool assign) {
    nvs_handle_t h;
    if (nvs_open(PLG_ECC_MAP_NS, assign ? NVS_READWRITE : NVS_READONLY, &h) != ESP_OK) {
        return -1;  // namespace absent (no mappings yet) or open failure
    }

    const std::string wanted = ecc_map_value(owner, name);
    int existing = -1, unmapped = -1;
    char key[16];
    char stored[cdc::plugin_manager::PLUGIN_ID_MAX_LEN + 1 + HOST_ECC_NAME_MAX + 1];
    PluginPool pool = plugin_pool(cdc::core::TropicSlotMap::SlotType::ECC);
    for (uint16_t slot = pool.start; slot <= pool.end; ++slot) {
        std::snprintf(key, sizeof(key), "s%u", slot);
        size_t sz = sizeof(stored);
        const esp_err_t err = nvs_get_str(h, key, stored, &sz);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            if (unmapped < 0) unmapped = slot;
            continue;
        }
        if (err == ESP_OK && wanted == stored) { existing = slot; break; }
    }

    int result = -1;
    if (existing >= 0) {
        result = existing;
    } else if (assign && unmapped >= 0) {
        std::snprintf(key, sizeof(key), "s%u", unmapped);
        auto* s = se();
        if (s && erase_ecc_key(*s, static_cast<uint8_t>(unmapped)) &&
            nvs_set_str(h, key, wanted.c_str()) == ESP_OK && nvs_commit(h) == ESP_OK) {
            result = unmapped;
        }
    }
    nvs_close(h);
    return result;
}

// Drop the mapping of `slot` so the slot returns to the pool.
void free_ecc_mapping(uint8_t slot) {
    nvs_handle_t h;
    if (nvs_open(PLG_ECC_MAP_NS, NVS_READWRITE, &h) != ESP_OK) return;
    char key[16];
    std::snprintf(key, sizeof(key), "s%u", slot);
    if (nvs_erase_key(h, key) == ESP_OK) (void)nvs_commit(h);
    nvs_close(h);
}

// Delete every ECC key and mapping owned by `owner`.
void erase_owned_ecc(ISecureElement* s, const std::string& owner) {
    nvs_handle_t h;
    if (nvs_open(PLG_ECC_MAP_NS, NVS_READONLY, &h) != ESP_OK) return;
    const std::string prefix = owner + ECC_OWNER_SEP;
    char key[16];
    char stored[cdc::plugin_manager::PLUGIN_ID_MAX_LEN + 1 + HOST_ECC_NAME_MAX + 1];
    uint8_t owned[ISecureElement::ECC_SLOT_COUNT];
    size_t n_owned = 0;
    PluginPool pool = plugin_pool(cdc::core::TropicSlotMap::SlotType::ECC);
    for (uint16_t slot = pool.start; slot <= pool.end && n_owned < sizeof(owned); ++slot) {
        std::snprintf(key, sizeof(key), "s%u", slot);
        size_t sz = sizeof(stored);
        if (nvs_get_str(h, key, stored, &sz) == ESP_OK &&
            std::strncmp(stored, prefix.c_str(), prefix.size()) == 0) {
            owned[n_owned++] = static_cast<uint8_t>(slot);
        }
    }
    nvs_close(h);
    for (size_t i = 0; i < n_owned; ++i) {
        if (s && !erase_ecc_key(*s, owned[i])) {
            plg_log_warn("plugin uninstall: ECC key not deleted, slot stays mapped");
            continue;
        }
        free_ecc_mapping(owned[i]);
    }
}

int se_rc(SeResult r) {
    switch (r) {
        case SeResult::OK:               return HOST_OK;
        case SeResult::INVALID_PARAM:    return HOST_ERR_INVALID_ARG;
        case SeResult::SLOT_EMPTY:       return HOST_ERR_NOT_FOUND;
        case SeResult::SESSION_REQUIRED: return HOST_ERR_BUSY;
        case SeResult::NOT_SUPPORTED:    return HOST_ERR_NOT_SUPPORTED;
        default:                         return HOST_ERR_GENERIC;
    }
}

EccCurve curve_for(uint8_t curve) {
    return curve == ECC_CURVE_ED25519 ? EccCurve::ED25519 : EccCurve::P256;
}

bool curve_known(uint8_t curve) {
    return curve == ECC_CURVE_P256 || curve == ECC_CURVE_ED25519;
}

// Public key bytes per curve: P-256 X||Y, Ed25519 A.
constexpr size_t P256_PUBKEY_BYTES = 64;
constexpr size_t ED25519_PUBKEY_BYTES = 32;

// Bytes of the TROPIC01 chip serial number (lt_chip_id_t::ser_num).
constexpr size_t CHIP_SERIAL_BYTES = 16;

}  // namespace

extern "C" {

int host_rmem_read_named(const char* name, uint8_t* buf, size_t* len)
{
    if (!name || !len) return HOST_ERR_INVALID_ARG;
    std::string name_s(name);
    const std::string* owner = rmem_caller(name_s);
    if (!owner) return HOST_ERR_NO_CAPABILITY;
    auto* s = se();
    if (!s) return HOST_ERR_NOT_FOUND;

    int existing = -1, free_slot = -1;
    scan_plugin_pool(*s, *owner, name_s, existing, free_slot);
    if (existing < 0) return HOST_ERR_NOT_FOUND;

    RmemRecord rec(*s, static_cast<uint16_t>(existing));
    if (!rec.holds(*owner, name_s)) return rec.rc == SeResult::OK ? HOST_ERR_NOT_FOUND : se_rc(rec.rc);
    if (rec.dataLen() > 0 && (!buf || *len < rec.dataLen())) return HOST_ERR_INVALID_ARG;
    if (rec.dataLen() > 0) std::memcpy(buf, rec.data(), rec.dataLen());
    *len = rec.dataLen();
    return HOST_OK;
}

int host_rmem_write_named(const char* name, const uint8_t* buf, size_t len)
{
    if (!name || (!buf && len > 0)) return HOST_ERR_INVALID_ARG;
    std::string name_s(name);
    if (name_s.empty() || name_s.size() > HOST_RMEM_NAME_MAX) return HOST_ERR_INVALID_ARG;
    const std::string* owner = rmem_caller(name_s);
    if (!owner || owner->size() > OWNER_FIELD_LEN) return HOST_ERR_NO_CAPABILITY;
    auto* s = se();
    if (!s) return HOST_ERR_NOT_FOUND;
    if (len > rmem_data_capacity(*s)) return HOST_ERR_INVALID_ARG;

    int existing = -1, free_slot = -1;
    scan_plugin_pool(*s, *owner, name_s, existing, free_slot);
    int target = (existing >= 0) ? existing : free_slot;
    if (target < 0) return report_key_op(FEEDBACK_OP_KEY_IMPORT, HOST_ERR_RMEM_FULL);

    uint8_t payload[ISecureElement::RMEM_SLOT_SIZE_MAX] = {};
    std::memcpy(payload, owner->data(), owner->size());
    if (len > 0) std::memcpy(payload + OWNER_FIELD_LEN, buf, len);
    const int rc = se_rc(s->rmemWriteWithHeader(static_cast<uint16_t>(target),
                                                PLG_POOL_MODULE_ID,
                                                name_s.c_str(),
                                                /*flags=*/0,
                                                payload,
                                                static_cast<uint16_t>(OWNER_FIELD_LEN + len)));
    mbedtls_platform_zeroize(payload, sizeof(payload));
    return report_key_op(FEEDBACK_OP_KEY_IMPORT, rc);
}

int host_rmem_erase_named(const char* name)
{
    if (!name) return HOST_ERR_INVALID_ARG;
    std::string name_s(name);
    const std::string* owner = rmem_caller(name_s);
    if (!owner) return HOST_ERR_NO_CAPABILITY;
    auto* s = se();
    if (!s) return HOST_ERR_NOT_FOUND;

    int existing = -1, free_slot = -1;
    scan_plugin_pool(*s, *owner, name_s, existing, free_slot);
    if (existing < 0) return HOST_ERR_NOT_FOUND;

    return report_key_op(FEEDBACK_OP_KEY_DELETE, se_rc(s->rmemErase(static_cast<uint16_t>(existing))));
}

bool host_rmem_name_used(const char* name)
{
    if (!name) return false;
    std::string name_s(name);
    const std::string* owner = rmem_caller(name_s);
    auto* s = se();
    if (!owner || !s) return false;
    int existing = -1, free_slot = -1;
    scan_plugin_pool(*s, *owner, name_s, existing, free_slot);
    return existing >= 0;
}

uint16_t host_rmem_slot_size(void)
{
    auto* s = se();
    return s ? rmem_data_capacity(*s) : 0;
}

int host_ecc_generate(const char* name, uint8_t curve)
{
    if (!name) return HOST_ERR_INVALID_ARG;
    std::string n(name);
    if (n.empty() || n.size() > HOST_ECC_NAME_MAX) return HOST_ERR_INVALID_ARG;
    const std::string* owner = ecc_caller(n);
    if (!owner) return HOST_ERR_NO_CAPABILITY;
    auto* s = se();
    if (!s) return HOST_ERR_NOT_FOUND;
    int slot = resolve_ecc_slot(*owner, n, /*assign=*/true);
    if (slot < 0) return report_key_op(FEEDBACK_OP_KEY_CREATE, HOST_ERR_NO_MEMORY);  // plugin ECC pool exhausted
    return report_key_op(FEEDBACK_OP_KEY_CREATE,
                         se_rc(s->eccGenerate(static_cast<uint8_t>(slot), curve_for(curve))));
}

int host_ecc_import(const char* name, const uint8_t* priv, uint8_t curve)
{
    if (!name || !priv || !curve_known(curve)) return HOST_ERR_INVALID_ARG;
    std::string n(name);
    if (n.empty() || n.size() > HOST_ECC_NAME_MAX) return HOST_ERR_INVALID_ARG;
    const std::string* owner = ecc_caller(n);
    if (!owner) return HOST_ERR_NO_CAPABILITY;
    auto* s = se();
    if (!s) return HOST_ERR_NOT_FOUND;
    int slot = resolve_ecc_slot(*owner, n, /*assign=*/true);
    if (slot < 0) return report_key_op(FEEDBACK_OP_KEY_IMPORT, HOST_ERR_NO_MEMORY);  // plugin ECC pool exhausted
    return report_key_op(FEEDBACK_OP_KEY_IMPORT,
                         se_rc(s->eccImport(static_cast<uint8_t>(slot), priv, curve_for(curve))));
}

int host_ecc_pubkey(const char* name, uint8_t* pub, uint8_t curve)
{
    if (!name || !pub || !curve_known(curve)) return HOST_ERR_INVALID_ARG;
    std::string n(name);
    const std::string* owner = ecc_caller(n);
    if (!owner) return HOST_ERR_NO_CAPABILITY;
    auto* s = se();
    if (!s) return HOST_ERR_NOT_FOUND;
    int slot = resolve_ecc_slot(*owner, n, /*assign=*/false);
    if (slot < 0) return HOST_ERR_NOT_FOUND;
    uint8_t key[P256_PUBKEY_BYTES] = {};
    EccCurve stored = EccCurve::P256;
    int rc = se_rc(s->eccGetPublicKey(static_cast<uint8_t>(slot), key, &stored));
    if (rc != HOST_OK) return rc;
    if (stored != curve_for(curve)) return HOST_ERR_INVALID_ARG;
    std::memcpy(pub, key, curve == ECC_CURVE_ED25519 ? ED25519_PUBKEY_BYTES : P256_PUBKEY_BYTES);
    return HOST_OK;
}

int host_ecc_delete(const char* name)
{
    if (!name) return HOST_ERR_INVALID_ARG;
    std::string n(name);
    const std::string* owner = ecc_caller(n);
    if (!owner) return HOST_ERR_NO_CAPABILITY;
    auto* s = se();
    if (!s) return HOST_ERR_NOT_FOUND;
    int slot = resolve_ecc_slot(*owner, n, /*assign=*/false);
    if (slot < 0) return HOST_ERR_NOT_FOUND;
    int rc = se_rc(s->eccDelete(static_cast<uint8_t>(slot)));
    // A slot that may still hold the key stays mapped to its owner.
    if (rc == HOST_OK || !s->eccSlotUsed(static_cast<uint8_t>(slot))) {
        free_ecc_mapping(static_cast<uint8_t>(slot));  // return the slot to the pool
    }
    return report_key_op(FEEDBACK_OP_KEY_DELETE, rc);
}

bool host_ecc_exists(const char* name)
{
    if (!name) return false;
    std::string n(name);
    const std::string* owner = ecc_caller(n);
    auto* s = se();
    if (!owner || !s) return false;
    int slot = resolve_ecc_slot(*owner, n, /*assign=*/false);
    return slot >= 0 && s->eccSlotUsed(static_cast<uint8_t>(slot));
}

int host_ecdsa_sign(const char* name, const uint8_t* msg, size_t len, uint8_t sig[64])
{
    if (!name || !msg || !sig) return HOST_ERR_INVALID_ARG;
    std::string n(name);
    const std::string* owner = ecc_caller(n);
    if (!owner) return HOST_ERR_NO_CAPABILITY;
    auto* s = se();
    if (!s) return HOST_ERR_NOT_FOUND;
    int slot = resolve_ecc_slot(*owner, n, /*assign=*/false);
    if (slot < 0) return report_key_op(FEEDBACK_OP_SIGN, HOST_ERR_NOT_FOUND);
    size_t sig_len = 64;
    return report_key_op(FEEDBACK_OP_SIGN,
                         se_rc(s->ecdsaSign(static_cast<uint8_t>(slot), msg, len, sig, &sig_len)));
}

int host_eddsa_sign(const char* name, const uint8_t* msg, size_t len, uint8_t sig[64])
{
    if (!name || !msg || !sig) return HOST_ERR_INVALID_ARG;
    std::string n(name);
    const std::string* owner = ecc_caller(n);
    if (!owner) return HOST_ERR_NO_CAPABILITY;
    auto* s = se();
    if (!s) return HOST_ERR_NOT_FOUND;
    int slot = resolve_ecc_slot(*owner, n, /*assign=*/false);
    if (slot < 0) return report_key_op(FEEDBACK_OP_SIGN, HOST_ERR_NOT_FOUND);
    return report_key_op(FEEDBACK_OP_SIGN, se_rc(s->eddsaSign(static_cast<uint8_t>(slot), msg, len, sig)));
}

/// Erase every R-Mem slot and ECC key owned by plugin `id` (plugin uninstall).
void plg_se_on_uninstall(const char* id)
{
    if (!id) return;
    const std::string owner(id);
    auto* s = se();
    if (s) {
        PluginPool pool = plugin_pool(cdc::core::TropicSlotMap::SlotType::RMEM);
        for (uint16_t slot = pool.start; slot <= pool.end; ++slot) {
            if (RmemRecord(*s, slot).ownedBy(owner) && s->rmemErase(slot) != SeResult::OK) {
                plg_log_warn("plugin uninstall: R-Mem slot not erased");
            }
        }
    }
    erase_owned_ecc(s, owner);
}

int host_se_chip_id(uint8_t* serial, size_t* len)
{
    if (!serial || !len) return HOST_ERR_INVALID_ARG;
    auto* s = se();
    if (!s) return HOST_ERR_NOT_FOUND;
    // getChipId takes a uint8_t capacity; clamp so a large *len cannot wrap to a
    // tiny size. It reports success/failure only, not the byte count written.
    uint8_t cap = *len > 0xff ? 0xff : static_cast<uint8_t>(*len);
    if (!s->getChipId(serial, cap)) return HOST_ERR_GENERIC;
    *len = std::min<size_t>(cap, CHIP_SERIAL_BYTES);
    return HOST_OK;
}

int host_se_fw_version(uint8_t* riscv, uint8_t* spect)
{
    if (!riscv || !spect) return HOST_ERR_INVALID_ARG;
    auto* s = se();
    if (!s) return HOST_ERR_NOT_FOUND;
    return s->getFwVersion(riscv, spect) ? HOST_OK : HOST_ERR_GENERIC;
}

}  // extern "C"
