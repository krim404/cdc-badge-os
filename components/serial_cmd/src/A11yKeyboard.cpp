/**
 * \file A11yKeyboard.cpp
 * \brief Speech output transport KBD: the typing task and its text.
 */

#include "A11yKeyboard.h"
#include "cdc_core/IKeyboardProvider.h"
#include "cdc_core/StringUtils.h"
#include "cdc_core/WipedPsram.h"
#include "cdc_ui/A11yAnnouncer.h"
#include "cdc_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"

#include <atomic>
#include <cstring>
#include <utility>

static const char* TAG = "A11Y";

namespace cdc::serial::a11y {

using ui::A11yAnnouncer;

/// Delay between two typed characters in milliseconds, on top of the
/// keyboard engine's own press and release delays.
static constexpr uint16_t KBD_KEY_DELAY_MS = 20;
/// Longest wait of an auto-type for the speech output to stop typing.
static constexpr uint32_t KBD_YIELD_TIMEOUT_MS = 1000;
static constexpr uint32_t KBD_YIELD_POLL_MS = 10;
static constexpr uint32_t KBD_TASK_STACK_BYTES = 4096;
static constexpr UBaseType_t KBD_TASK_PRIORITY = 1;
/// Bytes of the text typed in one call of the keyboard, before characters
/// the keyboard cannot type are replaced.
static constexpr size_t KBD_PIECE_LEN = 254;

/** \brief Text of the transport, allocated on first use and freed by stopKeyboard(). */
struct KbdBuffers {
    char text[2][A11yAnnouncer::TEXT_CAP];  ///< Text waiting to be typed and text being typed.
    /// One typed piece: up to KBD_PIECE_LEN bytes after core::typeableText() and the terminator.
    char piece[KBD_PIECE_LEN * core::TYPEABLE_GROWTH + 1];
};

/// Guarded by s_kbdMutex, except the typing text and the piece, which only the typing task uses.
static KbdBuffers* s_kbd = nullptr;
/// Text waiting to be typed, replaced by every new announcement.
static char* s_kbdPending = nullptr;
/// Text being typed by the typing task; swapped with s_kbdPending when it takes the next text.
static char* s_kbdTyping = nullptr;
static bool s_kbdHasPending = false;
/// stopKeyboard() asked the typing task to free the buffers.
static bool s_kbdRelease = false;
static SemaphoreHandle_t s_kbdMutex = nullptr;
static TaskHandle_t s_kbdTask = nullptr;
/// Counts announcements and stops; a typed line whose generation is old ends the typing.
static std::atomic<uint32_t> s_kbdGeneration{0};
static std::atomic<bool> s_kbdTypingNow{false};

static KeyboardPause s_kbdPause;

/** \brief Stop check of the typing: a newer announcement or a stop arrived. */
static bool typingStopped(void* ctx) {
    return *static_cast<const uint32_t*>(ctx) != s_kbdGeneration.load();
}

/** \brief Allocates the buffers; called with s_kbdMutex held. */
static bool allocBuffers() {
    if (s_kbd) return true;
    s_kbd = core::wipedPsramAlloc<KbdBuffers>().release();
    if (!s_kbd) return false;
    s_kbdPending = s_kbd->text[0];
    s_kbdTyping = s_kbd->text[1];
    return true;
}

/** \brief Wipes and frees the buffers; called by the typing task with s_kbdMutex held. */
static void freeBuffers() {
    core::WipingCapsDeleter<KbdBuffers>{}(s_kbd);
    s_kbd = nullptr;
    s_kbdPending = nullptr;
    s_kbdTyping = nullptr;
}

/**
 * \brief Types \p len bytes of the text on \p kb. A character the keyboard
 *        cannot type goes out as its code point.
 * \param generation Generation the piece belongs to.
 * \return false when the typing must end.
 */
static bool typePiece(core::IKeyboardProvider& kb, const char* text, size_t len, uint32_t generation) {
    if (!kb.isConnected() || kb.isBusy()) return false;
    char* piece = s_kbd->piece;
    core::typeableText(kb, text, len, piece, sizeof(s_kbd->piece));
    uint32_t gen = generation;
    const bool typed = kb.typeStringUntil(piece, KBD_KEY_DELAY_MS, typingStopped, &gen);
    mbedtls_platform_zeroize(piece, sizeof(s_kbd->piece));
    if (!typed) {
        LOG_D(TAG, "Announcement part not typed");
        return !typingStopped(&gen);
    }
    return true;
}

/**
 * \brief Types \p text (typedText()) on the keyboard provided when it
 *        starts, until a newer announcement or a stop arrives or another
 *        keyboard takes over. Text longer than one piece is typed in pieces
 *        cut after a space, else at a character boundary. A keyboard that is
 *        busy with typing the user asked for ends it.
 */
static void typeText(const char* text, uint32_t generation) {
    core::IKeyboardProvider* kb = core::getKeyboard();
    if (!kb) return;
    s_kbdTypingNow.store(true);
    for (size_t len = strlen(text); len > 0 && !typingStopped(&generation) && core::getKeyboard() == kb;) {
        size_t n = len;
        if (n > KBD_PIECE_LEN) {
            n = core::utf8PrefixLen(text, KBD_PIECE_LEN);
            for (size_t i = n; i > 0; --i) {
                if (text[i - 1] == ' ') {
                    n = i;
                    break;
                }
            }
        }
        if (!typePiece(*kb, text, n, generation)) break;
        text += n;
        len -= n;
    }
    s_kbdTypingNow.store(false);
}

static void kbdTask(void*) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        for (;;) {
            xSemaphoreTake(s_kbdMutex, portMAX_DELAY);
            const bool pending = s_kbdHasPending;
            if (pending) {
                std::swap(s_kbdPending, s_kbdTyping);
                s_kbdHasPending = false;
            } else if (s_kbdRelease) {
                freeBuffers();
                s_kbdRelease = false;
            }
            char* typing = s_kbdTyping;
            const uint32_t generation = s_kbdGeneration.load();
            xSemaphoreGive(s_kbdMutex);
            if (!pending) break;
            typeText(typing, generation);
            mbedtls_platform_zeroize(typing, A11yAnnouncer::TEXT_CAP);
        }
    }
}

/** \brief Waits until the typing task stopped at its next character boundary, at most KBD_YIELD_TIMEOUT_MS. */
static void waitTypingEnded() {
    for (uint32_t waited = 0; s_kbdTypingNow.load() && waited < KBD_YIELD_TIMEOUT_MS;
         waited += KBD_YIELD_POLL_MS) {
        vTaskDelay(pdMS_TO_TICKS(KBD_YIELD_POLL_MS));
    }
}

/**
 * \brief Drops the text to type and stops the typing.
 * \param release Also has the typing task free the buffers.
 */
static void stopTyping(bool release) {
    if (!s_kbdMutex) return;
    xSemaphoreTake(s_kbdMutex, portMAX_DELAY);
    s_kbdGeneration.fetch_add(1);
    s_kbdHasPending = false;
    if (s_kbdPending) mbedtls_platform_zeroize(s_kbdPending, A11yAnnouncer::TEXT_CAP);
    const bool freeing = release && s_kbd && s_kbdTask;
    if (freeing) s_kbdRelease = true;
    xSemaphoreGive(s_kbdMutex);
    if (freeing) xTaskNotifyGive(s_kbdTask);
    waitTypingEnded();
}

/**
 * \brief Hands the keyboard to the user's auto-type
 *        (core::IKeyboardProvider::typeString()): stops the typing and pauses
 *        the transport (KeyboardPause).
 */
static void yieldToUser() {
    s_kbdPause.start(A11yAnnouncer::instance().repeatCount());
    stopTyping(false);
}

void initKeyboard() {
    s_kbdMutex = xSemaphoreCreateMutex();
    core::setBackgroundTypingStop(yieldToUser);
}

bool keyboardPaused() { return s_kbdPause.check(A11yAnnouncer::instance().repeatCount()); }

void typeAnnouncement(const char* text) {
    if (!s_kbdMutex || keyboardPaused()) return;
    if (!s_kbdTask &&
        xTaskCreate(kbdTask, "a11y_kbd", KBD_TASK_STACK_BYTES, nullptr, KBD_TASK_PRIORITY, &s_kbdTask) != pdPASS) {
        s_kbdTask = nullptr;
        LOG_E(TAG, "Typing task not started");
        return;
    }
    xSemaphoreTake(s_kbdMutex, portMAX_DELAY);
    s_kbdRelease = false;
    const bool ready = allocBuffers();
    if (ready) {
        s_kbdGeneration.fetch_add(1);
        typedText(text, s_kbdPending, A11yAnnouncer::TEXT_CAP);
        s_kbdHasPending = true;
    }
    xSemaphoreGive(s_kbdMutex);
    if (!ready) {
        LOG_E(TAG, "No memory for typing");
        return;
    }
    xTaskNotifyGive(s_kbdTask);
}

void stopKeyboard() { stopTyping(true); }

}  // namespace cdc::serial::a11y
