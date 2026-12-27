/**
 * \file ShopCatalog.h
 * \brief Plugin shop catalog: the shop source, the catalog URL it maps to, the
 *        catalog entries, and the size and SHA-256 check of a downloaded file.
 *
 * A shop source is the https base URL of a site laid out like the web
 * installer of krim404/cdc-badge-plugins, e.g.
 * `https://krim404.github.io/cdc-badge-plugins/`. Its catalog is
 * `catalog.json` in that folder. A file URL in the catalog is an absolute
 * `https://` URL, a path from the root of the catalog's host (`/...`) or a
 * path relative to the catalog's folder (`./dist/<id>.wasm`); a relative path
 * must not contain `..`.
 *
 * Catalog format (tools/generate_catalog.py of the plugin repo): an object
 * with the array `plugins`; each entry has `id`, `version`, `name`,
 * `description`, `host_api_level_min` (as in the manifest, HostApiLevel.h)
 * and, per file kind `meta`, `wasm` and the optional `lang`,
 * `<kind>_url`, `<kind>_sha256` (64 hex digits) and `<kind>_size` (bytes).
 */

#pragma once

#include "plugin_manager/HostApiLevel.h"

#include "cdc_core/Crypto.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct cJSON;

namespace cdc::plugin_manager::shop {

/// Bytes of a SHA-256 digest.
inline constexpr size_t kSha256Bytes = 32;
/// Longest shop source URL.
inline constexpr size_t kSourceMaxLen = 200;
/// Largest catalog the badge reads.
inline constexpr size_t kCatalogMaxBytes = 64u * 1024u;

/// Files of a catalog entry, in download and install order.
enum class FileKind : uint8_t { Meta, Wasm, Lang, Count };

/// \return "meta", "wasm" or "lang".
const char* fileKindName(FileKind kind);

/// One file of a catalog entry.
struct CatalogFile {
    std::string url;                               ///< Absolute https URL; empty when absent.
    std::array<uint8_t, kSha256Bytes> sha256{};    ///< Expected digest.
    uint32_t size = 0;                             ///< Expected size in bytes, > 0.

    bool present() const { return !url.empty(); }
};

/// One plugin of the catalog. Texts are UTF-8.
struct CatalogEntry {
    std::string id;           ///< Valid plugin id (PluginId.h).
    std::string version;
    std::string name;         ///< `id` when the catalog gives none.
    std::string description;
    HostApiLevel apiLevel;    ///< `host_api_level_min`.
    std::array<CatalogFile, static_cast<size_t>(FileKind::Count)> files;  ///< Meta and wasm present.

    const CatalogFile& file(FileKind kind) const { return files[static_cast<size_t>(kind)]; }
    /// \return Sum of the sizes of the present files.
    uint64_t totalSize() const;
};

/// Keys of the URL, SHA-256 and size fields of one file in a catalog entry.
struct FileKeys {
    const char* url;
    const char* sha256;
    const char* size;
};

/**
 * \brief Reads one file of a catalog entry: the URL (resolved against
 *        \p base with resolveUrl()), the SHA-256 (64 hex digits) and the size
 *        (bytes, > 0).
 * \return false if any of the three is missing or invalid; true without a
 *         file when none of them is present.
 */
bool parseCatalogFile(const cJSON* obj, const FileKeys& keys, const std::string& base, CatalogFile& out);

/**
 * \brief Checks a shop source: an `https://` URL with a host, up to
 *        kSourceMaxLen characters of printable ASCII without space, `?`, `#`
 *        and `..` segments.
 */
bool isValidSource(const char* source);

/**
 * \brief Catalog URL of a shop source.
 * \return \p source, a `/` unless it ends with one, then `catalog.json`; an
 *         empty string for an invalid source.
 */
std::string catalogUrl(const char* source);

/**
 * \brief Resolves a file URL of the catalog against the catalog URL.
 * \param base Absolute https URL of the catalog.
 * \param ref Absolute https URL, host-root path or relative path.
 * \param out Receives the absolute https URL.
 * \return false for another scheme (plain http included), a protocol-relative
 *         URL, a relative path with `..`, a space or control character, or an
 *         invalid \p base.
 */
bool resolveUrl(const std::string& base, const char* ref, std::string& out);

/**
 * \brief Walks the items of the array \p arrayKey of a catalog object.
 * \param json Catalog text, need not be NUL-terminated.
 * \param len Length of \p json, at most kCatalogMaxBytes.
 * \return false when the text is too large, nested too deep, not JSON or not
 *         an object with that array.
 */
bool forEachCatalogItem(const char* json, size_t len, const char* arrayKey,
                        const std::function<void(const cJSON*)>& onItem);

/**
 * \brief Parses a catalog. Entries with an invalid id, a missing or invalid
 *        `host_api_level_min`, a missing meta or wasm file, an invalid file
 *        field or an id seen before are skipped.
 * \param json Catalog text, need not be NUL-terminated.
 * \param len Length of \p json, at most kCatalogMaxBytes.
 * \param url Catalog URL the file URLs resolve against.
 * \param out Receives the entries in catalog order.
 * \return false when the text is not a catalog object with a `plugins` array.
 */
bool parseCatalog(const char* json, size_t len, const std::string& url,
                  std::vector<CatalogEntry>& out);

/// \return The entry of plugin \p id, or nullptr.
const CatalogEntry* findEntry(const std::vector<CatalogEntry>& entries, const std::string& id);

/// State of a catalog plugin on the badge.
enum class InstallState : uint8_t { NotInstalled, Installed, UpdateAvailable };

/**
 * \param installedVersion Version of the installed plugin, nullptr if none.
 * \param catalogVersion Version in the catalog.
 * \return UpdateAvailable when the catalog version is newer (compareVersions).
 */
InstallState installState(const char* installedVersion, const char* catalogVersion);

/**
 * \brief Streaming check of a downloaded file against its catalog size and
 *        SHA-256.
 */
class FileVerifier {
public:
    enum class Result : uint8_t { Ok, SizeMismatch, HashMismatch };

    explicit FileVerifier(const CatalogFile& file);
    FileVerifier(const FileVerifier&) = delete;
    FileVerifier& operator=(const FileVerifier&) = delete;

    /**
     * \brief Hashes the next bytes of the file; finish() reports a hash error.
     * \return false once the file is longer than its catalog size.
     */
    bool update(const uint8_t* data, size_t len);

    /// \return Bytes received so far.
    uint32_t received() const { return received_; }

    /// \brief Ends the file: checks its size, then its digest.
    Result finish();

private:
    const CatalogFile& file_;
    crypto::Hasher hasher_{crypto::Hash::Sha256};
    uint32_t received_ = 0;
};

}  // namespace cdc::plugin_manager::shop
