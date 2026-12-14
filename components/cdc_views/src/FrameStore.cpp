/**
 * \file
 * \brief PSRAM frame store for a FrameSequencer.
 */

#include "cdc_views/FrameStore.h"

#include <cstring>

namespace cdc::ui {

FrameStore::Result FrameStore::load(const uint8_t* data, uint32_t len, uint32_t width,
                                    uint32_t height, uint32_t count, uint16_t maxWidth,
                                    uint16_t maxHeight) {
    if (!data || width == 0 || width > maxWidth || height == 0 || height > maxHeight ||
        count == 0 || count > MAX_FRAMES ||
        len != static_cast<uint64_t>(count) * frameBytes(width, height)) {
        return Result::INVALID;
    }
    clear();
    data_ = core::psramAlloc<uint8_t>(len);
    if (!data_) return Result::NO_MEMORY;
    std::memcpy(data_.get(), data, len);
    const uint32_t step = frameBytes(width, height);
    for (uint32_t i = 0; i < count; ++i) bitmaps_[i] = data_.get() + i * step;
    set_.bitmaps = bitmaps_;
    set_.count = static_cast<uint8_t>(count);
    set_.width = static_cast<int16_t>(width);
    set_.height = static_cast<int16_t>(height);
    return Result::OK;
}

void FrameStore::clear() {
    set_ = FrameSet{};
    data_.reset();
}

bool FrameStore::fits(int32_t x, int32_t y, uint16_t areaWidth, uint16_t areaHeight) const {
    return set_.count != 0 && x >= 0 && y >= 0 && x <= areaWidth - set_.width &&
           y <= areaHeight - set_.height;
}

} // namespace cdc::ui
