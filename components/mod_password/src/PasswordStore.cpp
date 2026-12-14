#include "mod_password/PasswordStore.h"
#include "ZeroizeOnExit.h"
#include "cdc_core/TropicStorage.h"
#include "cdc_core/feedback_report.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_log.h"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <memory>

static const char* TAG = "PASSWORD";

namespace cdc::mod_password {

#pragma pack(push, 1)
struct PasswordPayload {
    char title[PasswordStore::TITLE_LEN];
    char username[PasswordStore::USERNAME_LEN];
    char password[PasswordStore::PASSWORD_LEN];
    char url[PasswordStore::URL_LEN];
    uint8_t totpSlot;
    char notes[PasswordStore::NOTES_LEN];
};
#pragma pack(pop)

static_assert(sizeof(PasswordPayload) == PasswordStore::PAYLOAD_MAX, "Password payload size mismatch");

/**
 * \brief Copies a C string into a fixed record field and pads it with zero
 *        bytes; a text that fills the field has no terminator.
 * \param dst Record field.
 * \param src Null-terminated text.
 * \return `false` when the text is longer than the field.
 */
template <size_t N>
static bool storeField(char (&dst)[N], const char* src) {
    const size_t len = strnlen(src, N + 1);
    if (len > N) return false;
    memset(dst, 0, N);
    memcpy(dst, src, len);
    return true;
}

/**
 * \brief Copies a record field that may lack a terminator into a terminated buffer.
 * \param dst Destination, at least one byte longer than the field.
 * \param src Record field.
 */
template <size_t M, size_t N>
static void loadField(char (&dst)[M], const char (&src)[N]) {
    static_assert(M > N, "destination must hold the field and a terminator");
    const size_t len = strnlen(src, N);
    memcpy(dst, src, len);
    dst[len] = '\0';
}

/**
 * \brief Builds the record payload and header name of an entry.
 * \param entry Entry data.
 * \param payload Output payload.
 * \param headerName Output header name: the title as far as it fits, or
 *        "Password" for an entry without title.
 * \return `false` when a field of \p entry is longer than its record field.
 */
static bool buildRecord(const PasswordEntry& entry, PasswordPayload* payload,
                        char (&headerName)[cdc::hal::ISecureElement::RMEM_NAME_LEN]) {
    if (!storeField(payload->title, entry.title) ||
        !storeField(payload->username, entry.username) ||
        !storeField(payload->password, entry.password) ||
        !storeField(payload->url, entry.url) ||
        !storeField(payload->notes, entry.notes)) {
        return false;
    }
    payload->totpSlot = entry.totpSlot;
    const char* name = entry.title[0] ? entry.title : "Password";
    const size_t nameLen = strnlen(name, sizeof(headerName) - 1);
    memcpy(headerName, name, nameLen);
    headerName[nameLen] = '\0';
    return true;
}

/**
 * \brief Reports whether a cached header name may be a cut title.
 * \param name Cached header name.
 * \return `true` when the name fills the header field, which holds the
 *         first RMEM_NAME_LEN - 1 bytes of a longer title.
 */
static bool nameMayBeCut(const char* name) {
    return strnlen(name, cdc::hal::ISecureElement::RMEM_NAME_LEN) >=
           cdc::hal::ISecureElement::RMEM_NAME_LEN - 1;
}

/**
 * \brief Returns singleton password store instance.
 * \return Store singleton reference.
 */
PasswordStore& PasswordStore::instance() {
    static PasswordStore inst;
    return inst;
}

/**
 * \brief Configures logical-to-physical slot mapping for password entries.
 * \param range Slot range descriptor (RMEM fields are consumed).
 */
void PasswordStore::setSlotRange(const cdc::core::IModule::SlotRange& range) {
    slots_.setSlotRange(range);
}

/**
 * \brief Reads one password entry from secure-element storage.
 * \param slot Logical slot index.
 * \param out Output entry.
 * \return `true` on success.
 */
bool PasswordStore::readEntry(uint16_t slot, PasswordEntry* out) const {
    if (!out) return false;
    if (!slots_.hasSlotRange()) return false;
    uint16_t physSlot = 0;
    if (!toPhysicalSlot(slot, &physSlot)) return false;

    auto* se = cdc::hal::getSecureElementInstance();
    if (!se) return false;

    cdc::hal::ISecureElement::RMemHeader header = {};
    PasswordPayload payload = {};
    ZeroizeOnExit<PasswordPayload> wipePayload(payload);
    uint16_t payloadLen = 0;

    auto res = se->rmemReadWithHeader(physSlot, &header,
                                      reinterpret_cast<uint8_t*>(&payload),
                                      sizeof(payload), &payloadLen);
    if (res != cdc::hal::SeResult::OK) {
        return false;
    }

    if (header.moduleId != slots_.moduleId()) {
        return false;
    }

    memset(out, 0, sizeof(*out));
    if (payload.title[0]) {
        loadField(out->title, payload.title);
    } else {
        loadField(out->title, header.name);
    }
    loadField(out->username, payload.username);
    loadField(out->password, payload.password);
    loadField(out->url, payload.url);
    out->totpSlot = payload.totpSlot;
    loadField(out->notes, payload.notes);

    return true;
}

/**
 * \brief Adds a new password entry into first free slot.
 * \param entry Entry data.
 * \return `true` on successful write.
 */
bool PasswordStore::insertEntry(const PasswordEntry& entry) {
    if (!slots_.hasSlotRange()) return false;

    PasswordPayload payload = {};
    ZeroizeOnExit<PasswordPayload> wipePayload(payload);
    char headerName[cdc::hal::ISecureElement::RMEM_NAME_LEN] = {};
    if (!buildRecord(entry, &payload, headerName)) return false;

    uint16_t slot = 0;
    return cdc::core::TropicStorage::instance().addRecord(
        slots_.moduleId(), slots_.rmemStart(), slots_.rmemEnd(), headerName, 0,
        reinterpret_cast<const uint8_t*>(&payload), sizeof(payload), &slot);
}

/**
 * \brief Updates existing password entry.
 * \param slot Logical slot index.
 * \param entry New entry data.
 * \return `true` on successful write.
 */
bool PasswordStore::writeEntry(uint16_t slot, const PasswordEntry& entry) {
    if (!slots_.hasSlotRange()) return false;
    uint16_t physSlot = 0;
    if (!toPhysicalSlot(slot, &physSlot)) return false;

    PasswordPayload payload = {};
    ZeroizeOnExit<PasswordPayload> wipePayload(payload);
    char headerName[cdc::hal::ISecureElement::RMEM_NAME_LEN] = {};
    if (!buildRecord(entry, &payload, headerName)) return false;

    auto* se = cdc::hal::getSecureElementInstance();
    if (!se) return false;

    auto res = se->rmemWriteWithHeader(
        physSlot,
        slots_.moduleId(),
        headerName,
        0,
        reinterpret_cast<const uint8_t*>(&payload),
        sizeof(payload)
    );

    if (res != cdc::hal::SeResult::OK) {
        LOG_E(TAG, "Failed to write slot %u", slot);
        return false;
    }

    return cdc::core::TropicStorage::instance().writeSlot(slots_.moduleId(), physSlot, headerName, 0);
}

/**
 * \brief Deletes entry at logical slot index.
 * \param slot Logical slot index.
 * \return `true` on successful erase.
 */
bool PasswordStore::eraseEntry(uint16_t slot) {
    if (!slots_.hasSlotRange()) return false;
    uint16_t physSlot = 0;
    if (!toPhysicalSlot(slot, &physSlot)) return false;

    auto* se = cdc::hal::getSecureElementInstance();
    if (!se) return false;

    auto res = se->rmemErase(physSlot);
    if (res != cdc::hal::SeResult::OK) {
        return false;
    }

    return cdc::core::TropicStorage::instance().eraseSlot(slots_.moduleId(), physSlot);
}

/**
 * \brief Reports a vault change as FEEDBACK_SVC_PASSWORD.
 * \param op Reported operation.
 * \param ok Whether the change is stored.
 * \return `ok`.
 */
static bool reportChange(feedback_op_t op, bool ok) {
    feedback_report(FEEDBACK_SVC_PASSWORD, op, ok ? FEEDBACK_OK : FEEDBACK_FAILED);
    return ok;
}

bool PasswordStore::addEntry(const PasswordEntry& entry) {
    return reportChange(FEEDBACK_OP_KEY_CREATE, insertEntry(entry));
}

bool PasswordStore::addEntryAt(uint16_t slot, const PasswordEntry& entry) {
    return reportChange(FEEDBACK_OP_KEY_CREATE, writeEntry(slot, entry));
}

bool PasswordStore::updateEntry(uint16_t slot, const PasswordEntry& entry) {
    return reportChange(FEEDBACK_OP_SETTINGS, writeEntry(slot, entry));
}

bool PasswordStore::deleteEntry(uint16_t slot) {
    return reportChange(FEEDBACK_OP_KEY_DELETE, eraseEntry(slot));
}

bool PasswordStore::restoreEntry(const PasswordEntry& entry) {
    uint16_t existingSlot = 0;
    return findByTitle(entry.title, &existingSlot) ? writeEntry(existingSlot, entry)
                                                   : insertEntry(entry);
}

/**
 * \brief Case-insensitive title comparison helper.
 * \param a First title.
 * \param b Second title.
 * \return Negative, zero, or positive compare result.
 */
int PasswordStore::compareTitles(const char* a, const char* b) {
    if (!a) return b ? -1 : 0;
    if (!b) return 1;
    while (*a || *b) {
        int ca = *a ? std::tolower(static_cast<unsigned char>(*a)) : 0;
        int cb = *b ? std::tolower(static_cast<unsigned char>(*b)) : 0;
        if (ca != cb) return ca - cb;
        if (*a) ++a;
        if (*b) ++b;
    }
    return 0;
}

/**
 * \brief Reads the full title of an entry from the chip.
 * \param slot Logical slot index.
 * \param title Output title.
 * \return `true` on success.
 */
bool PasswordStore::readTitle(uint16_t slot, char (&title)[TITLE_LEN + 1]) const {
    PasswordEntry entry = {};
    ZeroizeOnExit<PasswordEntry> wipeEntry(entry);
    if (!readEntry(slot, &entry)) return false;
    memcpy(title, entry.title, sizeof(title));
    return true;
}

/**
 * \brief Lists entries sorted alphabetically by title.
 *
 * Titles come from the slot cache; a title the record header holds only in
 * part is read in full from the chip.
 *
 * \param entries Output entry index array.
 * \param maxEntries Maximum writable entries.
 * \param countOut Output number of entries.
 * \return `true` on successful listing.
 */
bool PasswordStore::listEntriesSorted(EntryIndex* entries, uint16_t maxEntries, uint16_t* countOut) const {
    if (!entries || !countOut) return false;
    if (!slots_.hasSlotRange()) return false;

    struct Ctx {
        EntryIndex* entries;
        uint16_t* count;
        uint16_t max;
    } ctx = { entries, countOut, maxEntries };

    *countOut = 0;
    auto cb = [](uint16_t slot, const cdc::core::TropicStorage::CacheEntry& entry, void* user) {
        auto* ctx = static_cast<Ctx*>(user);
        if (!ctx || !ctx->entries || !ctx->count) return;
        if (*ctx->count >= ctx->max) return;

        uint16_t logical = 0;
        if (!PasswordStore::instance().toLogicalSlot(slot, &logical)) return;

        uint16_t idx = *ctx->count;
        loadField(ctx->entries[idx].title, entry.name);
        ctx->entries[idx].slot = logical;
        (*ctx->count)++;
    };

    cdc::core::TropicStorage::instance().forEachSlot(
        slots_.moduleId(), slots_.rmemStart(), slots_.rmemEnd(), cb, &ctx);

    for (uint16_t i = 0; i < *countOut; i++) {
        if (nameMayBeCut(entries[i].title)) {
            readTitle(entries[i].slot, entries[i].title);
        }
    }

    std::sort(entries, entries + *countOut, [](const EntryIndex& a, const EntryIndex& b) {
        return PasswordStore::compareTitles(a.title, b.title) < 0;
    });

    return true;
}

/**
 * \brief Finds the logical slot of the entry whose full title equals \p title.
 *
 * The title is the entry's identity, compared byte for byte. The slot cache
 * holds the first RMEM_NAME_LEN - 1 bytes of each title; a candidate whose
 * cached name may be cut is confirmed against the title read from the chip.
 *
 * \param title Title to look up.
 * \param logicalSlotOut Output logical slot index of the first match.
 * \return `true` if a matching entry exists.
 */
bool PasswordStore::findByTitle(const char* title, uint16_t* logicalSlotOut) const {
    if (!title || !logicalSlotOut) return false;
    if (!slots_.hasSlotRange()) return false;

    struct Ctx {
        const PasswordStore* store;
        const char* target;
        uint16_t slot;
        bool found;
    } ctx = { this, title, 0, false };

    auto cb = [](uint16_t slot, const cdc::core::TropicStorage::CacheEntry& entry, void* user) {
        auto* c = static_cast<Ctx*>(user);
        if (c->found) return;
        char name[TITLE_LEN + 1];
        loadField(name, entry.name);
        const bool cut = nameMayBeCut(name);
        const bool candidate = cut ? strncmp(name, c->target, strlen(name)) == 0
                                   : strcmp(name, c->target) == 0;
        if (!candidate) return;

        uint16_t logical = 0;
        if (!c->store->toLogicalSlot(slot, &logical)) return;
        if (cut) {
            char full[TITLE_LEN + 1];
            if (!c->store->readTitle(logical, full) || strcmp(full, c->target) != 0) return;
        }
        c->slot = logical;
        c->found = true;
    };

    cdc::core::TropicStorage::instance().forEachSlot(
        slots_.moduleId(), slots_.rmemStart(), slots_.rmemEnd(), cb, &ctx);

    if (!ctx.found) return false;
    *logicalSlotOut = ctx.slot;
    return true;
}

/**
 * \brief Finds first free logical slot in this module's range.
 * \param logicalSlotOut Output logical slot index.
 * \return `true` if a free slot was found.
 */
bool PasswordStore::findFreeLogicalSlot(uint16_t* logicalSlotOut) const {
    if (!logicalSlotOut) return false;
    uint16_t physSlot = 0;
    if (!slots_.findFreeSlot(&physSlot)) return false;
    return toLogicalSlot(physSlot, logicalSlotOut);
}

} // namespace cdc::mod_password
