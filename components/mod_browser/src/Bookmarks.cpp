#include "Bookmarks.h"

#include "cdc_core/Cp437.h"
#include "cdc_core/NvsSpace.h"
#include "cdc_core/Raii.h"
#include "cdc_log.h"

#include "esp_attr.h"
#include "nvs.h"

#include <cstddef>
#include <cstring>

namespace cdc::browser {
namespace {

static constexpr const char* TAG = "BROWSER-BM";
static constexpr const char* kNs = "browser";
static constexpr const char* kKey = "bm";
static constexpr uint32_t kMagic = 0x424D4B31;  // "BMK1"

struct BmBlob {
    uint32_t magic;
    uint8_t  count;
    Bookmark items[kMaxBookmarks];  ///< Stored up to \ref count.
};

/// Stored bytes of a list with \p count bookmarks.
constexpr size_t blobSize(uint8_t count) { return offsetof(BmBlob, items) + count * sizeof(Bookmark); }

void copyStr(char* dst, const char* src, size_t cap)
{
    if (!src) { dst[0] = '\0'; return; }
    size_t n = std::strlen(src);
    if (n >= cap) n = cap - 1;
    std::memcpy(dst, src, n);
    dst[n] = '\0';
}

/// Removes control bytes from a CP437 label, which may come from a page title.
void sanitizeLabel(char (&label)[kLabelCap])
{
    const std::string utf8 = cdc::core::cp437::toUtf8(label);
    cdc::core::cp437::displaySafe(utf8.c_str(), label, sizeof(label));
}

}  // namespace

Bookmarks& Bookmarks::instance()
{
    EXT_RAM_BSS_ATTR static Bookmarks inst;  // 9.5 KiB: PSRAM, not internal RAM
    return inst;
}

void Bookmarks::load()
{
    count_ = 0;
    cdc::core::NvsScope nvs(kNs, NVS_READONLY);
    if (!nvs) return;
    auto buf = cdc::core::psramAlloc<BmBlob>(1);
    if (!buf) return;
    BmBlob* blob = buf.get();
    size_t sz = sizeof(BmBlob);
    if (nvs_get_blob(nvs, kKey, blob, &sz) != ESP_OK) return;
    if (sz < blobSize(0) || blob->magic != kMagic) return;
    const uint8_t n = blob->count <= kMaxBookmarks ? blob->count : kMaxBookmarks;
    if (sz < blobSize(n)) return;
    for (uint8_t i = 0; i < n; ++i) {
        items_[i] = blob->items[i];
        items_[i].url[kUrlCap - 1] = '\0';
        items_[i].label[kLabelCap - 1] = '\0';
        sanitizeLabel(items_[i].label);
    }
    count_ = n;
}

bool Bookmarks::save() const
{
    cdc::core::NvsScope nvs(kNs, NVS_READWRITE);
    if (!nvs) {
        LOG_W(TAG, "nvs open failed");
        return false;
    }
    auto buf = cdc::core::psramAlloc<BmBlob>(1);
    if (!buf) return false;
    BmBlob* blob = buf.get();
    std::memset(blob, 0, sizeof(BmBlob));
    blob->magic = kMagic;
    blob->count = count_;
    for (uint8_t i = 0; i < count_; ++i) blob->items[i] = items_[i];
    if (cdc::core::nvsSetBulkBlob(nvs, kKey, blob, blobSize(count_)) != ESP_OK || nvs.commit() != ESP_OK) {
        LOG_W(TAG, "nvs write failed");
        return false;
    }
    return true;
}

bool Bookmarks::contains(const char* url) const
{
    if (!url) return false;
    for (uint8_t i = 0; i < count_; ++i) {
        if (std::strcmp(items_[i].url, url) == 0) return true;
    }
    return false;
}

bool Bookmarks::add(const char* url, const char* label)
{
    if (!url || !url[0]) return false;
    // Drop an existing duplicate so the entry moves to the front.
    for (uint8_t i = 0; i < count_; ++i) {
        if (std::strcmp(items_[i].url, url) == 0) {
            for (uint8_t j = i; j + 1 < count_; ++j) items_[j] = items_[j + 1];
            --count_;
            break;
        }
    }
    uint8_t keep = count_ < kMaxBookmarks ? count_ : (kMaxBookmarks - 1);
    for (int j = keep; j > 0; --j) items_[j] = items_[j - 1];
    copyStr(items_[0].url, url, kUrlCap);
    copyStr(items_[0].label, (label && label[0]) ? label : url, kLabelCap);
    sanitizeLabel(items_[0].label);
    if (count_ < kMaxBookmarks) ++count_;
    return save();
}

bool Bookmarks::removeAt(uint8_t index)
{
    if (index >= count_) return false;
    for (uint8_t j = index; j + 1 < count_; ++j) items_[j] = items_[j + 1];
    --count_;
    return save();
}

}  // namespace cdc::browser
