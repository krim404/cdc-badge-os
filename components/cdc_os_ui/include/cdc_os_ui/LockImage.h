#pragma once

#include "cdc_views/FrameSequencer.h"

#include <cstddef>
#include <cstdint>

namespace cdc::ui {

/**
 * \brief Owner pictures of the lock screen, read from the root of the vFAT
 *        volume, and their decoded 1-bit bitmaps in PSRAM.
 *
 * Files, all in the strict format of checkMonoPng(): PNG, grayscale colour
 * type 0, bit depth 1, not interlaced, exactly WIDTH x HEIGHT pixels, at most
 * MAX_FILE_BYTES long.
 * - `lock_1.png` .. `lock_4.png` (numbered from 1 without gaps): custom lock
 *   and unlock animation. The lock screen shows the last frame in place of
 *   the name block. When complete they win over `lock.png`, which is not read.
 * - `lock.png`: still picture in place of the name block.
 * The first invalid file disables every picture; error() then names the file
 * and the reason, which the lock screen shows in place of the name.
 *
 * The files are read by refresh() only, and only after the volume changed
 * (PluginStorage::changeCount()). Every member runs with the view stack lock
 * held (view callbacks).
 */
class LockImage {
public:
    /// Size of every picture, in pixels.
    static constexpr uint16_t WIDTH = 280;
    static constexpr uint16_t HEIGHT = 84;
    /// Top left corner of the picture box on the screen, between the status
    /// bar and the footer, 2 px clear of both.
    static constexpr int16_t SCREEN_X = 8;
    static constexpr int16_t SCREEN_Y = 32;
    /// Most custom animation frames.
    static constexpr uint8_t MAX_FRAMES = 4;
    /// Largest accepted file, in bytes.
    static constexpr size_t MAX_FILE_BYTES = 8192;

    /**
     * \brief Re-reads the files when the volume changed since the last read.
     *        Reads nothing while a USB host holds the volume or any
     *        FrameSequencer runs, so frames never change under a sequence.
     */
    static void refresh();

    /** \brief Custom animation frames, `lock_1.png` first; count 0 when there are none. */
    static const FrameSet& frames();

    /** \brief Picture of the name block (count 1), or count 0 for none. */
    static const FrameSet& still();

    /** \brief Reason why a file was refused, "" when all files are fine. */
    static const char* error();
};

} // namespace cdc::ui
