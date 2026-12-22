#include "plugin_manager/ShopCatalog.h"
#include "plugin_manager/PluginId.h"
#include "HexUtil.h"
#include "cdc_core/JsonScan.h"
#include "cdc_core/VersionCompare.h"
#include "cdc_log.h"

#include "cJSON.h"

#include <cstring>
#include <functional>

namespace cdc::plugin_manager::shop {

namespace {

constexpr const char* TAG = "PLG_SHOP";
constexpr const char* kHttpsScheme = "https://";
constexpr const char* kCatalogFile = "catalog.json";
constexpr const char* kCurrentDir = "./";
constexpr const char* kParentDir = "..";
/// First and last printable, non-space ASCII character allowed in a URL.
constexpr char kUrlCharFirst = '!';
constexpr char kUrlCharLast = '~';

/// File kind names, which are also the catalog key prefixes, in FileKind order.
constexpr const char* kFileKindNames[] = {"meta", "wasm", "lang"};
static_assert(sizeof(kFileKindNames) / sizeof(kFileKindNames[0]) ==
              static_cast<size_t>(FileKind::Count));

bool startsWith(const char* s, const char* prefix)
{
    return std::strncmp(s, prefix, std::strlen(prefix)) == 0;
}

/// True if every character is printable ASCII other than space.
bool isUrlText(const char* s)
{
    for (; *s; ++s) {
        if (*s < kUrlCharFirst || *s > kUrlCharLast) return false;
    }
    return true;
}

/// True if \p path has a ".." segment.
bool hasParentSegment(const char* path)
{
    const size_t parentLen = std::strlen(kParentDir);
    for (const char* seg = path; *seg;) {
        const char* end = std::strchr(seg, '/');
        const size_t len = end ? static_cast<size_t>(end - seg) : std::strlen(seg);
        if (len == parentLen && std::strncmp(seg, kParentDir, parentLen) == 0) return true;
        if (!end) break;
        seg = end + 1;
    }
    return false;
}

/// Reads string field \p key of \p obj into \p out; false if absent or not a string.
bool stringField(const cJSON* obj, const char* key, std::string& out)
{
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsString(item) || !item->valuestring) return false;
    out = item->valuestring;
    return true;
}

/// Decodes 2 * kSha256Bytes hex digits.
bool parseSha256(const std::string& hex, std::array<uint8_t, kSha256Bytes>& out)
{
    if (hex.size() != 2 * kSha256Bytes) return false;
    for (size_t i = 0; i < kSha256Bytes; ++i) {
        const int hi = hex_val(hex[2 * i]);
        const int lo = hex_val(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

/// Reads one catalog entry; false if it is not a valid entry.
bool parseEntry(const cJSON* item, const std::string& base, CatalogEntry& out)
{
    if (!cJSON_IsObject(item)) return false;
    if (!stringField(item, "id", out.id) || !isValidPluginId(out.id.c_str())) return false;
    if (!stringField(item, "version", out.version) || out.version.empty()) return false;
    if (!stringField(item, "name", out.name) || out.name.empty()) out.name = out.id;
    if (!stringField(item, "description", out.description)) out.description.clear();
    std::string apiLevel;
    if (!stringField(item, "host_api_level_min", apiLevel) || !parseHostApiLevel(apiLevel.c_str(), out.apiLevel)) {
        return false;
    }
    for (size_t k = 0; k < static_cast<size_t>(FileKind::Count); ++k) {
        const std::string prefix = std::string(fileKindName(static_cast<FileKind>(k))) + "_";
        const std::string url = prefix + "url";
        const std::string sha256 = prefix + "sha256";
        const std::string size = prefix + "size";
        const FileKeys keys{url.c_str(), sha256.c_str(), size.c_str()};
        if (!parseCatalogFile(item, keys, base, out.files[k])) return false;
    }
    return out.file(FileKind::Meta).present() && out.file(FileKind::Wasm).present();
}

}  // namespace

const char* fileKindName(FileKind kind)
{
    const size_t k = static_cast<size_t>(kind);
    return k < static_cast<size_t>(FileKind::Count) ? kFileKindNames[k] : "";
}

uint64_t CatalogEntry::totalSize() const
{
    uint64_t total = 0;
    for (const auto& f : files) {
        if (f.present()) total += f.size;
    }
    return total;
}

bool parseCatalogFile(const cJSON* obj, const FileKeys& keys, const std::string& base, CatalogFile& out)
{
    std::string url;
    if (!stringField(obj, keys.url, url)) {
        return !cJSON_HasObjectItem(obj, keys.url) && !cJSON_HasObjectItem(obj, keys.sha256) &&
               !cJSON_HasObjectItem(obj, keys.size);
    }
    std::string hex;
    if (!stringField(obj, keys.sha256, hex) || !parseSha256(hex, out.sha256)) return false;
    const cJSON* size = cJSON_GetObjectItemCaseSensitive(obj, keys.size);
    if (!cJSON_IsNumber(size) || size->valuedouble < 1 || size->valuedouble > UINT32_MAX ||
        size->valuedouble != static_cast<double>(static_cast<uint32_t>(size->valuedouble))) {
        return false;
    }
    out.size = static_cast<uint32_t>(size->valuedouble);
    return resolveUrl(base, url.c_str(), out.url);
}

bool isValidSource(const char* source)
{
    if (!source || std::strlen(source) > kSourceMaxLen) return false;
    if (!startsWith(source, kHttpsScheme) || !isUrlText(source)) return false;
    const char* host = source + std::strlen(kHttpsScheme);
    if (*host == '\0' || *host == '/') return false;
    if (std::strpbrk(host, "?#")) return false;
    const char* path = std::strchr(host, '/');
    return !path || !hasParentSegment(path + 1);
}

std::string catalogUrl(const char* source)
{
    if (!isValidSource(source)) return {};
    std::string url = source;
    if (url.back() != '/') url += '/';
    url += kCatalogFile;
    return url;
}

bool resolveUrl(const std::string& base, const char* ref, std::string& out)
{
    if (!ref || !*ref || !isUrlText(ref)) return false;
    const size_t schemeLen = std::strlen(kHttpsScheme);
    if (base.compare(0, schemeLen, kHttpsScheme) != 0) return false;
    if (startsWith(ref, kHttpsScheme)) {
        if (!ref[schemeLen]) return false;
        out = ref;
        return true;
    }
    if (startsWith(ref, "//")) return false;
    const char* colon = std::strchr(ref, ':');
    const char* slash = std::strchr(ref, '/');
    if (colon && (!slash || colon < slash)) return false;  // another scheme

    const size_t hostEnd = base.find('/', schemeLen);
    if (hostEnd == std::string::npos || hostEnd == schemeLen) return false;
    if (ref[0] == '/') {
        if (hasParentSegment(ref + 1)) return false;
        out = base.substr(0, hostEnd) + ref;
        return true;
    }
    while (startsWith(ref, kCurrentDir)) ref += std::strlen(kCurrentDir);
    if (!*ref || hasParentSegment(ref)) return false;
    out = base.substr(0, base.rfind('/') + 1) + ref;
    return true;
}

bool forEachCatalogItem(const char* json, size_t len, const char* arrayKey,
                        const std::function<void(const cJSON*)>& onItem)
{
    if (!json || len > kCatalogMaxBytes || !cdc::core::jsonDepthWithinLimit(json, len)) {
        LOG_E(TAG, "catalog too large or nested too deep");
        return false;
    }
    cJSON* root = cJSON_ParseWithLength(json, len);
    if (!root) {
        LOG_E(TAG, "catalog is not JSON");
        return false;
    }
    const cJSON* items = cJSON_GetObjectItemCaseSensitive(root, arrayKey);
    const bool ok = cJSON_IsObject(root) && cJSON_IsArray(items);
    if (ok) {
        const cJSON* item = nullptr;
        cJSON_ArrayForEach(item, items) onItem(item);
    } else {
        LOG_E(TAG, "catalog has no %s array", arrayKey);
    }
    cJSON_Delete(root);
    return ok;
}

bool parseCatalog(const char* json, size_t len, const std::string& url,
                  std::vector<CatalogEntry>& out)
{
    out.clear();
    return forEachCatalogItem(json, len, "plugins", [&](const cJSON* item) {
        CatalogEntry entry;
        if (!parseEntry(item, url, entry)) {
            LOG_W(TAG, "catalog entry skipped: invalid");
            return;
        }
        if (findEntry(out, entry.id)) {
            LOG_W(TAG, "catalog entry %s skipped: listed twice", entry.id.c_str());
            return;
        }
        out.push_back(std::move(entry));
    });
}

const CatalogEntry* findEntry(const std::vector<CatalogEntry>& entries, const std::string& id)
{
    for (const auto& e : entries) {
        if (e.id == id) return &e;
    }
    return nullptr;
}

InstallState installState(const char* installedVersion, const char* catalogVersion)
{
    if (!installedVersion) return InstallState::NotInstalled;
    return cdc::core::compareVersions(catalogVersion, installedVersion) > 0
               ? InstallState::UpdateAvailable
               : InstallState::Installed;
}

FileVerifier::FileVerifier(const CatalogFile& file) : file_(file)
{
    mbedtls_sha256_init(&ctx_);
    mbedtls_sha256_starts(&ctx_, 0);
}

FileVerifier::~FileVerifier()
{
    mbedtls_sha256_free(&ctx_);
}

bool FileVerifier::update(const uint8_t* data, size_t len)
{
    if (len > file_.size - received_) return false;
    received_ += static_cast<uint32_t>(len);
    return mbedtls_sha256_update(&ctx_, data, len) == 0;
}

FileVerifier::Result FileVerifier::finish()
{
    if (received_ != file_.size) return Result::SizeMismatch;
    std::array<uint8_t, kSha256Bytes> digest{};
    if (mbedtls_sha256_finish(&ctx_, digest.data()) != 0) return Result::HashMismatch;
    return digest == file_.sha256 ? Result::Ok : Result::HashMismatch;
}

}  // namespace cdc::plugin_manager::shop
