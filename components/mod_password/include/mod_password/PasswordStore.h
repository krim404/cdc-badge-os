#pragma once

#include "cdc_core/IModule.h"
#include "cdc_core/SlotManager.h"
#include "cdc_hal/ISecureElement.h"
#include <cstdint>
#include <cstddef>

namespace cdc::mod_password {

constexpr uint8_t PASSWORD_TITLE_LEN = 24;
constexpr uint8_t PASSWORD_USERNAME_LEN = 64;
constexpr uint8_t PASSWORD_PASSWORD_LEN = 64;
constexpr uint8_t PASSWORD_URL_LEN = 96;

constexpr size_t PASSWORD_PAYLOAD_MAX =
    cdc::hal::ISecureElement::RMEM_SLOT_SIZE - sizeof(cdc::hal::ISecureElement::RMemHeader);
constexpr size_t PASSWORD_FIXED_PAYLOAD =
    PASSWORD_TITLE_LEN + PASSWORD_USERNAME_LEN + PASSWORD_PASSWORD_LEN + PASSWORD_URL_LEN + sizeof(uint8_t);
constexpr size_t PASSWORD_NOTES_LEN = PASSWORD_PAYLOAD_MAX - PASSWORD_FIXED_PAYLOAD;
static_assert(PASSWORD_NOTES_LEN > 0, "Password notes length must be positive");

struct PasswordEntry {
    char title[PASSWORD_TITLE_LEN + 1];
    char username[PASSWORD_USERNAME_LEN + 1];
    char password[PASSWORD_PASSWORD_LEN + 1];
    char url[PASSWORD_URL_LEN + 1];
    uint8_t totpSlot;
    char notes[PASSWORD_NOTES_LEN + 1];
};

class PasswordStore {
public:
    static constexpr uint8_t TITLE_LEN = PASSWORD_TITLE_LEN;
    static constexpr uint8_t USERNAME_LEN = PASSWORD_USERNAME_LEN;
    static constexpr uint8_t PASSWORD_LEN = PASSWORD_PASSWORD_LEN;
    static constexpr uint8_t URL_LEN = PASSWORD_URL_LEN;
    static constexpr uint8_t TOTP_SLOT_NONE = 0xFF;

    static constexpr size_t PAYLOAD_MAX = PASSWORD_PAYLOAD_MAX;
    static constexpr size_t FIXED_PAYLOAD = PASSWORD_FIXED_PAYLOAD;
    static constexpr size_t NOTES_LEN = PASSWORD_NOTES_LEN;

    struct EntryIndex {
        char title[TITLE_LEN + 1];
        uint16_t slot;
    };

    static PasswordStore& instance();

    bool readEntry(uint16_t slot, PasswordEntry* out) const;
    /// \brief Stores a new entry in the first free slot; reports
    ///        FEEDBACK_SVC_PASSWORD / FEEDBACK_OP_KEY_CREATE.
    bool addEntry(const PasswordEntry& entry);
    /// \brief Stores a new entry in logical `slot`; reports
    ///        FEEDBACK_SVC_PASSWORD / FEEDBACK_OP_KEY_CREATE.
    bool addEntryAt(uint16_t slot, const PasswordEntry& entry);
    /// \brief Replaces the entry in logical `slot`; reports
    ///        FEEDBACK_SVC_PASSWORD / FEEDBACK_OP_SETTINGS.
    bool updateEntry(uint16_t slot, const PasswordEntry& entry);
    /// \brief Deletes the entry in logical `slot`; reports
    ///        FEEDBACK_SVC_PASSWORD / FEEDBACK_OP_KEY_DELETE.
    bool deleteEntry(uint16_t slot);
    /// \brief Stores an entry from a backup, replacing the entry of the same
    ///        title; reports nothing (the backup import reports).
    bool restoreEntry(const PasswordEntry& entry);

    bool listEntriesSorted(EntryIndex* entries, uint16_t maxEntries, uint16_t* countOut) const;
    bool findFreeLogicalSlot(uint16_t* logicalSlotOut) const;
    bool findByTitle(const char* title, uint16_t* logicalSlotOut) const;

    void setSlotRange(const cdc::core::IModule::SlotRange& range);
    uint16_t capacity() const { return slots_.capacity(); }
    bool toPhysicalSlot(uint16_t logicalIndex, uint16_t* slotOut) const {
        return slots_.toPhysicalSlot(logicalIndex, slotOut);
    }
    bool toLogicalSlot(uint16_t slot, uint16_t* logicalIndexOut) const {
        return slots_.toLogicalSlot(slot, logicalIndexOut);
    }
    bool hasSlotRange() const { return slots_.hasSlotRange(); }
    uint8_t moduleId() const { return slots_.moduleId(); }
    uint16_t rmemStart() const { return slots_.rmemStart(); }
    uint16_t rmemEnd() const { return slots_.rmemEnd(); }

private:
    PasswordStore() = default;

    /** \brief addEntry() without the feedback report. */
    bool insertEntry(const PasswordEntry& entry);
    /** \brief updateEntry() without the feedback report. */
    bool writeEntry(uint16_t slot, const PasswordEntry& entry);
    /** \brief deleteEntry() without the feedback report. */
    bool eraseEntry(uint16_t slot);

    static int compareTitles(const char* a, const char* b);
    bool readTitle(uint16_t slot, char (&title)[TITLE_LEN + 1]) const;

    cdc::core::SlotManager slots_;
};

} // namespace cdc::mod_password
