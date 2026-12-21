#pragma once

#include <cstddef>
#include <cstdint>

namespace cdc::core {

/** \brief Algorithm of an SSH login key. */
enum class SshKeyAlgo : uint8_t {
    ED25519,     ///< ssh-ed25519
    SK_ED25519,  ///< sk-ssh-ed25519@openssh.com (FIDO2)
    SK_P256,     ///< sk-ecdsa-sha2-nistp256@openssh.com (FIDO2)
};

/** \brief One existing badge key usable for an SSH login. Public data only. */
struct SshKey {
    static constexpr size_t PUB_MAX = 65;
    static constexpr size_t APP_MAX = 64;

    SshKeyAlgo algo = SshKeyAlgo::ED25519;
    uint8_t pubLen = 0;             ///< 32 (Ed25519) or 65 (P-256: 0x04 || X || Y)
    uint8_t pub[PUB_MAX] = {};
    char application[APP_MAX] = {}; ///< FIDO2 rpId ("ssh:..."), NUL-terminated; empty otherwise
    uint8_t handle = 0;             ///< Key reference inside its source
    bool pinRequired = false;       ///< Signing needs the PIN of the source
    bool pinBlocked = false;        ///< That PIN has no attempt left
};

/** \brief Signature of an SSH login. */
struct SshSignature {
    uint8_t sig[64] = {};  ///< Ed25519 signature, or ECDSA P-256 r || s (32 bytes each)
    uint8_t flags = 0;     ///< FIDO2 authenticator data flags; 0 for other sources
    uint32_t counter = 0;  ///< FIDO2 signature counter; 0 for other sources
};

/** \brief Outcome of ISshKeySource::sshSign(). */
enum class SshSignStatus : uint8_t {
    OK,
    WRONG_PIN,    ///< PIN wrong, attempts are left
    PIN_BLOCKED,  ///< No PIN attempt left
    FAILED,       ///< Key gone or changed, or the signature failed
};

/**
 * \brief Gives the plugin host read-only use of the existing keys of a module
 *        for SSH login signatures.
 *
 * The module that owns the keys provides it via
 * `ServiceRegistry::provide(ServiceType::SSH_KEY_GPG / SSH_KEY_FIDO2, ...)`.
 * It never creates, imports, copies or changes a key. The caller has parsed
 * the message as an SSH publickey userauth request for exactly this key and
 * has asked the badge user; the source checks the PIN through the module's
 * own retry counter.
 */
class ISshKeySource {
public:
    virtual ~ISshKeySource() = default;

    /**
     * \brief Lists the keys of the source usable for an SSH login, from a
     *        cache the source refreshes when its keys change. Does not wait
     *        for a smart-card command (OpenPGP state lock); may wait briefly
     *        for a lock that one storage or PIN store operation holds (FIDO2
     *        credential store, PinManager).
     * \param out Receives up to `cap` keys.
     * \param count Receives the number of keys written.
     * \return false while the source is busy; `count` is then 0.
     */
    virtual bool sshKeys(SshKey* out, size_t cap, size_t& count) = 0;

    /**
     * \brief True while a USB host request of the source waits for the badge
     *        user (FIDO2 user presence, OpenPGP touch). Safe from any task.
     */
    virtual bool usbRequestPending() = 0;

    /**
     * \brief Signs an SSH userauth request with a key from sshKeys().
     * \param key The key as listed; FAILED when it no longer matches.
     * \param pin The PIN typed on the badge keypad when `key.pinRequired`,
     *        else nullptr.
     * \param msg The checked SSH userauth request.
     * \param len Length of `msg`.
     * \param out Receives the signature on OK.
     * \param retriesLeft Receives the PIN attempts left after WRONG_PIN.
     */
    virtual SshSignStatus sshSign(const SshKey& key, const char* pin, const uint8_t* msg,
                                  size_t len, SshSignature& out, uint8_t& retriesLeft) = 0;
};

}  // namespace cdc::core
