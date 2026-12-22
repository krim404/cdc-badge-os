/**
 * \file TextCapture.cpp
 * \brief Per-layer capture of drawn text and the default view description.
 */

#include "cdc_ui/TextCapture.h"
#include "cdc_ui/IView.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/Hash.h"
#include "cdc_core/WipedPsram.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace cdc::ui {

/// Baselines this close belong to one line, in pixels.
static constexpr int16_t LINE_TOLERANCE_PX = 3;
/// Bytes of PART_SEPARATOR, which separates two text runs on one line with more than a cell between them.
static constexpr size_t RUN_SEPARATOR_LEN = sizeof(PART_SEPARATOR) - 1;
/// Bytes one glyph and the line end take.
static constexpr size_t GLYPH_ROOM = 2;

/** \brief Everything the capture keeps while it is enabled, in PSRAM. */
struct TextCapture::Buffers {
    Slot slots[SLOTS];
    uint16_t order[MAX_CHARS];  ///< Order of the glyphs while lines are joined.
    char text[TEXT_CAP];        ///< Joined lines of one layer, wiped after use.
    char runs[RUN_LEVELS][TEXT_CAP];  ///< Kept lines of describeLines(), wiped after use.
};

TextCapture::TextCapture() {
    setEnabled(false);
}

TextCapture& TextCapture::instance() {
    static TextCapture capture;
    return capture;
}

void TextCapture::wipe(Slot& slot) {
    mbedtls_platform_zeroize(&slot, sizeof(slot));
}

bool TextCapture::setEnabled(bool on) {
#if FEATURE_AGENT_DEBUG
    on = true;
#endif
    if (on) {
        if (!buffers_) buffers_ = core::wipedPsramAlloc<Buffers>().release();
        enabled_.store(buffers_ != nullptr);
        return buffers_ != nullptr;
    }
    enabled_.store(false);
    active_ = nullptr;
    core::WipingCapsDeleter<Buffers>{}(buffers_);
    buffers_ = nullptr;
    return true;
}

char* TextCapture::runBuffer(uint8_t level) {
    return buffers_ && level < RUN_LEVELS ? buffers_->runs[level] : nullptr;
}

TextCapture::Slot* TextCapture::find(const IView* view) {
    if (!buffers_ || !view) return nullptr;
    for (Slot& slot : buffers_->slots) {
        if (slot.view == view) return &slot;
    }
    return nullptr;
}

void TextCapture::rebuildGrid(Slot& slot) {
    memset(slot.grid, 0, sizeof(slot.grid));
    for (uint16_t i = 0; i < slot.count; ++i) {
        const Glyph& g = slot.glyphs[i];
        const int col = g.x / BUILTIN_GLYPH_W;
        const int row = g.baseline / BUILTIN_GLYPH_H;
        if (g.x >= 0 && g.baseline >= 0 && col < GRID_COLS && row < GRID_ROWS) {
            slot.grid[row][col] = static_cast<uint16_t>(i + 1);
        }
    }
}

void TextCapture::begin(const IView* view, bool continuePass) {
    active_ = nullptr;
    if (!enabled() || !view || !view->capturesText()) return;
    Slot* slot = find(view);
    char* text = buffers_->text;
    if (slot && !continuePass) {
        joinLines(*slot, Part::BODY, text, TEXT_CAP, false, slot->prevHashes, &slot->prevLines);
        mbedtls_platform_zeroize(text, TEXT_CAP);
    } else if (!slot) {
        slot = &buffers_->slots[0];
        for (Slot& candidate : buffers_->slots) {
            if (candidate.lastUse < slot->lastUse) slot = &candidate;
        }
        wipe(*slot);
        slot->view = view;
    }
    rebuildGrid(*slot);
    slot->lastUse = ++useCounter_;
    task_.store(xTaskGetCurrentTaskHandle());
    active_ = slot;
}

void TextCapture::end() {
    task_.store(nullptr);
    Slot* slot = active_;
    active_ = nullptr;
    if (!slot) return;
    uint16_t kept = 0;
    for (uint16_t i = 0; i < slot->count; ++i) {
        if (slot->glyphs[i].c) slot->glyphs[kept++] = slot->glyphs[i];
    }
    mbedtls_platform_zeroize(slot->glyphs + kept, (slot->count - kept) * sizeof(Glyph));
    slot->count = kept;
}

void TextCapture::forget(const IView* view) {
    if (Slot* slot = find(view)) {
        if (slot == active_) active_ = nullptr;
        wipe(*slot);
    }
}

bool TextCapture::accepts(const void* gfx) const {
    return active_ && gfx == target_.load() && task_.load() == xTaskGetCurrentTaskHandle();
}

void TextCapture::add(const Glyph& g) {
    Slot& slot = *active_;
    const int col = g.x / BUILTIN_GLYPH_W;
    const int row = g.baseline / BUILTIN_GLYPH_H;
    const bool onGrid = g.x >= 0 && g.baseline >= 0 && col < GRID_COLS && row < GRID_ROWS;
    if (onGrid) {
        for (int r = std::max(row - 1, 0); r <= std::min(row + 1, GRID_ROWS - 1); ++r) {
            for (int c = std::max(col - 1, 0); c <= std::min(col + 1, GRID_COLS - 1); ++c) {
                const uint16_t index = slot.grid[r][c];
                if (index == 0) continue;
                Glyph& old = slot.glyphs[index - 1];
                const bool sameCell = old.c && std::abs(old.baseline - g.baseline) <= LINE_TOLERANCE_PX &&
                                      std::abs(old.x - g.x) * 2 < std::max<int>(g.advance, 1);
                if (sameCell) old.c = 0;
            }
        }
    }
    if (slot.count >= MAX_CHARS) return;
    slot.glyphs[slot.count] = g;
    if (onGrid) slot.grid[row][col] = static_cast<uint16_t>(slot.count + 1);
    ++slot.count;
}

void TextCapture::erase(int16_t x, int16_t y, int16_t w, int16_t h) {
    Slot& slot = *active_;
    for (uint16_t i = 0; i < slot.count; ++i) {
        Glyph& g = slot.glyphs[i];
        const int cx = g.x + g.advance / 2;
        const int cy = (g.top + g.baseline) / 2;
        if (cx >= x && cx < x + w && cy >= y && cy < y + h) g.c = 0;
    }
}

void TextCapture::onText(const void* gfx, int16_t x, int16_t top, int16_t baseline, int16_t advance,
                         uint8_t c, bool builtinFont) {
    TextCapture& capture = instance();
    if (!capture.accepts(gfx) || decorationDepth_ > 0) return;
    const uint8_t cp437 = builtinFont ? c : core::cp437::fromUnicode(c);
    if (cp437 == 0) return;
    Glyph g{x, top, baseline, 0, 0, cp437};
    g.advance = static_cast<uint8_t>(std::min<int16_t>(advance, MAX_ADVANCE));
    g.footer = footerDepth_ > 0 ? 1 : 0;
    capture.add(g);
}

void TextCapture::onFill(const void* gfx, int16_t x, int16_t y, int16_t w, int16_t h) {
    TextCapture& capture = instance();
    if (capture.accepts(gfx)) capture.erase(x, y, w, h);
}

size_t TextCapture::joinLines(const Slot& slot, Part part, char* out, size_t cap, bool changedOnly,
                              uint32_t* hashes, uint8_t* hashCount) {
    const Glyph* glyphs = slot.glyphs;
    const bool footer = part == Part::FOOTER;
    uint16_t* order = buffers_->order;
    uint16_t n = 0;
    for (uint16_t i = 0; i < slot.count; ++i) {
        if (glyphs[i].c && glyphs[i].footer == footer) order[n++] = i;
    }
    std::sort(order, order + n, [glyphs](uint16_t a, uint16_t b) {
        return glyphs[a].baseline < glyphs[b].baseline;
    });
    if (hashCount) *hashCount = 0;
    size_t len = 0;
    uint16_t start = 0;
    while (start < n) {
        const int16_t first = glyphs[order[start]].baseline;
        uint16_t end = start;
        while (end < n && glyphs[order[end]].baseline - first <= LINE_TOLERANCE_PX) ++end;
        std::sort(order + start, order + end,
                  [glyphs](uint16_t a, uint16_t b) { return glyphs[a].x < glyphs[b].x; });

        const size_t lineStart = len;
        int prevEnd = 0;
        for (uint16_t i = start; i < end && len + RUN_SEPARATOR_LEN + GLYPH_ROOM < cap; ++i) {
            const Glyph& g = glyphs[order[i]];
            const int gap = g.x - prevEnd;
            if (i > start && len > lineStart && out[len - 1] != ' ') {
                if (gap > g.advance) {
                    memcpy(out + len, PART_SEPARATOR, RUN_SEPARATOR_LEN);
                    len += RUN_SEPARATOR_LEN;
                } else if (gap * 2 > g.advance) {
                    out[len++] = ' ';
                }
            }
            if (g.c != ' ' || (len > lineStart && out[len - 1] != ' ')) out[len++] = static_cast<char>(g.c);
            prevEnd = g.x + g.advance;
        }
        while (len > lineStart && out[len - 1] == ' ') --len;

        const uint32_t hash =
            core::hash::fnv1a_32(reinterpret_cast<const uint8_t*>(out + lineStart), len - lineStart);
        bool keep = len > lineStart;
        if (keep && changedOnly) {
            keep = std::find(slot.prevHashes, slot.prevHashes + slot.prevLines, hash) ==
                   slot.prevHashes + slot.prevLines;
        }
        if (len > lineStart && hashes && *hashCount < MAX_LINES) hashes[(*hashCount)++] = hash;
        if (keep && len + 1 < cap) {
            out[len++] = '\n';
        } else {
            len = lineStart;
        }
        start = end;
    }
    if (cap > 0) out[len < cap ? len : cap - 1] = '\0';
    return len;
}

void TextCapture::describe(const IView& view, IDescribeSink& sink, DescribeDetail detail,
                           LineAmend amend, const void* ctx) {
    Slot* slot = find(&view);
    if (!slot) return;
    char* text = buffers_->text;
    joinLines(*slot, Part::BODY, text, TEXT_CAP, detail == DescribeDetail::FOCUS, nullptr, nullptr);
    describeLines(sink, text, amend, ctx);
    if (detail == DescribeDetail::FULL) {
        joinLines(*slot, Part::FOOTER, text, TEXT_CAP, false, nullptr, nullptr);
        for (char* p = text; *p; ++p) {
            if (*p == '\n') *p = ' ';
        }
        const size_t n = strlen(text);
        if (n > 0 && text[n - 1] == ' ') text[n - 1] = '\0';
        if (text[0]) sink.keys(text);
    }
    mbedtls_platform_zeroize(text, TEXT_CAP);
}

}  // namespace cdc::ui
