/*
 * The own PIV PIN and PUK, an alternative to the badge PIN that the user turns
 * on in the badge menu.
 *
 * One record in the main NVS (namespace mod_piv_pin). Without it PIV uses the
 * badge PIN. PIN and PUK behave as on a YubiKey: factory values 123456 and
 * 12345678, own attempt counters, no recovery timer; the PUK sets a new PIN.
 * Neither touches the badge PIN or its counters.
 *
 * As for the PINs in PinManager, a verifier is an HMAC with the device secret
 * of the secure element, and every attempt is stored before the comparison. A
 * record that cannot be read leaves PIN and PUK blocked until PIV RESET or a
 * new choice in the menu.
 */

#pragma once
#include "piv_defs.h"

namespace cdc::mod_piv {

class OwnPin {
public:
    /** \brief Reads the record; before any other call. */
    void load();

    /** \brief True when PIV has its own PIN, also while the record is unreadable. */
    bool active() const { return mode_ != Mode::OFF; }

    /** \brief Stores factory PIN and PUK; turns the own PIN on. */
    bool factory(uint8_t pinRetries, uint8_t pukRetries);

    /** \brief Erases the record: PIV uses the badge PIN. */
    bool turnOff();

    /** \brief State of PIV_KEY_PIN or PIV_KEY_PUK. */
    void info(uint8_t ref, piv_pin_info_t* out) const;

    /** \brief Compares a field; false for a wrong value, a blocked one or a storage error. */
    bool verify(uint8_t ref, const uint8_t field[PIV_PIN_FIELD_LEN]);

    /** \brief Stores a new value with all attempts. */
    bool set(uint8_t ref, const uint8_t field[PIV_PIN_FIELD_LEN]);

    /** \brief Changes with every wrong PIN, every new PIN and every change of the mode. */
    uint32_t epoch() const { return epoch_; }

private:
    enum class Mode : uint8_t { OFF, ON, DAMAGED };

    static constexpr size_t SALT_LEN = 8;
    static constexpr size_t VERIFIER_LEN = 32;

    // Stored as they are: byte arrays without padding.
    struct Entry {
        uint8_t total;
        uint8_t remaining;
        uint8_t isDefault;
        uint8_t salt[SALT_LEN];
        uint8_t verifier[VERIFIER_LEN];
    };
    struct Record {
        uint8_t version;
        Entry pin;
        Entry puk;
    };

    static bool seal(Entry* entry, uint8_t ref, const uint8_t field[PIV_PIN_FIELD_LEN], uint8_t total);
    bool store(const Record& record);

    Mode mode_ = Mode::OFF;
    Record record_ = {};
    uint32_t epoch_ = 0;
};

} // namespace cdc::mod_piv
