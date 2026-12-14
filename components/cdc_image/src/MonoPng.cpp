#include "cdc_image/MonoPng.h"

#include <cstdio>
#include <cstring>

namespace cdc::image {

namespace {

// PNG specification, sections 5.2 (signature), 5.3 (chunk layout) and 11.2.2 (IHDR).
constexpr uint8_t SIGNATURE[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
constexpr size_t TYPE_BYTES = 4;
constexpr size_t CHUNK_OVERHEAD = 12;  // length, type and CRC around the chunk data
constexpr uint32_t MAX_CHUNK_LENGTH = 0x7FFFFFFFu;
constexpr uint32_t IHDR_LENGTH = 13;
constexpr size_t IHDR_DATA = sizeof(SIGNATURE) + 8;
constexpr size_t IHDR_END = sizeof(SIGNATURE) + CHUNK_OVERHEAD + IHDR_LENGTH;
constexpr uint8_t BIT_DEPTH_1 = 1;
constexpr uint8_t COLOUR_GRAY = 0;
constexpr uint8_t METHOD_DEFAULT = 0;
constexpr uint8_t INTERLACE_NONE = 0;

uint32_t readBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

bool isType(const uint8_t* p, const char* type) { return std::memcmp(p, type, TYPE_BYTES) == 0; }

MonoPngCheck fail(MonoPngCheck check, MonoPngError error) {
    check.error = error;
    return check;
}

} // namespace

MonoPngCheck checkMonoPng(const uint8_t* data, size_t len, uint16_t width, uint16_t height,
                          size_t maxBytes) {
    MonoPngCheck check;
    if (len > maxBytes) return fail(check, MonoPngError::TooLarge);
    if (!data || len < sizeof(SIGNATURE) || std::memcmp(data, SIGNATURE, sizeof(SIGNATURE)) != 0) {
        return fail(check, MonoPngError::NotPng);
    }
    if (len < IHDR_END || readBe32(data + sizeof(SIGNATURE)) != IHDR_LENGTH ||
        !isType(data + sizeof(SIGNATURE) + TYPE_BYTES, "IHDR")) {
        return fail(check, MonoPngError::Corrupt);
    }
    const uint8_t* ihdr = data + IHDR_DATA;
    check.width = readBe32(ihdr);
    check.height = readBe32(ihdr + 4);
    if (check.width != width || check.height != height) return fail(check, MonoPngError::WrongSize);
    if (ihdr[8] != BIT_DEPTH_1 || ihdr[9] != COLOUR_GRAY) return fail(check, MonoPngError::NotBilevel);
    if (ihdr[10] != METHOD_DEFAULT || ihdr[11] != METHOD_DEFAULT) return fail(check, MonoPngError::Corrupt);
    if (ihdr[12] != INTERLACE_NONE) return fail(check, MonoPngError::Interlaced);

    bool idat = false;
    size_t pos = IHDR_END;
    while (len - pos >= CHUNK_OVERHEAD) {
        const uint32_t chunkLen = readBe32(data + pos);
        if (chunkLen > MAX_CHUNK_LENGTH || chunkLen > len - pos - CHUNK_OVERHEAD) break;
        const uint8_t* type = data + pos + TYPE_BYTES;
        if (isType(type, "IEND")) {
            return fail(check, idat && chunkLen == 0 ? MonoPngError::None : MonoPngError::Corrupt);
        }
        if (isType(type, "tRNS")) return fail(check, MonoPngError::Transparent);
        if (isType(type, "IDAT")) idat = true;
        pos += CHUNK_OVERHEAD + chunkLen;
    }
    return fail(check, MonoPngError::Corrupt);
}

void describeMonoPngError(const MonoPngCheck& check, const char* fileName, uint16_t width,
                          uint16_t height, char* out, size_t outSize) {
    if (!out || outSize == 0) return;
    const char* reason = "";
    switch (check.error) {
        case MonoPngError::None:
            out[0] = '\0';
            return;
        case MonoPngError::WrongSize:
            std::snprintf(out, outSize, "%s wrong: size %lux%lu, need %ux%u", fileName,
                          static_cast<unsigned long>(check.width),
                          static_cast<unsigned long>(check.height), static_cast<unsigned>(width),
                          static_cast<unsigned>(height));
            return;
        case MonoPngError::NotPng: reason = "not a PNG"; break;
        case MonoPngError::TooLarge: reason = "too large"; break;
        case MonoPngError::NotBilevel: reason = "not 1-bit grayscale"; break;
        case MonoPngError::Interlaced: reason = "interlaced"; break;
        case MonoPngError::Transparent: reason = "has transparency"; break;
        case MonoPngError::Corrupt: reason = "corrupt"; break;
    }
    std::snprintf(out, outSize, "%s wrong: %s", fileName, reason);
}

} // namespace cdc::image
