/**
 * \file Reply.h
 * \brief Reply line helpers shared by the DBG subcommand handlers.
 */

#pragma once

#include "cdc_core/JsonWriter.h"
#include "cdc_core/Raii.h"

#include "esp_system.h"

#include <cstddef>
#include <cstdint>

namespace cdc::agent_debug {

/** \brief Maximum length of one reply line including the terminating NUL. */
static constexpr size_t kMaxLineBytes = 8192;

/** \brief Maximum wait for the view stack mutex and the frame lock. */
static constexpr uint32_t kLockTimeoutMs = 200;

static constexpr int kDecimalBase = 10;

/** \brief Milliseconds since boot. */
uint32_t uptimeMs();

/** \brief Short name of a reset reason, e.g. "PANIC". */
const char* resetReasonName(esp_reset_reason_t reason);

/**
 * \brief Parses a decimal number at the start of the text.
 * \param rest If set, receives the text after the number and the spaces that
 *             follow it; if null, the number must fill the whole text.
 * \return false for empty text, a character other than a space after the
 *         number, or a value above UINT32_MAX.
 */
bool parseNumber(const char* text, uint32_t& out, const char** rest = nullptr);

/** \brief Prints one reply line; see AgentDebug.cpp. */
void printLine(const char* line, size_t len);

/** \brief Opens the reply object and writes the common leading fields. */
void writeHeader(core::JsonWriter& w, const char* cmd, bool ok);

/**
 * \brief Appends "crc", the CRC32 of the text written so far as 8 hex digits,
 *        and closes the reply object.
 */
void closeLine(core::JsonWriter& w);

/**
 * \brief Sends an error reply.
 * \param cmd Subcommand name.
 * \param code Error code, e.g. "bad_args".
 */
void sendError(const char* cmd, const char* code);

/** \brief Success reply built in a PSRAM line buffer. */
class Reply {
public:
    explicit Reply(const char* cmd)
        : cmd_(cmd),
          buf_(core::psramAlloc<char>(kMaxLineBytes)),
          w_(buf_.get(), buf_ ? kMaxLineBytes : 0) {
        writeHeader(w_, cmd_, true);
    }

    core::JsonWriter& w() { return w_; }

    /** \brief Closes the object and prints the line, or an error reply on overflow. */
    void send() {
        closeLine(w_);
        if (w_.overflowed()) {
            sendError(cmd_, buf_ ? "too_large" : "no_mem");
            return;
        }
        printLine(w_.c_str(), w_.size());
    }

private:
    const char* cmd_;
    core::PsramUniquePtr<char> buf_;
    core::JsonWriter w_;
};

}  // namespace cdc::agent_debug
