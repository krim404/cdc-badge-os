#pragma once

#include "cdc_core/IKeyboardProvider.h"
#include "cdc_keyboard/KeyboardLayout.h"

#include <atomic>
#include <cstdint>
#include <cstddef>

namespace cdc::keyboard {

/**
 * \brief Unicode input method for non-ASCII characters.
 *
 * Selects how the engine emits non-ASCII characters the host layout has no
 * key for.
 */
enum class UnicodeMethod : uint8_t {
    ASCII_ONLY = 0,  // Fallback: ae, oe, ue (works everywhere)
    WINDOWS,         // Alt + Numpad codes
    LINUX,           // Ctrl+Shift+U + hex + Space
    MACOS,           // Option + key sequences (limited)
};

/// The shell names of the Unicode methods in enum order, for usage texts.
inline constexpr const char UNICODE_METHOD_CHOICES[] = "ASCII|WINDOWS|LINUX|MACOS";

/**
 * \brief Shell name of a Unicode method.
 * \param method Method.
 * \return "ASCII", "WINDOWS", "LINUX" or "MACOS"; "?" for a value outside the enum.
 */
const char* unicodeMethodName(UnicodeMethod method);

/**
 * \brief Unicode method of a shell name, case-insensitive.
 * \param name One of the names unicodeMethodName() returns.
 * \param out Output: the method, written only on success.
 * \return `false` for nullptr or an unknown name.
 */
bool unicodeMethodByName(const char* name, UnicodeMethod& out);

/**
 * \brief Transport sink for finished HID keyboard reports.
 *
 * The engine produces an ordered sequence of 8-byte boot-keyboard reports and
 * pushes each one through this sink. The transport (BLE GATT notification, USB
 * HID interrupt IN, etc.) implements delivery; the engine stays transport-agnostic.
 */
class IKeyReportSink {
public:
    IKeyReportSink() = default;
    virtual ~IKeyReportSink() = default;

    IKeyReportSink(const IKeyReportSink&) = delete;
    IKeyReportSink& operator=(const IKeyReportSink&) = delete;

    /**
     * \brief Deliver a single multi-key HID report.
     * \param modifier Modifier bitmask (Modifier flags).
     * \param keycodes Array of up to 6 keycodes; unused slots must be 0.
     * \param numKeys Number of valid entries in keycodes (0..6).
     * \return true if the report was delivered.
     */
    virtual bool sendKeyReport(uint8_t modifier, const uint8_t* keycodes,
                               uint8_t numKeys) = 0;

    /**
     * \brief Reports whether the transport is connected and able to type.
     * \return true if reports can currently be delivered.
     */
    virtual bool isConnected() const = 0;
};

/**
 * \brief Transport-agnostic keyboard typing engine.
 *
 * Turns a UTF-8 string into an ordered sequence of HID keyboard reports
 * (key press + release, with inter-key delays) and pushes them through an
 * IKeyReportSink. Types every character with its key under the active host
 * keyboard map (hostKeyMap()) and the rest with the selected Unicode method.
 * It holds no transport, BLE or USB state.
 */
class KeyboardEngine {
public:
    /**
     * \brief Constructs an engine bound to a report sink.
     * \param sink Transport sink that delivers the generated reports.
     */
    explicit KeyboardEngine(IKeyReportSink& sink) : sink_(sink) {}

    /**
     * \brief Selects the Unicode input method for non-ASCII characters.
     * \param method Method to use on subsequent typeString() calls.
     */
    void setUnicodeMethod(UnicodeMethod method) { unicodeMethod_ = method; }

    /**
     * \brief Returns the currently selected Unicode method.
     * \return Active Unicode method.
     */
    UnicodeMethod getUnicodeMethod() const { return unicodeMethod_; }

    /**
     * \brief Types a UTF-8 string by emitting the corresponding HID reports.
     *
     * Blocks for the duration of the typing sequence (inter-key delays). Text
     * that is not valid UTF-8 (RFC 3629) or holds a character neither the host
     * layout nor the selected Unicode method can type is rejected before any
     * report is sent. A dead key of the host layout is followed by a Space, so
     * the host shows the character itself. Stops
     * at the first report the transport does not take (disconnect, suspend,
     * host not polling) or when cancel() is requested, then tries to release
     * all keys.
     * \param text Null-terminated UTF-8 text to type.
     * \param delayMs Delay between characters in milliseconds.
     * \param stop Optional stop check at every character boundary, the first
     *        one included; true ends the typing like cancel().
     * \param stopCtx Passed to \p stop.
     * \return true if every report of the full string was delivered without
     *         cancellation, false otherwise.
     */
    bool typeString(const char* text, uint16_t delayMs, core::IKeyboardProvider::TypingStop stop = nullptr,
                    void* stopCtx = nullptr);

    /**
     * \brief Types a sequence of characters, raw HID keys and pauses.
     *
     * Blocks like typeString() and stops for the same reasons. Nothing is sent
     * when a character has no key under the host layout.
     * \param keys Keys in order.
     * \param count Number of keys.
     * \param delayMs Delay between keys in milliseconds.
     * \return true if every report was delivered without cancellation.
     */
    bool typeKeys(const core::IKeyboardProvider::TypedKey* keys, size_t count, uint16_t delayMs);

    /**
     * \brief Types a single ASCII character with its key under the host layout.
     * \param c ASCII character (0-127).
     * \return true if the character was emitted.
     */
    bool typeChar(char c);

    /**
     * \brief Requests cancellation of an in-progress typeString().
     *
     * Takes effect at the next character boundary.
     */
    void cancel() { cancelRequested_.store(true); }

    /**
     * \brief Reports whether a typeString() call is currently running.
     * \return true while typing.
     */
    bool isBusy() const { return busy_.load(); }

    /**
     * \brief Reports whether the host layout or the selected Unicode method
     *        has a key sequence for a character.
     * \param codepoint Unicode code point.
     * \return true if typeString() can type it.
     */
    bool canTypeCodepoint(uint32_t codepoint) const;

private:
    bool typeAsciiChar(const KeyMap* map, char c);
    /// Taps the key of \p mapping, then a Space after a dead key; waits \p delayMs after each report.
    bool typeKey(const KeyMapping& mapping, uint32_t delayMs);
    bool typeUnicodeChar(const KeyMap* map, uint32_t codepoint);
    bool typeWindowsUnicode(uint32_t codepoint);
    bool typeLinuxUnicode(const KeyMap* map, uint32_t codepoint);
    bool typeMacOsUnicode(const KeyMap* map, uint32_t codepoint);
    bool typeAsciiFallback(const KeyMap* map, uint32_t codepoint);

    /// Whether `codepoint` has a key under `map` (nullptr: US QWERTY) or a
    /// key sequence in the selected Unicode method.
    bool canTypeWith(const KeyMap* map, uint32_t codepoint) const;

    /// Whether `text` is valid UTF-8 and canTypeWith() holds for every character.
    bool canType(const KeyMap* map, const char* text) const;

    bool sendKeyReport(uint8_t modifier, uint8_t keycode);
    bool releaseAllKeys();

    /// Presses `keycode` with `modifier`, then releases the key while
    /// `heldModifier` stays down, waiting `delayMs` after each report.
    /// Returns false at the first report the transport did not take.
    bool tap(uint8_t modifier, uint8_t keycode, uint8_t heldModifier, uint32_t delayMs);

    IKeyReportSink& sink_;
    UnicodeMethod unicodeMethod_ = UnicodeMethod::ASCII_ONLY;
    std::atomic<bool> busy_{false};
    std::atomic<bool> cancelRequested_{false};
};

} // namespace cdc::keyboard
