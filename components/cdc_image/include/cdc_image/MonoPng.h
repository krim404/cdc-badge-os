#pragma once

#include <cstddef>
#include <cstdint>

namespace cdc::image {

/// \brief Why a file is not a PNG of the strict 1-bit format.
enum class MonoPngError : uint8_t {
    None = 0,
    NotPng,      ///< No PNG signature.
    TooLarge,    ///< The file is longer than the byte limit.
    WrongSize,   ///< Width or height differ from the required ones.
    NotBilevel,  ///< Not colour type 0 (grayscale) with bit depth 1.
    Interlaced,  ///< Adam7 interlaced.
    Transparent, ///< Has a tRNS chunk (a transparent gray level).
    Corrupt,     ///< Broken header or chunk structure, or a failed decode.
};

/// \brief Result of checkMonoPng().
struct MonoPngCheck {
    MonoPngError error = MonoPngError::None;
    uint32_t width = 0;   ///< Width in the IHDR chunk, 0 when not read.
    uint32_t height = 0;  ///< Height in the IHDR chunk, 0 when not read.
};

/**
 * \brief Checks that \p data is a non-interlaced 1-bit grayscale PNG of exactly
 *        \p width x \p height pixels, before any decoder sees it.
 *
 * Checks the byte limit, the signature, the IHDR chunk (first, 13 bytes, every
 * field) and the chunk structure: every chunk lies inside the data, at least
 * one IDAT comes before an empty IEND, and no tRNS chunk makes a gray level
 * transparent. CRCs and the image data are left to the decoder. Other
 * ancillary chunks are allowed. Bytes after IEND are ignored.
 *
 * \param data File bytes (nullptr counts as not a PNG).
 * \param len Byte length.
 * \param width Required width in pixels.
 * \param height Required height in pixels.
 * \param maxBytes Largest accepted file length in bytes.
 * \return The first rule the data breaks, with the IHDR size once it was read.
 */
MonoPngCheck checkMonoPng(const uint8_t* data, size_t len, uint16_t width, uint16_t height,
                          size_t maxBytes);

/**
 * \brief Writes the reason of a failed check as one short English line, for
 *        example "lock.png wrong: size 100x40, need 280x84".
 * \param check Result of checkMonoPng(); MonoPngError::None writes "".
 * \param fileName File name shown in front of the reason.
 * \param width Required width in pixels.
 * \param height Required height in pixels.
 * \param out Output buffer, always NUL-terminated.
 * \param outSize Capacity of \p out in bytes.
 */
void describeMonoPngError(const MonoPngCheck& check, const char* fileName, uint16_t width,
                          uint16_t height, char* out, size_t outSize);

} // namespace cdc::image
