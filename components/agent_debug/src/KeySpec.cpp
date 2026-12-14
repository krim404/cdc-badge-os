/**
 * \file KeySpec.cpp
 * \brief Parsers for the key specification of DBG KEY and the key sequence
 *        of DBG KEYS.
 */

#include "KeySpec.h"

#include <cctype>
#include <cstdlib>
#include <cstring>

namespace cdc::agent_debug {

static constexpr char kValidKeys[] = "0123456789NY";
static constexpr int kDecimalBase = 10;

bool parseKeySpec(const char* spec, KeySpec& out) {
    if (!spec) return false;

    out.count = 0;
    while (true) {
        const char c = static_cast<char>(std::toupper(static_cast<unsigned char>(*spec)));
        if (c == '\0' || !std::strchr(kValidKeys, c) || out.count >= kMaxChordKeys) return false;
        const hal::Key key = static_cast<hal::Key>(c);
        for (uint8_t i = 0; i < out.count; ++i) {
            if (out.keys[i] == key) return false;
        }
        out.keys[out.count++] = key;
        ++spec;
        if (*spec != '+') break;
        ++spec;
    }

    out.holdMs = (out.count > 1) ? kChordHoldMs : kTapHoldMs;
    if (*spec == '\0') return true;
    if (*spec != ':') return false;
    ++spec;

    if ((spec[0] == 'L' || spec[0] == 'l') && spec[1] == '\0') {
        out.holdMs = kLongHoldMs;
        return true;
    }

    if (!std::isdigit(static_cast<unsigned char>(*spec))) return false;
    char* end = nullptr;
    const unsigned long ms = std::strtoul(spec, &end, kDecimalBase);
    if (*end != '\0' || ms < kMinHoldMs) return false;
    out.holdMs = (ms > kMaxHoldMs) ? kMaxHoldMs : static_cast<uint32_t>(ms);
    return true;
}

/** \brief Longest step token of a sequence, e.g. "N+Y:10000". */
static constexpr size_t kMaxStepChars = 15;

/** \brief Parses a wait step "~<ms>" into a KeySpec with count 0. */
static bool parseWaitStep(const char* token, KeySpec& out) {
    if (token[0] != '~' || !std::isdigit(static_cast<unsigned char>(token[1]))) return false;
    char* end = nullptr;
    const unsigned long ms = std::strtoul(token + 1, &end, kDecimalBase);
    if (*end != '\0' || ms == 0 || ms > kMaxWaitMs) return false;
    out.count = 0;
    out.holdMs = static_cast<uint32_t>(ms);
    return true;
}

bool parseKeySequence(const char* text, KeySpec* out, uint8_t max, uint8_t& count) {
    count = 0;
    if (!text || !out) return false;
    while (*text != '\0') {
        const char* end = std::strchr(text, ' ');
        const size_t len = end ? static_cast<size_t>(end - text) : std::strlen(text);
        if (len == 0 || len > kMaxStepChars || count >= max) return false;
        char token[kMaxStepChars + 1];
        std::memcpy(token, text, len);
        token[len] = '\0';
        if (!parseWaitStep(token, out[count]) && !parseKeySpec(token, out[count])) return false;
        ++count;
        text += len;
        if (*text == ' ' && *++text == '\0') return false;
    }
    return count > 0;
}

}  // namespace cdc::agent_debug
