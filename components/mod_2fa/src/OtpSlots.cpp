#include "OtpSlots.h"

#include "cdc_core/Bytes.h"
#include "cdc_core/Crc16.h"
#include "cdc_core/Crypto.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_log.h"

#include <esp_timer.h>

#include <algorithm>
#include <cstring>
#include <iterator>
#include <utility>

static const char* TAG = "OTP";

namespace cdc::mod_2fa {

namespace {

using core::KeyStore;
using Key = core::IKeyboardProvider::TypedKey;
using Result = OtpSlots::Result;

constexpr const char* kStoreNs = "otp";
constexpr const char* kStoreName = "slots";
constexpr uint8_t kRecordType = 1;

// Offsets in the configuration.
constexpr size_t kFixed = 0;
constexpr size_t kUid = 16;
constexpr size_t kKey = 22;
constexpr size_t kAccessCode = 38;
constexpr size_t kFixedSize = 44;
constexpr size_t kExt = 45;
constexpr size_t kTkt = 46;
constexpr size_t kCfg = 47;
constexpr size_t kRfu = 48;

constexpr size_t kFixedLen = 16;
constexpr size_t kUidLen = 6;
constexpr size_t kKeyLen = 16;
constexpr size_t kScanCodesLen = kFixedLen + kUidLen + kKeyLen;
// HMAC and HOTP keys continue in the first bytes of the uid; HOTP keeps its
// initial moving factor divided by 16 in the last two.
constexpr size_t kHmacKeyUidLen = 4;
constexpr size_t kHmacKeyLen = kKeyLen + kHmacKeyUidLen;
constexpr unsigned kImfShift = 4;

constexpr uint8_t EXT_USE_NUMERIC_KEYPAD = 0x08;
constexpr uint8_t EXT_ALLOW_UPDATE = 0x20;
constexpr uint8_t EXT_DORMANT = 0x40;
constexpr uint8_t EXT_LED_INV = 0x80;

constexpr uint8_t TKT_TAB_FIRST = 0x01;
constexpr uint8_t TKT_APPEND_TAB1 = 0x02;
constexpr uint8_t TKT_APPEND_TAB2 = 0x04;
constexpr uint8_t TKT_APPEND_DELAY1 = 0x08;
constexpr uint8_t TKT_APPEND_DELAY2 = 0x10;
constexpr uint8_t TKT_APPEND_CR = 0x20;
constexpr uint8_t TKT_HOTP_OR_CHALLENGE = 0x40;
constexpr uint8_t TKT_PROTECT_SLOT2 = 0x80;
constexpr uint8_t TKT_UPDATE_MASK = 0x3F;

constexpr uint8_t CFG_SEND_REF = 0x01;
constexpr uint8_t CFG_SCAN_CODES = 0x02;
constexpr uint8_t CFG_HOTP8 = 0x02;
constexpr uint8_t CFG_PACING_10MS = 0x04;
constexpr uint8_t CFG_HMAC_LT64 = 0x04;
constexpr uint8_t CFG_PACING_20MS = 0x08;
constexpr uint8_t CFG_CHALLENGE_TOUCH = 0x08;
constexpr uint8_t CFG_FIXED_MODHEX1 = 0x10;
constexpr uint8_t CFG_STATIC_TICKET = 0x20;
constexpr uint8_t CFG_CHALLENGE_YUBICO = 0x20;
constexpr uint8_t CFG_CHALLENGE_HMAC = 0x22;
constexpr uint8_t CFG_FIXED_MODHEX2 = 0x40;
constexpr uint8_t CFG_FIXED_MODHEX = CFG_FIXED_MODHEX1 | CFG_FIXED_MODHEX2;
constexpr uint8_t CFG_UPDATE_MASK = CFG_PACING_10MS | CFG_PACING_20MS;

// Yubico OTP block (yubico-c yubikey.h), little endian.
constexpr size_t kBlockCounter = 6;
constexpr size_t kBlockTimestamp = 8;
constexpr size_t kBlockSession = 11;
constexpr size_t kBlockRandom = 12;
constexpr size_t kBlockCrc = 14;
constexpr uint32_t kUsageCounterMax = 0x7FFF;
constexpr int64_t kTimestampTickUs = 125 * 1000;  // 8 Hz

constexpr char kModhex[] = "cbdefghijklnrtuv";
constexpr char kHex[] = "0123456789abcdef";

// HID keyboard usages; a scan code of a static password carries shift in bit 7.
constexpr uint8_t kScanCodeShift = 0x80;
constexpr uint8_t kUsageKeypad1 = 0x59;
constexpr uint8_t kUsageKeypad0 = 0x62;

bool allZero(const uint8_t* data, size_t len) {
    return std::all_of(data, data + len, [](uint8_t b) { return b == 0; });
}

/// Kind of a configuration, EMPTY also for a static ticket.
OtpKind kindOf(const uint8_t* config) {
    if (allZero(config, OtpSlots::CONFIG_LEN)) return OtpKind::EMPTY;
    const uint8_t cfg = config[kCfg];
    if (config[kTkt] & TKT_HOTP_OR_CHALLENGE) {
        if ((cfg & CFG_CHALLENGE_HMAC) == CFG_CHALLENGE_HMAC) return OtpKind::HMAC_CHALLENGE;
        return cfg & CFG_CHALLENGE_YUBICO ? OtpKind::OTP_CHALLENGE : OtpKind::HOTP;
    }
    if (cfg & CFG_STATIC_TICKET) return OtpKind::EMPTY;
    return cfg & CFG_SCAN_CODES ? OtpKind::STATIC_PASSWORD : OtpKind::YUBICO_OTP;
}

bool isChallenge(OtpKind kind) { return kind == OtpKind::HMAC_CHALLENGE || kind == OtpKind::OTP_CHALLENGE; }

bool wellFormed(const uint8_t* config) {
    return core::crc16(config, OtpSlots::CONFIG_LEN) == core::CRC16_RESIDUAL && config[kFixedSize] <= kFixedLen &&
           allZero(config + kRfu, 2);
}

Result toResult(KeyStore::Result result) {
    switch (result) {
        case KeyStore::Result::OK:          return Result::OK;
        case KeyStore::Result::UNAVAILABLE: return Result::UNAVAILABLE;
        case KeyStore::Result::FULL:        return Result::FULL;
        default:                            return Result::FAILED;
    }
}

/// HMAC-SHA1 with the 20-byte key of an HMAC or HOTP configuration.
bool slotHmac(const uint8_t* config, const uint8_t* data, size_t len, uint8_t out[crypto::SHA1_LEN]) {
    uint8_t key[kHmacKeyLen];
    std::memcpy(key, config + kKey, kKeyLen);
    std::memcpy(key + kKeyLen, config + kUid, kHmacKeyUidLen);
    const bool ok = crypto::hmac(crypto::Hash::Sha1, key, sizeof(key), data, len, out);
    crypto::wipe(key, sizeof(key));
    return ok;
}

/// HOTP code (RFC 4226) as digits, most significant first.
bool hotpDigits(const uint8_t* config, uint32_t counter, char* out, size_t digits) {
    uint8_t factor[8] = {};
    for (size_t i = 0; i < sizeof(counter); i++) factor[7 - i] = static_cast<uint8_t>(counter >> (8 * i));
    uint8_t mac[crypto::SHA1_LEN];
    if (!slotHmac(config, factor, sizeof(factor), mac)) return false;
    const uint8_t* p = mac + (mac[sizeof(mac) - 1] & 0x0F);
    uint32_t code = static_cast<uint32_t>(p[0] & 0x7F) << 24 | static_cast<uint32_t>(p[1]) << 16 |
                    static_cast<uint32_t>(p[2]) << 8 | p[3];
    for (size_t i = digits; i > 0; i--, code /= 10) out[i - 1] = static_cast<char>('0' + code % 10);
    crypto::wipe(mac, sizeof(mac));
    return true;
}

/// Appends keys to a ticket. MAX_KEYS holds the longest one.
class TicketWriter {
public:
    TicketWriter(OtpTicket& ticket, bool numericKeypad) : ticket_(ticket), numericKeypad_(numericKeypad) {}

    void put(Key key) {
        if (ticket_.count < OtpTicket::MAX_KEYS) ticket_.keys[ticket_.count++] = key;
    }
    void character(char c) {
        if (numericKeypad_ && c >= '0' && c <= '9') {
            put(Key::key(c == '0' ? kUsageKeypad0 : static_cast<uint8_t>(kUsageKeypad1 + (c - '1'))));
        } else {
            put(Key::text(c));
        }
    }
    void encoded(const uint8_t* data, size_t len, const char* alphabet) {
        for (size_t i = 0; i < len; i++) {
            character(alphabet[data[i] >> 4]);
            character(alphabet[data[i] & 0x0F]);
        }
    }
    void scanCodes(const uint8_t* codes, size_t len) {
        for (size_t i = 0; i < len; i++) {
            const uint8_t usage = codes[i] & static_cast<uint8_t>(~kScanCodeShift);
            if (usage != 0) put(Key::key(usage, (codes[i] & kScanCodeShift) != 0));
        }
    }
    void separator(bool tab, bool pause) {
        if (tab) put(Key::text('\t'));
        if (pause) put(Key::pause());
    }

private:
    OtpTicket& ticket_;
    bool numericKeypad_;
};

}  // namespace

OtpTicket::~OtpTicket() { crypto::wipe(keys, sizeof(keys)); }

OtpSlots::Record::~Record() { crypto::wipe(slots, sizeof(slots)); }

OtpSlots& OtpSlots::instance() {
    static OtpSlots slots;
    return slots;
}

void OtpSlots::refreshInfo(const Record& record) {
    for (uint8_t i = 0; i < COUNT; i++) {
        const uint8_t* config = record.slots[i].config;
        info_[i] = {kindOf(config), config[kExt], config[kCfg]};
    }
    infoValid_ = true;
}

Result OtpSlots::load(Record& record) {
    uint8_t type = 0;
    uint8_t pub = 0;
    size_t pubLen = 0;
    size_t len = sizeof(record.slots);
    const KeyStore::Result result = KeyStore::instance().get(
        kStoreNs, kStoreName, &type, &pub, &pubLen, reinterpret_cast<uint8_t*>(record.slots), &len);
    const bool readable = result == KeyStore::Result::OK && type == kRecordType && len == sizeof(record.slots);
    unreadable_ = false;
    if (!readable) {
        if (result != KeyStore::Result::OK && result != KeyStore::Result::NOT_FOUND &&
            result != KeyStore::Result::DAMAGED && result != KeyStore::Result::BUFFER_TOO_SMALL) {
            return toResult(result);
        }
        unreadable_ = result != KeyStore::Result::NOT_FOUND;
        if (unreadable_) LOG_E(TAG, "OTP slots unreadable, taken as empty");
        std::memset(record.slots, 0, sizeof(record.slots));
    }
    refreshInfo(record);
    return Result::OK;
}

Result OtpSlots::save(const Record& record) {
    const Result result =
        toResult(KeyStore::instance().put(kStoreNs, kStoreName, kRecordType, nullptr, 0,
                                          reinterpret_cast<const uint8_t*>(record.slots), sizeof(record.slots)));
    if (result == Result::OK) {
        refreshInfo(record);
        unreadable_ = false;
    }
    return result;
}

OtpSlots::Info OtpSlots::info(uint8_t slot) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!infoValid_) {
        Record record;
        if (load(record) != Result::OK) return {};
    }
    return info_[slot];
}

OtpKind OtpSlots::kind(uint8_t slot) { return info(slot).kind; }

bool OtpSlots::challengeNeedsTouch(uint8_t slot) {
    const Info i = info(slot);
    return isChallenge(i.kind) && (i.cfg & CFG_CHALLENGE_TOUCH) != 0;
}

uint8_t OtpSlots::touchLevel() {
    constexpr uint8_t kValid = 0x01;
    constexpr uint8_t kTouch = 0x04;
    constexpr uint8_t kLedInverted = 0x10;
    uint8_t level = 0;
    for (uint8_t slot = 0; slot < COUNT; slot++) {
        const Info i = info(slot);
        if (i.kind == OtpKind::EMPTY) continue;
        level |= static_cast<uint8_t>(kValid << slot);
        if (!isChallenge(i.kind) || (i.cfg & CFG_CHALLENGE_TOUCH)) level |= static_cast<uint8_t>(kTouch << slot);
        if (i.ext & EXT_LED_INV) level |= kLedInverted;
    }
    return level;
}

bool OtpSlots::writable(const Record& record, uint8_t slot, const uint8_t* access) {
    const uint8_t* config = record.slots[slot].config;
    if (!allZero(config + kAccessCode, ACCESS_CODE_LEN) &&
        !crypto::equalConstTime(config + kAccessCode, access, ACCESS_CODE_LEN)) {
        return false;
    }
    // ykdef.h: slot 1 with the flag blocks slot 2 unless slot 2 has it too.
    return slot == 0 || (record.slots[0].config[kTkt] & TKT_PROTECT_SLOT2) == 0 || (config[kTkt] & TKT_PROTECT_SLOT2) != 0;
}

Result OtpSlots::write(uint8_t slot, const uint8_t config[CONFIG_LEN], const uint8_t access[ACCESS_CODE_LEN],
                       bool commit) {
    const bool empty = allZero(config, CONFIG_LEN);
    if (!empty && (!wellFormed(config) || kindOf(config) == OtpKind::EMPTY)) return Result::MALFORMED;

    std::lock_guard<std::mutex> lock(mutex_);
    Record record;
    Result result = load(record);
    if (result != Result::OK) return result;
    if (!writable(record, slot, access)) return Result::ACCESS_CODE;
    if (!commit || (empty && info_[slot].kind == OtpKind::EMPTY)) return Result::OK;

    Slot& target = record.slots[slot];
    std::memcpy(target.config, config, CONFIG_LEN);
    target.counter = kindOf(config) == OtpKind::HOTP
                         ? static_cast<uint32_t>(core::readBe16(config + kUid + kHmacKeyUidLen)) << kImfShift
                         : 0;
    result = save(record);
    if (result == Result::OK) session_[slot] = {};
    return result;
}

Result OtpSlots::update(uint8_t slot, const uint8_t config[CONFIG_LEN], const uint8_t access[ACCESS_CODE_LEN],
                        bool commit) {
    if (!wellFormed(config)) return Result::MALFORMED;

    std::lock_guard<std::mutex> lock(mutex_);
    Record record;
    const Result result = load(record);
    if (result != Result::OK) return result;
    if (info_[slot].kind == OtpKind::EMPTY) return Result::NOT_CONFIGURED;
    if (!writable(record, slot, access)) return Result::ACCESS_CODE;
    uint8_t* target = record.slots[slot].config;
    if ((target[kExt] & EXT_ALLOW_UPDATE) == 0) return Result::NOT_ALLOWED;
    if (!commit) return Result::OK;

    const auto merge = [&](size_t offset, uint8_t mask) {
        target[offset] = static_cast<uint8_t>((target[offset] & ~mask) | (config[offset] & mask));
    };
    std::memcpy(target + kAccessCode, config + kAccessCode, ACCESS_CODE_LEN);
    target[kExt] = config[kExt];
    merge(kTkt, TKT_UPDATE_MASK);
    // In a challenge-response slot these bits are the padding and the touch flag.
    if (!isChallenge(info_[slot].kind)) merge(kCfg, CFG_UPDATE_MASK);
    return save(record);
}

Result OtpSlots::swap(const uint8_t access[ACCESS_CODE_LEN], bool commit) {
    std::lock_guard<std::mutex> lock(mutex_);
    Record record;
    Result result = load(record);
    if (result != Result::OK) return result;
    if (!writable(record, 0, access) || !writable(record, 1, access)) return Result::ACCESS_CODE;
    if (!commit) return Result::OK;
    std::swap(record.slots[0], record.slots[1]);
    result = save(record);
    if (result == Result::OK) std::swap(session_[0], session_[1]);
    return result;
}

Result OtpSlots::open(Record& record, uint8_t slot, OtpKind kind) {
    const Result result = load(record);
    if (result != Result::OK) return result;
    if (info_[slot].kind != kind || kind == OtpKind::EMPTY) return Result::NOT_CONFIGURED;
    return info_[slot].ext & EXT_DORMANT ? Result::NOT_ALLOWED : Result::OK;
}

Result OtpSlots::hmac(uint8_t slot, const uint8_t challenge[HMAC_CHALLENGE_LEN], uint8_t out[HMAC_LEN],
                      bool* touch) {
    std::lock_guard<std::mutex> lock(mutex_);
    Record record;
    const Result result = open(record, slot, OtpKind::HMAC_CHALLENGE);
    if (result != Result::OK) return result;
    if (touch) *touch = (info_[slot].cfg & CFG_CHALLENGE_TOUCH) != 0;
    size_t len = HMAC_CHALLENGE_LEN;
    if (info_[slot].cfg & CFG_HMAC_LT64) {
        const uint8_t padding = challenge[HMAC_CHALLENGE_LEN - 1];
        while (len > 0 && challenge[len - 1] == padding) len--;
    }
    return slotHmac(record.slots[slot].config, challenge, len, out) ? Result::OK : Result::FAILED;
}

Result OtpSlots::nextOtp(Record& record, uint8_t slot, const uint8_t* challenge, uint8_t out[OTP_LEN]) {
    Slot& target = record.slots[slot];
    uint8_t block[OTP_LEN];
    hal::ISecureElement* se = hal::getSecureElementInstance();
    if (!se || !se->getRandom(block + kBlockRandom, kBlockCrc - kBlockRandom)) return Result::FAILED;

    Session& session = session_[slot];
    if (session.started && session.uses < UINT8_MAX) {
        session.uses++;
    } else {
        if (target.counter >= kUsageCounterMax) return Result::NOT_ALLOWED;
        target.counter++;
        const Result result = save(record);
        if (result != Result::OK) return result;
        session = {true, 0};
    }

    std::memcpy(block, target.config + kUid, kUidLen);
    for (size_t i = 0; challenge && i < OTP_CHALLENGE_LEN; i++) block[i] ^= challenge[i];
    const auto ticks = static_cast<uint32_t>(esp_timer_get_time() / kTimestampTickUs);
    block[kBlockCounter] = static_cast<uint8_t>(target.counter);
    block[kBlockCounter + 1] = static_cast<uint8_t>(target.counter >> 8);
    for (size_t i = 0; i < kBlockSession - kBlockTimestamp; i++) {
        block[kBlockTimestamp + i] = static_cast<uint8_t>(ticks >> (8 * i));
    }
    block[kBlockSession] = session.uses;
    const auto crc = static_cast<uint16_t>(~core::crc16(block, kBlockCrc));
    block[kBlockCrc] = static_cast<uint8_t>(crc);
    block[kBlockCrc + 1] = static_cast<uint8_t>(crc >> 8);
    const bool ok = crypto::aesEncryptBlock(target.config + kKey, kKeyLen, block, out);
    crypto::wipe(block, sizeof(block));
    return ok ? Result::OK : Result::FAILED;
}

Result OtpSlots::otpChallenge(uint8_t slot, const uint8_t challenge[OTP_CHALLENGE_LEN], uint8_t out[OTP_LEN]) {
    std::lock_guard<std::mutex> lock(mutex_);
    Record record;
    const Result result = open(record, slot, OtpKind::OTP_CHALLENGE);
    return result == Result::OK ? nextOtp(record, slot, challenge, out) : result;
}

Result OtpSlots::ticket(uint8_t slot, OtpTicket& out) {
    out.count = 0;
    std::lock_guard<std::mutex> lock(mutex_);
    Record record;
    Result result = load(record);
    if (result != Result::OK) return result;
    const OtpKind kind = info_[slot].kind;
    if (isChallenge(kind)) return Result::NOT_CONFIGURED;
    result = open(record, slot, kind);
    if (result != Result::OK) return result;

    Slot& target = record.slots[slot];
    const uint8_t* config = target.config;
    const uint8_t tkt = config[kTkt];
    const uint8_t cfg = config[kCfg];
    out.pacingMs = static_cast<uint16_t>((cfg & CFG_PACING_10MS ? 10 : 0) + (cfg & CFG_PACING_20MS ? 20 : 0));

    TicketWriter keys(out, (config[kExt] & EXT_USE_NUMERIC_KEYPAD) != 0);
    keys.separator((tkt & TKT_TAB_FIRST) != 0, false);
    if ((cfg & CFG_SEND_REF) && kind != OtpKind::STATIC_PASSWORD) {
        for (size_t i = 0; i < sizeof(kModhex) - 1; i++) keys.character(kModhex[i]);
    }
    const auto separateParts = [&] {
        keys.separator((tkt & TKT_APPEND_TAB1) != 0, (tkt & TKT_APPEND_DELAY1) != 0);
    };
    if (kind == OtpKind::STATIC_PASSWORD) {
        static_assert(kUid == kFixed + kFixedLen && kKey == kUid + kUidLen, "scan codes are contiguous");
        keys.scanCodes(config + kFixed, kFixedLen);
        separateParts();
        keys.scanCodes(config + kFixed + kFixedLen, kScanCodesLen - kFixedLen);
    } else if (kind == OtpKind::HOTP) {
        const size_t fixedLen = config[kFixedSize];
        size_t modhexLen = 0;
        switch (cfg & CFG_FIXED_MODHEX) {
            case CFG_FIXED_MODHEX1: modhexLen = 1; break;
            case CFG_FIXED_MODHEX2: modhexLen = 2; break;
            case CFG_FIXED_MODHEX:  modhexLen = fixedLen; break;
            default: break;
        }
        modhexLen = std::min(modhexLen, fixedLen);
        keys.encoded(config + kFixed, modhexLen, kModhex);
        keys.encoded(config + kFixed + modhexLen, fixedLen - modhexLen, kHex);
        separateParts();

        char digits[8];
        const size_t count = cfg & CFG_HOTP8 ? 8 : 6;
        const uint32_t counter = target.counter++;
        result = save(record);
        if (result == Result::OK && !hotpDigits(config, counter, digits, count)) result = Result::FAILED;
        for (size_t i = 0; result == Result::OK && i < count; i++) keys.character(digits[i]);
        crypto::wipe(digits, sizeof(digits));
    } else {
        keys.encoded(config + kFixed, config[kFixedSize], kModhex);
        separateParts();
        uint8_t otp[OTP_LEN];
        result = nextOtp(record, slot, nullptr, otp);
        if (result == Result::OK) keys.encoded(otp, sizeof(otp), kModhex);
    }
    if (result != Result::OK) {
        out.count = 0;
        return result;
    }
    keys.separator((tkt & TKT_APPEND_TAB2) != 0, (tkt & TKT_APPEND_DELAY2) != 0);
    if (tkt & TKT_APPEND_CR) keys.put(Key::text('\n'));
    return Result::OK;
}

bool OtpSlots::unreadable() {
    std::lock_guard<std::mutex> lock(mutex_);
    return unreadable_;
}

bool OtpSlots::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    unreadable_ = false;
    if (KeyStore::instance().state() == KeyStore::State::NO_PARTITION) return true;
    const KeyStore::Result result = KeyStore::instance().eraseNamespace(kStoreNs);
    infoValid_ = false;
    std::fill(std::begin(session_), std::end(session_), Session{});
    return result == KeyStore::Result::OK || result == KeyStore::Result::NOT_FOUND;
}

}  // namespace cdc::mod_2fa
