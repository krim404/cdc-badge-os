/**
 * \file
 * \brief Yubico HMAC-SHA1 challenge-response state machine over HID feature
 *        reports: CRC16, frame (de)assembly, touch gate and response framing.
 *
 * Protocol references:
 *  - yubikey-personalization ykcore/ykdef.h (frame_st, slot/flag constants).
 *  - yubikey-personalization ykcore/ykcore.c (yk_write_to_key,
 *    yk_wait_for_key_status, yk_read_response_from_key, yk_force_key_update).
 *  - yubico-c ykcrc.c (CRC16 ISO13239, poly 0x8408, residual 0xF0B8).
 *
 * Cross-task safety: \ref onSetReport / \ref onGetReport run on the TinyUSB
 * task and only buffer state; \ref tick runs on the main task and is the only
 * place that computes crypto, drives the E-Paper confirm UI, or touches the
 * ServiceRegistry.
 */

#include "mod_otphid/OtpHidCr.h"
#include "mod_otphid/OtpHidConstants.h"
#include "cdc_core/Crc16.h"
#include "cdc_core/ServiceRegistry.h"
#include "cdc_core/IChallengeResponder.h"
#include "cdc_core/usb_applet_lock.h"
#include "cdc_core/Raii.h"
#include "cdc_core/feedback_report.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_views/ConfirmView.h"
#include "cdc_log.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mbedtls/platform_util.h"
#include <cstring>

static const char* TAG = "OTPHID_CR";

namespace cdc::mod_otphid {

// Yubico OTP HID frame constants (ykdef.h).
static constexpr uint8_t SLOT_DATA_SIZE = 64;   // frame_st.payload
static constexpr uint8_t FRAME_SIZE = 70;       // payload(64) + slot(1) + crc(2) + filler(3)
static constexpr uint8_t SLOT_CHAL_HMAC2 = 0x38;
static constexpr uint8_t SLOT_WRITE_FLAG = 0x80;
static constexpr uint8_t RESP_PENDING_FLAG = 0x40;
static constexpr uint8_t RESP_TIMEOUT_WAIT_FLAG = 0x20;  // seconds left in the low 5 bits
static constexpr uint8_t RESP_TIMEOUT_WAIT_MASK = 0x1F;
static constexpr uint8_t DUMMY_REPORT_WRITE = 0x8F;      // abort / force update
static constexpr uint8_t SEQ_MASK = 0x1F;                // readback sequence
static constexpr uint8_t BLOCK_MASK = 0x7F;              // write block index
static constexpr uint8_t SHA1_DIGEST_SIZE = 20;

// YubiKey status structure (ykdef.h status_st), little-endian on the wire.
// CONFIG2_VALID marks a configured slot 2, CONFIG2_TOUCH one that needs touch.
static constexpr uint8_t YK_VERSION_MAJOR = 2;
static constexpr uint8_t YK_VERSION_MINOR = 4;
static constexpr uint8_t YK_VERSION_BUILD = 0;
static constexpr uint8_t CONFIG2_VALID = 0x02;
static constexpr uint8_t CONFIG2_TOUCH = 0x08;

// Response on the wire: 20-byte HMAC-SHA1 digest + 2-byte CRC16, sent as
// 7-byte data reports (ykcore.c rounds the expected size up to whole reports).
static constexpr uint8_t RESPONSE_SIZE = SHA1_DIGEST_SIZE + 2;
static constexpr uint8_t DATA_BYTES_PER_REPORT = FEATURE_RPT_SIZE - 1;  // 7
static constexpr uint8_t RESPONSE_REPORTS =
    (RESPONSE_SIZE + DATA_BYTES_PER_REPORT - 1) / DATA_BYTES_PER_REPORT;
static constexpr uint8_t FRAME_BLOCKS = (FRAME_SIZE + DATA_BYTES_PER_REPORT - 1) / DATA_BYTES_PER_REPORT;
static constexpr uint16_t ALL_BLOCKS = (1u << FRAME_BLOCKS) - 1u;

// The touch prompt waits this long (reported to the host in whole seconds);
// a computed response stays readable this long.
static constexpr int64_t TOUCH_TIMEOUT_US = 15 * 1000 * 1000;
static constexpr int64_t RESPONSE_TIMEOUT_US = 2 * 1000 * 1000;
static constexpr int64_t US_PER_SECOND = 1000 * 1000;

/** \brief Transport named in the feedback of a challenge. */
static constexpr char FEEDBACK_DETAIL[] = "USB";

/**
 * \brief CR exchange phase, advanced by the SET/GET callbacks and the tick.
 */
enum class Phase : uint8_t {
    IDLE,      ///< No exchange in progress; GET returns the status frame.
    PENDING,   ///< Challenge assembled; tick must compute the response.
    WAITING,   ///< Computed but withheld for touch; GET reports the wait.
    READY,     ///< Response framed; GET streams the sequenced readback.
};

EXT_RAM_BSS_ATTR static uint8_t s_challenge[SLOT_DATA_SIZE] = {};
EXT_RAM_BSS_ATTR static uint8_t s_response[RESPONSE_SIZE] = {};
static uint8_t s_frame[FRAME_SIZE] = {};
static uint16_t s_blocksSeen = 0;      // Bit per received write block.

static Phase s_phase = Phase::IDLE;
static uint8_t s_readSeq = 0;          // Next readback report.
static int64_t s_deadlineUs = 0;       // End of WAITING or READY.
static uint32_t s_requestId = 0;       // Identifies the challenge being answered.
static bool s_dialogClosed = false;    // The confirm dialog went away.
static uint16_t s_touchLevel = 0;      // CONFIG2 bits of the USB-CR entry, set by tick.

/**
 * \brief State mutex, created on first use (thread-safe static init).
 */
static SemaphoreHandle_t stateMutex() {
    static SemaphoreHandle_t mutex = xSemaphoreCreateMutex();
    return mutex;
}

/**
 * \brief Confirmation dialog bound to one request; the tick treats a dialog
 *        that closed without Y as a decline of that request.
 */
class CrConfirmView : public ui::ConfirmView {
public:
    uint32_t requestId = 0;

    void onExit() override {
        ui::ConfirmView::onExit();
        core::MutexGuard guard(stateMutex());
        s_dialogClosed = true;
    }
};
static CrConfirmView s_confirmView;
static bool s_confirmShown = false;    // Main task only.

/**
 * \brief Reports the outcome of a challenge: answered, or declined, timed out,
 *        aborted or not computed.
 */
static void reportChallenge(bool answered) {
    feedback_report_detail(FEEDBACK_SVC_HMAC, FEEDBACK_OP_CODE, answered ? FEEDBACK_OK : FEEDBACK_FAILED,
                           FEEDBACK_DETAIL);
}

/** \brief Returns to IDLE and wipes the exchange buffers. Mutex must be held. */
static void resetLocked() {
    s_phase = Phase::IDLE;
    s_readSeq = 0;
    s_blocksSeen = 0;
    s_deadlineUs = 0;
    mbedtls_platform_zeroize(s_frame, sizeof(s_frame));
    mbedtls_platform_zeroize(s_challenge, sizeof(s_challenge));
    mbedtls_platform_zeroize(s_response, sizeof(s_response));
}

/** \brief Drops a WAITING or READY state past its deadline. Mutex must be held. */
static void expireLocked(int64_t nowUs) {
    if ((s_phase == Phase::WAITING || s_phase == Phase::READY) && nowUs >= s_deadlineUs) {
        LOG_W(TAG, "CR exchange timed out");
        if (s_phase == Phase::WAITING) reportChallenge(false);
        resetLocked();
    }
}

/**
 * \brief Fills an 8-byte feature frame with the emulated YubiKey status.
 *        Mutex must be held.
 * \param buffer Destination, at least FEATURE_RPT_SIZE bytes.
 */
static void fillStatusFrame(uint8_t* buffer) {
    struct __attribute__((packed)) YkStatus {
        uint8_t versionMajor;
        uint8_t versionMinor;
        uint8_t versionBuild;
        uint8_t pgmSeq;
        uint16_t touchLevel;
    } st = {};
    st.versionMajor = YK_VERSION_MAJOR;
    st.versionMinor = YK_VERSION_MINOR;
    st.versionBuild = YK_VERSION_BUILD;
    st.pgmSeq = 1;
    st.touchLevel = s_touchLevel;

    // ykcore.c yk_read_from_key reads the structure from byte 1 of the report.
    static_assert(1 + sizeof(st) < FEATURE_RPT_SIZE, "status leaves the flag byte clear");
    memset(buffer, 0, FEATURE_RPT_SIZE);
    memcpy(buffer + 1, &st, sizeof(st));
}

OtpHidCr& OtpHidCr::instance() {
    static OtpHidCr inst;
    return inst;
}

void OtpHidCr::reset() {
    core::MutexGuard guard(stateMutex());
    resetLocked();
}

void OtpHidCr::onSetReport(uint8_t const* buffer, uint16_t bufsize) {
    if (!buffer || bufsize < FEATURE_RPT_SIZE) return;

    // The host writes the 70-byte frame as 8-byte reports: 7 data bytes plus a
    // flag byte with SLOT_WRITE_FLAG set and the low 7 bits the block index.
    // DUMMY_REPORT_WRITE aborts the exchange (yk_force_key_update).
    uint8_t flagByte = buffer[FEATURE_RPT_SIZE - 1];
    core::MutexGuard guard(stateMutex());
    if (flagByte == DUMMY_REPORT_WRITE) {
        if (s_phase == Phase::WAITING) reportChallenge(false);
        resetLocked();
        return;
    }
    if ((flagByte & SLOT_WRITE_FLAG) == 0) return;

    uint8_t block = static_cast<uint8_t>(flagByte & BLOCK_MASK);
    if (block >= FRAME_BLOCKS) return;

    // While the confirmation prompt is on screen the challenge is frozen, so the
    // user's confirmation can only release the response they were asked about.
    if (s_phase == Phase::WAITING) return;
    // A new transfer (block 0) supersedes any half-assembled or stale frame.
    if (block == 0) resetLocked();

    size_t offset = static_cast<size_t>(block) * DATA_BYTES_PER_REPORT;
    size_t avail = FRAME_SIZE - offset;
    size_t n = avail < DATA_BYTES_PER_REPORT ? avail : DATA_BYTES_PER_REPORT;
    memcpy(s_frame + offset, buffer, n);
    s_blocksSeen = static_cast<uint16_t>(s_blocksSeen | (1u << block));
    if (s_blocksSeen != ALL_BLOCKS) return;

    // The frame CRC16 covers the 64-byte payload only and is stored little-
    // endian after the slot byte (payload[64], slot, crc, filler).
    uint16_t txCrc = static_cast<uint16_t>(s_frame[SLOT_DATA_SIZE + 1]) |
                     static_cast<uint16_t>(s_frame[SLOT_DATA_SIZE + 2] << 8);
    bool valid = core::crc16(s_frame, SLOT_DATA_SIZE) == txCrc;
    if (!valid) {
        LOG_W(TAG, "CR frame CRC mismatch");
    } else if (s_frame[SLOT_DATA_SIZE] != SLOT_CHAL_HMAC2) {
        LOG_W(TAG, "CR frame slot 0x%02x not slot 2", s_frame[SLOT_DATA_SIZE]);
        valid = false;
    }
    if (valid) memcpy(s_challenge, s_frame, SLOT_DATA_SIZE);
    mbedtls_platform_zeroize(s_frame, sizeof(s_frame));
    s_blocksSeen = 0;
    if (valid) {
        s_phase = Phase::PENDING;
        s_requestId++;
    }
}

uint16_t OtpHidCr::onGetReport(uint8_t* buffer, uint16_t reqlen) {
    if (!buffer || reqlen < FEATURE_RPT_SIZE) return 0;

    int64_t nowUs = esp_timer_get_time();
    core::MutexGuard guard(stateMutex());
    expireLocked(nowUs);
    memset(buffer, 0, FEATURE_RPT_SIZE);

    switch (s_phase) {
        case Phase::WAITING: {
            // Waiting for touch: the host extends its timeout while it sees
            // this flag (yk_wait_for_key_status).
            int64_t left = (s_deadlineUs - nowUs + US_PER_SECOND - 1) / US_PER_SECOND;
            if (left > RESP_TIMEOUT_WAIT_MASK) left = RESP_TIMEOUT_WAIT_MASK;
            buffer[FEATURE_RPT_SIZE - 1] =
                static_cast<uint8_t>(RESP_TIMEOUT_WAIT_FLAG | static_cast<uint8_t>(left));
            return FEATURE_RPT_SIZE;
        }
        case Phase::READY: {
            if (s_readSeq >= RESPONSE_REPORTS) {
                // End of the response: pending flag with sequence 0.
                buffer[FEATURE_RPT_SIZE - 1] = RESP_PENDING_FLAG;
                resetLocked();
                return FEATURE_RPT_SIZE;
            }
            size_t offset = static_cast<size_t>(s_readSeq) * DATA_BYTES_PER_REPORT;
            size_t avail = RESPONSE_SIZE - offset;
            size_t n = avail < DATA_BYTES_PER_REPORT ? avail : DATA_BYTES_PER_REPORT;
            memcpy(buffer, s_response + offset, n);
            buffer[FEATURE_RPT_SIZE - 1] =
                static_cast<uint8_t>(RESP_PENDING_FLAG | (s_readSeq & SEQ_MASK));
            s_readSeq++;
            return FEATURE_RPT_SIZE;
        }
        case Phase::PENDING:
            // Computing: status frame without flags, the host keeps polling.
        case Phase::IDLE:
        default:
            fillStatusFrame(buffer);
            return FEATURE_RPT_SIZE;
    }
}

void OtpHidCr::deliverConfirmedResponse(uint32_t requestId) {
    core::MutexGuard guard(stateMutex());
    if (s_phase != Phase::WAITING || requestId != s_requestId) return;
    s_readSeq = 0;
    s_deadlineUs = esp_timer_get_time() + RESPONSE_TIMEOUT_US;
    s_phase = Phase::READY;
    LOG_I(TAG, "CR response ready (%u bytes)", static_cast<unsigned>(RESPONSE_SIZE));
    reportChallenge(true);
}

void OtpHidCr::onTouchConfirm(void* userData) {
    instance().deliverConfirmedResponse(static_cast<CrConfirmView*>(userData)->requestId);
}

void OtpHidCr::tick(uint32_t nowMs) {
    (void)nowMs;

    auto* responder = core::ServiceRegistry::instance()
                          .request<core::IChallengeResponder>(
                              core::ServiceType::CHALLENGE_RESPONDER);
    bool slotTouch = false;
    const bool slotValid = responder && responder->usbSlotConfig(&slotTouch);
    const uint16_t touchLevel = static_cast<uint16_t>(
        (slotValid ? CONFIG2_VALID : 0) | (slotValid && slotTouch ? CONFIG2_TOUCH : 0));

    uint8_t challenge[SLOT_DATA_SIZE] = {};
    uint32_t requestId = 0;
    bool pending = false;
    bool removeDialog = false;
    {
        core::MutexGuard guard(stateMutex());
        s_touchLevel = touchLevel;
        expireLocked(esp_timer_get_time());
        if (s_dialogClosed) {
            // Closed without Y (a Y has already moved the request to READY).
            s_dialogClosed = false;
            s_confirmShown = false;
            if (s_phase == Phase::WAITING && s_confirmView.requestId == s_requestId) {
                LOG_W(TAG, "CR request declined by user");
                reportChallenge(false);
                resetLocked();
            }
        }
        removeDialog = s_confirmShown &&
                       (s_phase != Phase::WAITING || s_confirmView.requestId != s_requestId);
        if (s_phase == Phase::PENDING && usb_applets_locked()) {
            LOG_W(TAG, "CR request refused: applets locked");
            feedback_report(FEEDBACK_SVC_HMAC, FEEDBACK_OP_LOCK_REFUSED, FEEDBACK_FAILED);
            resetLocked();
        }
        pending = s_phase == Phase::PENDING;
        if (pending) {
            memcpy(challenge, s_challenge, sizeof(challenge));
            requestId = s_requestId;
        }
    }

    if (removeDialog) {
        // The request ended without the dialog (timeout, abort by the host).
        ui::ViewStack::instance().removeModal(&s_confirmView);
        ui::ViewStack::instance().ignoreKeysUntilRelease();
        core::MutexGuard guard(stateMutex());
        s_dialogClosed = false;
        s_confirmShown = false;
    }
    if (!pending) return;

    // KeePassXC uses fixed 64-byte input: HMAC the full payload. The Yubico
    // OTP-HID protocol is SHA1-only, so the designated entry must yield exactly
    // a 20-byte digest; anything else (e.g. a SHA256 entry) is rejected here.
    uint8_t digest[core::IChallengeResponder::MAX_RESPONSE_LEN] = {};
    bool touchRequired = true;
    int rc = -1;
    if (responder) {
        rc = responder->challengeResponseUsbSlot(challenge, SLOT_DATA_SIZE, digest, &touchRequired);
    } else {
        LOG_W(TAG, "No challenge responder service");
    }
    mbedtls_platform_zeroize(challenge, sizeof(challenge));

    bool prompt = false;
    bool ready = false;
    {
        core::MutexGuard guard(stateMutex());
        if (s_phase != Phase::PENDING || requestId != s_requestId) {
            // Aborted or superseded meanwhile.
        } else if (rc != SHA1_DIGEST_SIZE) {
            LOG_W(TAG, "USB-CR compute failed or not SHA1 (rc=%d)", rc);
            reportChallenge(false);
            resetLocked();
        } else {
            memcpy(s_response, digest, SHA1_DIGEST_SIZE);
            // Append the one's-complement CRC16 little-endian so the host's residual
            // check (crc16 over digest+crc == 0xF0B8) succeeds (ISO13239).
            uint16_t crc = static_cast<uint16_t>(~core::crc16(s_response, SHA1_DIGEST_SIZE));
            s_response[SHA1_DIGEST_SIZE] = static_cast<uint8_t>(crc & 0xFF);
            s_response[SHA1_DIGEST_SIZE + 1] = static_cast<uint8_t>((crc >> 8) & 0xFF);
            mbedtls_platform_zeroize(s_challenge, sizeof(s_challenge));
            s_readSeq = 0;
            s_phase = Phase::WAITING;
            s_deadlineUs = esp_timer_get_time() + TOUCH_TIMEOUT_US;
            prompt = touchRequired;
            ready = !touchRequired;
        }
    }
    mbedtls_platform_zeroize(digest, sizeof(digest));

    if (ready) {
        deliverConfirmedResponse(requestId);
    } else if (prompt) {
        s_confirmView.requestId = requestId;
        s_confirmView.init(ui::tr("mod_otphid.cr_confirm"), ui::ConfirmView::Icon::QUESTION);
        s_confirmView.setOnConfirm(onTouchConfirm, &s_confirmView);
        s_confirmView.setOnCancel(nullptr, nullptr);
        s_confirmShown = s_confirmView.showPrompt();
        if (!s_confirmShown) {
            LOG_W(TAG, "CR request refused: prompt not shown (PIN entry or other prompt open)");
            core::MutexGuard guard(stateMutex());
            if (s_phase == Phase::WAITING && requestId == s_requestId) {
                reportChallenge(false);
                resetLocked();
            }
        }
    }
}

} // namespace cdc::mod_otphid
