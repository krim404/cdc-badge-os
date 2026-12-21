/**
 * \file SshAuthBlob.h
 * \brief Strict parser of the data an SSH client signs for a publickey login
 *        (RFC 4252 section 7) and the SSH public key blobs of the badge keys
 *        (RFC 4253 section 6.6, RFC 8709, OpenSSH PROTOCOL.u2f).
 *
 * No ESP-IDF dependency; host-tested in test/host/test_ssh_auth_blob.
 */

#pragma once

#include "cdc_core/ISshKeySource.h"

#include <cstddef>
#include <cstdint>

namespace cdc::plugin_manager::ssh {

/// Longest accepted signing data in bytes.
constexpr size_t MSG_MAX = 512;
/// Longest session identifier: a SHA-512 exchange hash.
constexpr size_t SESSION_ID_MAX = 64;
/// Longest user name; every byte is printable ASCII without space.
constexpr size_t USER_MAX = 32;
/// Longest algorithm name.
constexpr size_t ALGO_MAX = 64;
/// Longest public key blob of a badge key.
constexpr size_t PUBKEY_BLOB_MAX = 192;
/// SSH_MSG_USERAUTH_REQUEST (RFC 4250 section 4.1.2).
constexpr uint8_t MSG_USERAUTH_REQUEST = 50;

/// A byte range inside the parsed message.
struct Span {
    const uint8_t* data = nullptr;
    size_t len = 0;
};

/// The fields of a publickey userauth request; spans point into the message.
struct UserauthRequest {
    Span sessionId;
    Span user;
    Span algo;
    Span pubkey;
};

/**
 * \brief Parses `msg` as exactly: string session_id, byte 50, string user,
 *        string "ssh-connection", string "publickey", boolean TRUE (byte 1),
 *        string algorithm, string public key blob; no byte after it.
 * \return false for anything else, for a field above its limit, an empty
 *         field, or a message above MSG_MAX.
 */
[[nodiscard]] bool parseUserauthRequest(const uint8_t* msg, size_t len, UserauthRequest& out);

/// \brief SSH algorithm name of `algo`, as named in the request and the signature.
[[nodiscard]] const char* algoName(core::SshKeyAlgo algo);

/**
 * \brief Writes the SSH public key blob of a badge key.
 * \param key Ed25519 (32-byte key) or P-256 (65-byte 0x04 || X || Y); the sk
 *        algorithms append `key.application`.
 * \return Length written, 0 when the key is malformed or does not fit `cap`.
 */
[[nodiscard]] size_t buildPubkeyBlob(const core::SshKey& key, uint8_t* out, size_t cap);

/// \brief True when the request names exactly `key`: its algorithm name and its public key blob.
[[nodiscard]] bool requestMatchesKey(const UserauthRequest& req, const core::SshKey& key);

/// Characters per line of the confirmation (the InfoView wrap width).
constexpr size_t PROMPT_LINE_CHARS = 44;

/// The display-safe parts of the confirmation.
struct PromptParts {
    const char* keyLabel;     ///< "OpenPGP auth key" or "FIDO2 key"
    const char* application;  ///< FIDO2 application, empty for OpenPGP
    const char* loginAs;      ///< "SSH login as:"
    const char* user;
    const char* pluginLabel;  ///< "Plugin:"
    const char* name;         ///< Plugin name; the id stands in when it is empty
    const char* id;
};

/**
 * \brief Writes the confirmation text: the key (label and application), the
 *        login label, the user, the plugin label and name, the id in
 *        parentheses; one line each, every line cut to PROMPT_LINE_CHARS so
 *        nothing wraps and the key stays on the first line.
 */
void buildPrompt(const PromptParts& parts, char* out, size_t size);

}  // namespace cdc::plugin_manager::ssh
