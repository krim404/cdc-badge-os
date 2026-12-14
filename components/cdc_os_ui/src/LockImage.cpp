#include "cdc_os_ui/LockImage.h"

#include "cdc_core/Raii.h"
#include "cdc_image/ImageDecoder.h"
#include "cdc_image/MonoBitmap.h"
#include "cdc_image/MonoPng.h"
#include "cdc_log.h"
#include "plugin_manager/PluginStorage.h"

#include <cstdio>
#include <cstring>

namespace cdc::ui {

namespace {

const char* TAG = "LockImage";

constexpr const char* STILL_NAME = "lock.png";
constexpr const char* FRAME_NAME_FORMAT = "lock_%u.png";
constexpr size_t NAME_LEN = 16;
constexpr size_t PATH_LEN = 48;
constexpr size_t ERROR_LEN = 64;
/// Decoded gray levels below this are black.
constexpr uint8_t BLACK_BELOW = 128;
constexpr uint32_t PIXELS = static_cast<uint32_t>(LockImage::WIDTH) * LockImage::HEIGHT;
constexpr size_t BITMAP_BYTES = image::MonoBitmap::byteSize(LockImage::WIDTH, LockImage::HEIGHT);

core::PsramUniquePtr<uint8_t> s_bitmaps[LockImage::MAX_FRAMES];
const uint8_t* s_pointers[LockImage::MAX_FRAMES] = {};
FrameSet s_frames;
FrameSet s_still;
char s_error[ERROR_LEN] = {};
uint32_t s_seenChanges = 0;
bool s_read = false;

enum class Load : uint8_t { OK, ABSENT, INVALID };

FrameSet bitmapSet(const uint8_t* const* bitmaps, uint8_t count) {
    FrameSet set;
    set.bitmaps = bitmaps;
    set.count = count;
    set.width = LockImage::WIDTH;
    set.height = LockImage::HEIGHT;
    return set;
}

/** \brief Thresholds a WIDTH x HEIGHT gray image into a packed 1-bit bitmap. */
void pack(const uint8_t* gray, uint8_t* bits) {
    std::memset(bits, 0, BITMAP_BYTES);
    image::MonoBitmap bitmap{bits, LockImage::WIDTH, LockImage::HEIGHT,
                             image::MonoBitmap::strideFor(LockImage::WIDTH)};
    for (uint16_t y = 0; y < LockImage::HEIGHT; ++y) {
        for (uint16_t x = 0; x < LockImage::WIDTH; ++x) {
            bitmap.setPixel(x, y, gray[static_cast<size_t>(y) * LockImage::WIDTH + x] < BLACK_BELOW);
        }
    }
}

/**
 * \brief Reads, checks and decodes the vFAT root file \p name into \p out.
 * \return ABSENT when the file cannot be opened; INVALID with s_error set.
 */
Load load(const char* name, core::PsramUniquePtr<uint8_t>& out) {
    char path[PATH_LEN];
    std::snprintf(path, sizeof(path), "%s/%s", plugin_manager::PluginStorage::basePath(), name);
    core::FilePtr file = core::openFile(path, "rb");
    if (!file) return Load::ABSENT;
    auto data = core::psramAlloc<uint8_t>(LockImage::MAX_FILE_BYTES + 1);
    if (!data) {
        LOG_E(TAG, "no memory to read %s", name);
        return Load::ABSENT;
    }
    const size_t len = std::fread(data.get(), 1, LockImage::MAX_FILE_BYTES + 1, file.get());

    image::MonoPngCheck check;
    if (std::ferror(file.get())) {
        check.error = image::MonoPngError::Corrupt;
    } else {
        check = image::checkMonoPng(data.get(), len, LockImage::WIDTH, LockImage::HEIGHT,
                                    LockImage::MAX_FILE_BYTES);
    }
    if (check.error == image::MonoPngError::None) {
        uint16_t w = 0;
        uint16_t h = 0;
        const char* errorKey = nullptr;
        auto gray = image::decodeToGray(data.get(), len, PIXELS, w, h, errorKey);
        out = core::psramAlloc<uint8_t>(BITMAP_BYTES);
        if (gray && out && w == LockImage::WIDTH && h == LockImage::HEIGHT) {
            pack(gray.get(), out.get());
            return Load::OK;
        }
        out.reset();
        check.error = image::MonoPngError::Corrupt;
    }
    image::describeMonoPngError(check, name, LockImage::WIDTH, LockImage::HEIGHT, s_error,
                                sizeof(s_error));
    LOG_W(TAG, "%s", s_error);
    return Load::INVALID;
}

/** \brief Drops the cached pictures and reads the files again. */
void readAll() {
    for (auto& bitmap : s_bitmaps) bitmap.reset();
    s_frames = FrameSet();
    s_still = FrameSet();
    s_error[0] = '\0';

    uint8_t count = 0;
    char name[NAME_LEN];
    for (; count < LockImage::MAX_FRAMES; ++count) {
        std::snprintf(name, sizeof(name), FRAME_NAME_FORMAT, static_cast<unsigned>(count + 1));
        const Load loaded = load(name, s_bitmaps[count]);
        if (loaded == Load::ABSENT) break;
        if (loaded == Load::INVALID) {
            for (auto& bitmap : s_bitmaps) bitmap.reset();
            return;
        }
    }
    if (count == 0 && load(STILL_NAME, s_bitmaps[0]) != Load::OK) return;

    for (uint8_t i = 0; i < LockImage::MAX_FRAMES; ++i) s_pointers[i] = s_bitmaps[i].get();
    if (count > 0) s_frames = bitmapSet(s_pointers, count);
    s_still = bitmapSet(&s_pointers[count > 0 ? count - 1 : 0], 1);
}

} // namespace

void LockImage::refresh() {
    if (FrameSequencer::anyRunning() || plugin_manager::PluginStorage::hostActive()) return;
    const uint32_t changes = plugin_manager::PluginStorage::changeCount();
    if (s_read && changes == s_seenChanges) return;
    s_read = true;
    s_seenChanges = changes;
    readAll();
}

const FrameSet& LockImage::frames() { return s_frames; }

const FrameSet& LockImage::still() { return s_still; }

const char* LockImage::error() { return s_error; }

} // namespace cdc::ui
