#include "SshAuthBlob.h"

#include <cstdio>
#include <cstring>

namespace cdc::plugin_manager::ssh {

namespace {

constexpr char SERVICE[] = "ssh-connection";
constexpr char METHOD[] = "publickey";
constexpr char CURVE_P256[] = "nistp256";
constexpr uint8_t BOOL_TRUE = 1;
constexpr size_t ED25519_PUB_LEN = 32;
constexpr size_t P256_PUB_LEN = 65;
constexpr uint8_t P256_UNCOMPRESSED = 0x04;

/// Sequential reader of SSH wire types (RFC 4251 section 5).
class Reader {
public:
    Reader(const uint8_t* data, size_t len) : data_(data), len_(len) {}

    bool byte(uint8_t& out)
    {
        if (pos_ >= len_) return false;
        out = data_[pos_++];
        return true;
    }

    /// A string of 1 to `max` bytes.
    bool string(Span& out, size_t max)
    {
        if (len_ - pos_ < 4) return false;
        const uint32_t n = (static_cast<uint32_t>(data_[pos_]) << 24) |
                           (static_cast<uint32_t>(data_[pos_ + 1]) << 16) |
                           (static_cast<uint32_t>(data_[pos_ + 2]) << 8) |
                           static_cast<uint32_t>(data_[pos_ + 3]);
        pos_ += 4;
        if (n == 0 || n > max || n > len_ - pos_) return false;
        out = {data_ + pos_, n};
        pos_ += n;
        return true;
    }

    bool atEnd() const { return pos_ == len_; }

private:
    const uint8_t* data_;
    size_t len_;
    size_t pos_ = 0;
};

bool spanIs(const Span& s, const char* text)
{
    const size_t n = std::strlen(text);
    return s.len == n && std::memcmp(s.data, text, n) == 0;
}

bool printableName(const Span& s)
{
    for (size_t i = 0; i < s.len; ++i) {
        if (s.data[i] < 0x21 || s.data[i] > 0x7E) return false;
    }
    return true;
}

/// Appends SSH strings to a bounded buffer; any overflow makes ok() false.
class Writer {
public:
    Writer(uint8_t* out, size_t cap) : out_(out), cap_(cap) {}

    void string(const void* data, size_t n)
    {
        if (!ok_ || cap_ - pos_ < 4 || cap_ - pos_ - 4 < n) {
            ok_ = false;
            return;
        }
        out_[pos_++] = static_cast<uint8_t>(n >> 24);
        out_[pos_++] = static_cast<uint8_t>(n >> 16);
        out_[pos_++] = static_cast<uint8_t>(n >> 8);
        out_[pos_++] = static_cast<uint8_t>(n);
        std::memcpy(out_ + pos_, data, n);
        pos_ += n;
    }

    void string(const char* text) { string(text, std::strlen(text)); }

    size_t result() const { return ok_ ? pos_ : 0; }

private:
    uint8_t* out_;
    size_t cap_;
    size_t pos_ = 0;
    bool ok_ = true;
};

}  // namespace

bool parseUserauthRequest(const uint8_t* msg, size_t len, UserauthRequest& out)
{
    if (!msg || len == 0 || len > MSG_MAX) return false;
    Reader r(msg, len);
    uint8_t type = 0;
    uint8_t flag = 0;
    Span service;
    Span method;
    UserauthRequest req;
    if (!r.string(req.sessionId, SESSION_ID_MAX) || !r.byte(type) || type != MSG_USERAUTH_REQUEST ||
        !r.string(req.user, USER_MAX) || !printableName(req.user) ||
        !r.string(service, sizeof(SERVICE) - 1) || !spanIs(service, SERVICE) ||
        !r.string(method, sizeof(METHOD) - 1) || !spanIs(method, METHOD) ||
        !r.byte(flag) || flag != BOOL_TRUE ||
        !r.string(req.algo, ALGO_MAX) || !r.string(req.pubkey, PUBKEY_BLOB_MAX) || !r.atEnd()) {
        return false;
    }
    out = req;
    return true;
}

const char* algoName(core::SshKeyAlgo algo)
{
    switch (algo) {
        case core::SshKeyAlgo::ED25519:    return "ssh-ed25519";
        case core::SshKeyAlgo::SK_ED25519: return "sk-ssh-ed25519@openssh.com";
        case core::SshKeyAlgo::SK_P256:    return "sk-ecdsa-sha2-nistp256@openssh.com";
    }
    return "";
}

size_t buildPubkeyBlob(const core::SshKey& key, uint8_t* out, size_t cap)
{
    const size_t appLen = strnlen(key.application, sizeof(key.application));
    if (appLen == sizeof(key.application)) return 0;
    Writer w(out, cap);
    w.string(algoName(key.algo));
    switch (key.algo) {
        case core::SshKeyAlgo::ED25519:
            if (key.pubLen != ED25519_PUB_LEN) return 0;
            w.string(key.pub, key.pubLen);
            break;
        case core::SshKeyAlgo::SK_ED25519:
            if (key.pubLen != ED25519_PUB_LEN || appLen == 0) return 0;
            w.string(key.pub, key.pubLen);
            w.string(key.application, appLen);
            break;
        case core::SshKeyAlgo::SK_P256:
            if (key.pubLen != P256_PUB_LEN || key.pub[0] != P256_UNCOMPRESSED || appLen == 0) return 0;
            w.string(CURVE_P256);
            w.string(key.pub, key.pubLen);
            w.string(key.application, appLen);
            break;
        default:
            return 0;
    }
    return w.result();
}

bool requestMatchesKey(const UserauthRequest& req, const core::SshKey& key)
{
    uint8_t blob[PUBKEY_BLOB_MAX];
    const size_t n = buildPubkeyBlob(key, blob, sizeof(blob));
    return n != 0 && spanIs(req.algo, algoName(key.algo)) && req.pubkey.len == n &&
           std::memcmp(req.pubkey.data, blob, n) == 0;
}

namespace {

/// Appends "label value" (or "value" without label) cut to PROMPT_LINE_CHARS, and a newline.
void appendLine(char* out, size_t size, const char* label, const char* value)
{
    const size_t used = std::strlen(out);
    if (used + 1 >= size) return;
    const size_t labelLen = label[0] != '\0' ? std::strlen(label) + 1 : 0;
    const size_t room = PROMPT_LINE_CHARS > labelLen ? PROMPT_LINE_CHARS - labelLen : 0;
    const size_t valueLen = strnlen(value, room);
    std::snprintf(out + used, size - used, "%.*s%s%.*s\n", static_cast<int>(PROMPT_LINE_CHARS),
                  label, labelLen ? " " : "", static_cast<int>(valueLen), value);
}

}  // namespace

void buildPrompt(const PromptParts& parts, char* out, size_t size)
{
    if (!out || size == 0) return;
    out[0] = '\0';
    char idLine[PROMPT_LINE_CHARS + 1];
    std::snprintf(idLine, sizeof(idLine), "(%.*s)", static_cast<int>(PROMPT_LINE_CHARS - 2), parts.id);
    appendLine(out, size, parts.application[0] != '\0' ? parts.keyLabel : "",
               parts.application[0] != '\0' ? parts.application : parts.keyLabel);
    appendLine(out, size, "", parts.loginAs);
    appendLine(out, size, "", parts.user);
    appendLine(out, size, parts.pluginLabel, parts.name[0] != '\0' ? parts.name : parts.id);
    appendLine(out, size, "", idLine);
}

}  // namespace cdc::plugin_manager::ssh
