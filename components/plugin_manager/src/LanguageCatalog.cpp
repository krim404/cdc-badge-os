#include "plugin_manager/LanguageCatalog.h"
#include "cdc_keyboard/KeyMap.h"
#include "cdc_ui/LanguageCode.h"
#include "cdc_log.h"

#include "cJSON.h"

namespace cdc::plugin_manager::shop {

namespace {

constexpr const char* TAG = "LANG_DL";
/// Language whose strings are compiled in and never downloaded.
constexpr const char* kEnglish = "en";
constexpr FileKeys kFileKeys{"file", "sha256", "size"};
constexpr FileKeys kKbdKeys{"kbd", "kbd_sha256", "kbd_size"};

/// Reads one catalog entry; false if it is not a valid entry.
bool parseEntry(const cJSON* item, const std::string& base, LanguageEntry& out)
{
    if (!cJSON_IsObject(item)) return false;
    const cJSON* code = cJSON_GetObjectItemCaseSensitive(item, "code");
    if (!cJSON_IsString(code) || !ui::isValidLanguageCode(code->valuestring)) return false;
    out.code = code->valuestring;
    if (out.code == kEnglish) return false;
    const cJSON* name = cJSON_GetObjectItemCaseSensitive(item, "name");
    out.name = cJSON_IsString(name) && name->valuestring && *name->valuestring ? name->valuestring : out.code;
    if (!parseCatalogFile(item, kKbdKeys, base, out.kbd) || out.kbd.size > keyboard::kMaxKeyMapBytes) {
        LOG_W(TAG, "catalog entry %s: keyboard map dropped: invalid", out.code.c_str());
        out.kbd = CatalogFile{};
    }
    return parseCatalogFile(item, kFileKeys, base, out.file) && out.file.present() &&
           out.file.size <= static_cast<uint32_t>(ui::kMaxLanguageFileBytes);
}

}  // namespace

std::string languageSource(const char* base, const char* version)
{
    std::string source = base;
    if (source.empty() || source.back() != '/') source += '/';
    return source + version + '/';
}

bool parseLanguageCatalog(const char* json, size_t len, const std::string& url,
                          std::vector<LanguageEntry>& out)
{
    out.clear();
    return forEachCatalogItem(json, len, "languages", [&](const cJSON* item) {
        LanguageEntry entry;
        if (!parseEntry(item, url, entry)) {
            LOG_W(TAG, "catalog entry skipped: invalid");
            return;
        }
        if (findLanguage(out, entry.code)) {
            LOG_W(TAG, "catalog entry %s skipped: listed twice", entry.code.c_str());
            return;
        }
        out.push_back(std::move(entry));
    });
}

const LanguageEntry* findLanguage(const std::vector<LanguageEntry>& entries, const std::string& code)
{
    for (const auto& e : entries) {
        if (e.code == code) return &e;
    }
    return nullptr;
}

}  // namespace cdc::plugin_manager::shop
