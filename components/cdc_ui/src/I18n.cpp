/**
 * \file I18n.cpp
 * \brief Translation lookup with English fallback in rodata, translations
 *        compiled into the firmware and overlay translations loaded at
 *        runtime from a JSON file on the plugins FAT.
 */

#include "cdc_ui/I18n.h"
#include "BuiltinLanguages.h"
#include "SecurityTexts.h"

#include "cdc_core/Raii.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/JsonScan.h"
#include "cdc_core/StringUtils.h"
#include "cdc_ui/LanguageCode.h"
#include "cdc_ui/PsramCjson.h"
#include "cdc_log.h"

#include "cJSON.h"
#include "esp_err.h"
#include "nvs.h"
#include "nvs_flash.h"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace cdc::ui {

static const char* TAG = "I18n";

namespace {

constexpr const char* NVS_NAMESPACE = "i18n";
constexpr const char* NVS_KEY_LANG_CODE = "langc";

#include "CoreStrings.inc"

constexpr std::size_t kCoreCount =
    sizeof(kCoreStrings) / sizeof(kCoreStrings[0]);

/// Suffix of the files in OVERLAY_DIR.
constexpr const char* OVERLAY_SUFFIX = ".json";

bool keyLess(const char* a, const char* b)
{
    return std::strcmp(a, b) < 0;
}

/// Calls fn(key, value) for every string member of a flat JSON object.
template <typename Fn>
void forEachString(const cJSON* root, Fn fn)
{
    if (!root) return;
    for (const cJSON* e = root->child; e; e = e->next) {
        if (cJSON_IsString(e) && e->string && e->valuestring) fn(e->string, e->valuestring);
    }
}

/// Reads the `core.lang_name` endonym of a language file into name (CP437);
/// leaves name unchanged when the file has none or one over MAX_LANG_NAME_BYTES.
void readLangName(const char* json, std::size_t size, std::string& name)
{
    const cdc::core::JsonSpan v = cdc::core::findTopLevelString(json, size, "core.lang_name");
    if (v.size > I18n::MAX_LANG_NAME_BYTES) return;
    PsramCjsonScope cjson_psram;
    if (cJSON* nm = v.data ? cJSON_ParseWithLength(v.data, v.size) : nullptr) {
        if (cJSON_IsString(nm) && nm->valuestring && *nm->valuestring) {
            name = cdc::core::cp437::fromUtf8(nm->valuestring);
        }
        cJSON_Delete(nm);
    }
}

}  // namespace

I18n::I18n() = default;

I18n& I18n::instance()
{
    static I18n s;
    return s;
}

void I18n::registerCoreEnglishTable()
{
    registerEnglishTable(kCoreStrings, kCoreCount);
}

bool I18n::init()
{
    registerCoreEnglishTable();
    loadLanguageFromNvs();
    LOG_I(TAG, "I18n initialized, lang=%s, core=%u entries",
          currentLang_.c_str(), static_cast<unsigned>(kCoreCount));
    return true;
}

void I18n::registerEnglishTable(const I18nEntry* entries, std::size_t count)
{
    if (!entries || count == 0) return;
    en_.reserve(en_.size() + count);
    en_.insert(en_.end(), entries, entries + count);
    enSorted_ = false;
    for (std::size_t i = 0; i < count; ++i) {
        OverlayRef* ref = overlayRef(entries[i].key);
        if (ref && ref->value && !cdc::core::sameConversions(entries[i].en, ref->value)) {
            LOG_W(TAG, "%s: conversions differ from English, translation dropped", ref->key);
            ref->value = nullptr;
        }
    }
}

bool I18n::conversionsMatch(const char* key, const char* value) const
{
    const char* en = enLookup(key);
    if (!en || cdc::core::sameConversions(en, value)) return true;
    LOG_W(TAG, "%s: conversions differ from English, translation dropped", key);
    return false;
}

bool I18n::sortIfNeeded() const
{
    if (enSorted_) return true;
    std::sort(en_.begin(), en_.end(),
              [](const I18nEntry& a, const I18nEntry& b) {
                  return std::strcmp(a.key, b.key) < 0;
              });
    enSorted_ = true;
    return true;
}

const char* I18n::enLookup(const char* key) const
{
    sortIfNeeded();
    I18nEntry probe{key, nullptr};
    auto it = std::lower_bound(en_.begin(), en_.end(), probe,
                                [](const I18nEntry& a, const I18nEntry& b) {
                                    return std::strcmp(a.key, b.key) < 0;
                                });
    if (it != en_.end() && std::strcmp(it->key, key) == 0) return it->en;
    return nullptr;
}

I18n::OverlayRef* I18n::overlayRef(const char* key) const
{
    const Overlay* overlay = activeOverlay_.load(std::memory_order_acquire);
    if (!overlay) return nullptr;
    OverlayRef* base = overlay->refs.get();
    std::size_t lo = 0, hi = overlay->count;
    while (lo < hi) {
        std::size_t mid = lo + (hi - lo) / 2;
        int c = std::strcmp(base[mid].key, key);
        if (c == 0) return &base[mid];
        if (c < 0) lo = mid + 1; else hi = mid;
    }
    return nullptr;
}

const char* I18n::overlayLookup(const char* key) const
{
    const OverlayRef* ref = overlayRef(key);
    return ref ? ref->value : nullptr;
}

const char* I18n::overlayTr(const char* key) const
{
    return key ? overlayLookup(key) : nullptr;
}

const char* I18n::tr(const char* key) const
{
    if (!key) return "";
    if (const char* s = overlayLookup(key)) return s;
    if (const char* s = enLookup(key)) return s;
    static thread_local char missing[64];
    std::snprintf(missing, sizeof(missing), "?%s", key);
    return missing;
}

bool I18n::setLanguageCode(const char* code)
{
    std::string newLang = (code && *code) ? code : "en";
    if (!isValidLanguageCode(newLang.c_str())) {
        LOG_W(TAG, "Language code rejected");
        return false;
    }
    if (newLang == currentLang_) return true;
    currentLang_ = std::move(newLang);

    if (currentLang_ == "en") {
        activateOverlay(nullptr);
    } else {
        loadActiveOverlayFile();
    }
    if (onChanged_) onChanged_();

    saveLanguageToNvs();
    LOG_I(TAG, "Language changed to %s", currentLang_.c_str());
    return true;
}

bool I18n::activateLanguage(const char* code)
{
    if (!isValidLanguageCode(code)) {
        LOG_W(TAG, "Language code rejected");
        return false;
    }
    if (currentLang_ != code) {
        currentLang_ = code;
        saveLanguageToNvs();
    }
    return loadOverlay();
}

std::string I18n::overlayPath(const char* prefix, const std::string& code)
{
    return std::string(OVERLAY_DIR) + "/" + prefix + code + OVERLAY_SUFFIX;
}

std::vector<std::string> I18n::overlayCodes(const char* prefix)
{
    std::vector<std::string> codes;
    const size_t prefixLen = std::strlen(prefix);
    const size_t suffixLen = std::strlen(OVERLAY_SUFFIX);
    DIR* dir = opendir(OVERLAY_DIR);
    if (!dir) return codes;
    while (codes.size() < MAX_OVERLAY_FILES) {
        const dirent* ent = readdir(dir);
        if (!ent) break;
        const std::string name = ent->d_name;
        if (name.size() <= prefixLen + suffixLen || name.compare(0, prefixLen, prefix) != 0 ||
            name.compare(name.size() - suffixLen, suffixLen, OVERLAY_SUFFIX) != 0) {
            continue;
        }
        std::string code = name.substr(prefixLen, name.size() - prefixLen - suffixLen);
        if (isValidLanguageCode(code.c_str())) codes.push_back(std::move(code));
    }
    closedir(dir);
    return codes;
}

void I18n::scanAvailableLanguages()
{
    overlayLangs_.clear();
    for (std::string& code : overlayCodes(LANGUAGE_FILE_PREFIX)) {
        if (code == "en") continue;   // English is in-code
        // Default the display name to the code, then look up only the file's
        // own `core.lang_name` endonym.
        OverlayLanguage lang{code, code};
        std::string text;
        if (cdc::core::readFile(overlayPath(LANGUAGE_FILE_PREFIX, code).c_str(), kMaxLanguageFileBytes, text)) {
            readLangName(text.data(), text.size(), lang.name);
        }
        overlayLangs_.push_back(std::move(lang));
    }

    for (const auto& builtin : BUILTIN_LANGUAGES) {
        const bool listed = std::any_of(overlayLangs_.begin(), overlayLangs_.end(),
                                        [&](const OverlayLanguage& l) { return l.code == builtin.code; });
        if (listed) continue;
        OverlayLanguage lang{builtin.code, builtin.code};
        readLangName(builtin.languageJson, std::strlen(builtin.languageJson), lang.name);
        overlayLangs_.push_back(std::move(lang));
    }

    std::sort(overlayLangs_.begin(), overlayLangs_.end(),
              [](const OverlayLanguage& a, const OverlayLanguage& b) {
                  return a.code < b.code;
              });
}

cJSON* I18n::parseOverlayFile(const std::string& path, bool& valid) const
{
    valid = true;
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) {
        LOG_W(TAG, "Overlay file not found: %s", path.c_str());
        return nullptr;
    }
    valid = false;

    std::string text;
    if (!cdc::core::readFile(path.c_str(), kMaxLanguageFileBytes, text)) {
        LOG_W(TAG, "Overlay file unreadable or size invalid: %ld", static_cast<long>(st.st_size));
        return nullptr;
    }
    if (!cdc::core::jsonDepthWithinLimit(text.data(), text.size())) {
        LOG_E(TAG, "Overlay JSON nested too deep");
        return nullptr;
    }

    cJSON* root = cJSON_ParseWithLength(text.data(), text.size());
    if (!root || !cJSON_IsObject(root)) {
        LOG_E(TAG, "Overlay JSON parse failed near: %s",
              cJSON_GetErrorPtr() ? cJSON_GetErrorPtr() : "<unknown>");
        if (root) cJSON_Delete(root);
        return nullptr;
    }
    if (cJSON_GetArraySize(root) > MAX_LANGUAGE_KEYS) {
        LOG_E(TAG, "Overlay file has too many keys");
        cJSON_Delete(root);
        return nullptr;
    }
    valid = true;
    return root;
}

void I18n::activateOverlay(std::unique_ptr<Overlay> next)
{
    activeOverlay_.store(next.get(), std::memory_order_release);
    retiredOverlay_ = std::move(overlay_);
    overlay_ = std::move(next);
}

bool I18n::loadActiveOverlayFile()
{
    // English until the new file is ready.
    activateOverlay(nullptr);

    const std::string path = overlayPath(LANGUAGE_FILE_PREFIX, currentLang_);

    // Parse trees and final storage all live in PSRAM.
    PsramCjsonScope cjson_psram;
    bool fileValid = true;
    cJSON* file = parseOverlayFile(path, fileValid);
    const BuiltinLanguage* builtin = findBuiltinLanguage(currentLang_);
    cJSON* shipped = builtin ? cJSON_Parse(builtin->languageJson) : nullptr;
    if (!file && !shipped) return false;

    // A key of the file wins over the same key of the compiled-in table, except
    // the texts of security prompts (SecurityTexts.h), which the file cannot set.
    auto forEachFileString = [&](auto fn) {
        forEachString(file, [&](const char* key, const char* value) {
            if (!isSecurityText(key)) fn(key, value);
        });
    };
    std::vector<const char*> fileKeys;
    forEachFileString([&](const char* key, const char*) { fileKeys.push_back(key); });
    std::sort(fileKeys.begin(), fileKeys.end(), keyLess);
    // Calls fn with the CP437 value to store. A translation whose stored text
    // has other conversions than the English text is left out.
    auto forEachEntry = [&](auto fn) {
        auto convert = [&](const char* key, const char* value) {
            const std::string text = cdc::core::cp437::fromUtf8(value);
            if (conversionsMatch(key, text.c_str())) fn(key, text);
        };
        forEachFileString(convert);
        forEachString(shipped, [&](const char* key, const char* value) {
            if (!std::binary_search(fileKeys.begin(), fileKeys.end(), key, keyLess)) convert(key, value);
        });
    };

    // Pass 1: count string entries and the bytes needed for the packed blob
    // (key + CP437-converted value, each null-terminated).
    std::size_t count = 0;
    std::size_t bytes = 0;
    forEachEntry([&](const char* key, const std::string& value) {
        ++count;
        bytes += std::strlen(key) + 1;
        bytes += value.size() + 1;
    });

    auto blob = cdc::core::psramAlloc<char>(bytes);
    auto refs = cdc::core::psramAlloc<OverlayRef>(count);
    if (count && (!blob || !refs)) {
        LOG_E(TAG, "Overlay storage PSRAM allocation failed");
        cJSON_Delete(file);
        cJSON_Delete(shipped);
        return false;
    }

    // Pass 2: pack into the PSRAM blob and record key/value pointers.
    char* w = blob.get();
    std::size_t idx = 0;
    forEachEntry([&](const char* key, const std::string& value) {
        const std::size_t kl = std::strlen(key);
        refs.get()[idx].key = w;
        std::memcpy(w, key, kl + 1);
        w += kl + 1;
        refs.get()[idx].value = w;
        std::memcpy(w, value.c_str(), value.size() + 1);
        w += value.size() + 1;
        ++idx;
    });
    cJSON_Delete(file);
    cJSON_Delete(shipped);

    std::sort(refs.get(), refs.get() + count,
              [](const OverlayRef& a, const OverlayRef& b) {
                  return std::strcmp(a.key, b.key) < 0;
              });

    auto overlay = std::make_unique<Overlay>();
    overlay->blob  = std::move(blob);
    overlay->refs  = std::move(refs);
    overlay->count = count;
    activeOverlay_.store(overlay.get(), std::memory_order_release);
    overlay_ = std::move(overlay);

    LOG_I(TAG, "Overlay '%s' loaded: %u entries (PSRAM), %u from the file",
          currentLang_.c_str(), static_cast<unsigned>(count),
          static_cast<unsigned>(fileKeys.size()));
    return fileValid;
}

bool I18n::loadOverlay()
{
    scanAvailableLanguages();

    bool ok = true;
    if (currentLang_ != "en") {
        ok = loadActiveOverlayFile();
    } else {
        activateOverlay(nullptr);
    }

    LOG_I(TAG, "i18n overlay: %u languages available, active='%s'",
          static_cast<unsigned>(overlayLangs_.size()),
          currentLang_.c_str());

    if (onChanged_) onChanged_();
    return ok;
}

const char* I18n::languageName(const char* code) const
{
    if (!code || !*code || std::strcmp(code, "en") == 0) {
        const char* en = enLookup("core.lang_name");
        return en ? en : "English";
    }
    for (const auto& l : overlayLangs_) {
        if (l.code == code) return l.name.c_str();
    }
    return code;
}

void I18n::loadLanguageFromNvs()
{
    cdc::core::NvsScope nvs(NVS_NAMESPACE, NVS_READONLY);
    if (!nvs) return;
    char buf[kMaxLanguageCodeLen + 1] = {};
    size_t len = sizeof(buf);
    if (nvs_get_str(nvs, NVS_KEY_LANG_CODE, buf, &len) == ESP_OK && isValidLanguageCode(buf)) {
        currentLang_ = buf;
    }
}

void I18n::saveLanguageToNvs()
{
    cdc::core::NvsScope nvs(NVS_NAMESPACE, NVS_READWRITE);
    if (!nvs) return;
    nvs_set_str(nvs, NVS_KEY_LANG_CODE, currentLang_.c_str());
    nvs.commit();
}

}  // namespace cdc::ui
