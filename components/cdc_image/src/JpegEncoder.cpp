/**
 * \file JpegEncoder.cpp
 * \brief Grayscale JPEG encoding of 1-bpp packed bitmaps via libjpeg.
 *
 * A custom libjpeg destination writes straight into the caller's buffer and,
 * once that is full, only counts the remaining bytes, so a too-small caller
 * buffer reports the required size without any allocation for the output.
 */

#include "cdc_image/JpegEncoder.h"
#include "cdc_core/Raii.h"

#include <csetjmp>
#include <cstring>

#include "jpeglib.h"

namespace cdc::image {

namespace {

constexpr uint8_t kDefaultQuality = 85;
constexpr uint8_t kMaxQuality = 100;
constexpr size_t kDiscardBytes = 256;

struct EncErrorMgr {
    struct jpeg_error_mgr pub;
    jmp_buf jump;
};

void encErrorExit(j_common_ptr cinfo) {
    auto* err = reinterpret_cast<EncErrorMgr*>(cinfo->err);
    longjmp(err->jump, 1);
}

/// libjpeg destination over the caller's buffer. Output past `outSize` lands
/// in `discard` and is only counted; after compression `total` holds the
/// full encoded size.
struct CallerDest {
    struct jpeg_destination_mgr pub;
    JOCTET* out;
    size_t outSize;
    size_t bufSize;  ///< Size of the buffer `pub` currently points into.
    size_t total;    ///< Bytes in buffers that are already full.
    JOCTET discard[kDiscardBytes];
};

void destUseBuffer(CallerDest* d, JOCTET* buf, size_t size) {
    d->pub.next_output_byte = buf;
    d->pub.free_in_buffer = size;
    d->bufSize = size;
}

void destInit(j_compress_ptr cinfo) {
    auto* d = reinterpret_cast<CallerDest*>(cinfo->dest);
    d->total = 0;
    if (d->outSize > 0) {
        destUseBuffer(d, d->out, d->outSize);
    } else {
        destUseBuffer(d, d->discard, kDiscardBytes);
    }
}

boolean destEmpty(j_compress_ptr cinfo) {
    auto* d = reinterpret_cast<CallerDest*>(cinfo->dest);
    d->total += d->bufSize;
    destUseBuffer(d, d->discard, kDiscardBytes);
    return TRUE;
}

void destTerm(j_compress_ptr cinfo) {
    auto* d = reinterpret_cast<CallerDest*>(cinfo->dest);
    d->total += d->bufSize - d->pub.free_in_buffer;
}

}  // namespace

int encodeMonoJpeg(const uint8_t* bits, uint16_t w, uint16_t h, uint16_t stride,
                   uint8_t quality, uint8_t* out, size_t out_size, size_t* out_len) {
    if (!bits || !out || !out_len || w == 0 || h == 0) return -2;
    if (stride < (w + 7) / 8) return -2;
    const int jpegQuality = (quality == 0) ? kDefaultQuality
                          : (quality > kMaxQuality) ? kMaxQuality : quality;

    auto row = cdc::core::psramAlloc<uint8_t>(w);
    if (!row) return -1;

    struct jpeg_compress_struct cinfo;
    EncErrorMgr jerr;
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = encErrorExit;

    CallerDest dest{};
    dest.pub.init_destination = destInit;
    dest.pub.empty_output_buffer = destEmpty;
    dest.pub.term_destination = destTerm;
    dest.out = out;
    dest.outSize = out_size;

    if (setjmp(jerr.jump)) {
        jpeg_destroy_compress(&cinfo);
        return -1;
    }

    jpeg_create_compress(&cinfo);
    cinfo.dest = &dest.pub;

    cinfo.image_width = w;
    cinfo.image_height = h;
    cinfo.input_components = 1;
    cinfo.in_color_space = JCS_GRAYSCALE;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, jpegQuality, TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    while (cinfo.next_scanline < cinfo.image_height) {
        const uint8_t* packed = bits + static_cast<size_t>(cinfo.next_scanline) * stride;
        for (uint16_t x = 0; x < w; x++) {
            const bool black = (packed[x >> 3] & (0x80u >> (x & 7))) != 0;
            row[x] = black ? 0x00 : 0xFF;
        }
        JSAMPROW rows[1] = { row.get() };
        jpeg_write_scanlines(&cinfo, rows, 1);
    }

    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);

    *out_len = dest.total;
    return (dest.total <= out_size) ? 0 : -3;
}

}  // namespace cdc::image
