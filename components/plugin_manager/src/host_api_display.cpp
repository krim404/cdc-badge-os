/**
 * \file host_api_display.cpp
 * \brief Low-level framebuffer drawing for plugins.
 *
 * Opt-in via the manifest capability "display_lowlevel". Forwards to the
 * shared IDisplay GFX surface; call host_display_flush to push pixels to the
 * panel. The outermost pixels belong to the system plugin frame, which every
 * flush draws: no drawing call reaches them, as the panel may read the
 * framebuffer at any time. Without the capability, unless the caller is the foreground plugin
 * of the unlocked badge with one of its own views or modals on top, or while
 * anyone but the plugin holds the view stack exclusively, every drawing call
 * returns HOST_ERR_NO_CAPABILITY and the size and busy queries return 0. A
 * drawing call holds the ViewStack lock, waiting at most DRAW_LOCK_WAIT_MS
 * for it (HOST_ERR_BUSY after that).
 *
 * For speech output, the text a plugin draws is captured into its top view
 * or modal like the text of a render (cdc::ui::TextCapture), one frame from
 * the first drawing call after a flush up to the next flush; the flush
 * announces what changed.
 */

#include "plugin_manager/host_api.h"
#include "plugin_manager/Plugin.h"
#include "plugin_manager/PluginUiState.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_ui/TextCapture.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_views/RenderHelpers.h"
#include "host_str_conv.h"
#include <goodisplay/gdey029T94.h>
#include <string>

extern "C" void* plg_get_active_plugin(void);

namespace {

cdc::plugin_manager::Plugin* active() {
    return static_cast<cdc::plugin_manager::Plugin*>(plg_get_active_plugin());
}

// Drawing needs a view or modal of the plugin on top and no exclusive owner
// but the plugin, so it never paints over a system screen or prompt.
bool allowed() {
    auto* p = active();
    if (!p || !p->manifest().capabilities.display_lowlevel ||
        !cdc::plugin_manager::PluginUiState::callerMayUseUi() ||
        !cdc::plugin_manager::PluginUiState::instance().hasInputFocus(p)) {
        return false;
    }
    const void* owner = cdc::ui::ViewStack::instance().exclusiveOwner();
    return !owner || owner == p;
}

/// Longest wait for the ViewStack lock before a drawing call gives up.
constexpr uint32_t DRAW_LOCK_WAIT_MS = 50;

/// Holds the ViewStack lock for a drawing call, so the check and the
/// framebuffer write never interleave with a render.
class DrawAccess {
public:
    bool ok() const { return error_ == HOST_OK; }
    /// HOST_ERR_BUSY while the stack stays locked (a firmware screen at work),
    /// HOST_ERR_NO_CAPABILITY when allowed() refuses.
    int error() const { return error_; }

private:
    cdc::ui::ViewStack::Guard guard_{DRAW_LOCK_WAIT_MS};
    int error_ = !guard_.held() ? HOST_ERR_BUSY : allowed() ? HOST_OK : HOST_ERR_NO_CAPABILITY;
};

cdc::hal::IDisplay* disp() { return cdc::hal::getDisplayInstance(); }

/// The display as a plugin draws on it: full size, but the outermost pixels
/// (ViewStack::drawPluginFrame()) stay as they are.
class PluginSurface : public Adafruit_GFX {
public:
    explicit PluginSurface(cdc::hal::IDisplay& display)
        : Adafruit_GFX(display.getWidth(), display.getHeight()), display_(display) {
        cp437(true);
    }
    void drawPixel(int16_t x, int16_t y, uint16_t color) override {
        if (x > 0 && y > 0 && x < width() - 1 && y < height() - 1) display_.drawPixel(x, y, color);
    }

private:
    cdc::hal::IDisplay& display_;
};

/// Layer whose frame the drawing calls since the last flush capture into.
const cdc::ui::IView* s_frameLayer = nullptr;

/// Captures the text one drawing call draws on `surface` into the plugin top
/// layer (ViewStack::pluginTopLayer()). Construct it after DrawAccess granted
/// the call, so the ViewStack lock is held.
class CaptureScope {
public:
    explicit CaptureScope(const PluginSurface& surface) {
        cdc::ui::TextCapture::instance().setTarget(static_cast<const Adafruit_GFX*>(&surface));
        const cdc::ui::IView* layer = cdc::ui::ViewStack::instance().pluginTopLayer();
        cdc::ui::TextCapture::instance().begin(layer, layer == s_frameLayer);
        s_frameLayer = layer;
    }
    ~CaptureScope() {
        cdc::ui::TextCapture::instance().end();
        auto* panel = static_cast<Gdey029T94*>(disp()->getNativeHandle());
        cdc::ui::TextCapture::instance().setTarget(static_cast<const Adafruit_GFX*>(panel));
    }
    CaptureScope(const CaptureScope&) = delete;
    CaptureScope& operator=(const CaptureScope&) = delete;
};

}  // namespace

extern "C" {

uint16_t host_display_width(void)
{
    auto* d = disp();
    return (allowed() && d) ? d->getWidth() : 0;
}

uint16_t host_display_height(void)
{
    auto* d = disp();
    return (allowed() && d) ? d->getHeight() : 0;
}

int host_display_clear(void)
{
    DrawAccess access;
    if (!access.ok()) return access.error();
    auto* d = disp();
    if (!d) return HOST_ERR_GENERIC;
    PluginSurface surface(*d);
    CaptureScope capture(surface);
    surface.fillScreen(EPD_WHITE);
    return HOST_OK;
}

int host_display_draw_pixel(int16_t x, int16_t y, uint16_t color)
{
    DrawAccess access;
    if (!access.ok()) return access.error();
    auto* d = disp();
    if (!d) return HOST_ERR_GENERIC;
    PluginSurface(*d).drawPixel(x, y, color);
    return HOST_OK;
}

int host_display_draw_line(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint16_t color)
{
    DrawAccess access;
    if (!access.ok()) return access.error();
    auto* d = disp();
    if (!d) return HOST_ERR_GENERIC;
    PluginSurface(*d).drawLine(x0, y0, x1, y1, color);
    return HOST_OK;
}

int host_display_draw_rect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color)
{
    DrawAccess access;
    if (!access.ok()) return access.error();
    auto* d = disp();
    if (!d) return HOST_ERR_GENERIC;
    PluginSurface(*d).drawRect(x, y, w, h, color);
    return HOST_OK;
}

int host_display_fill_rect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color)
{
    DrawAccess access;
    if (!access.ok()) return access.error();
    auto* d = disp();
    if (!d) return HOST_ERR_GENERIC;
    PluginSurface surface(*d);
    CaptureScope capture(surface);
    surface.fillRect(x, y, w, h, color);
    return HOST_OK;
}

int host_display_draw_text(int16_t x, int16_t y, const char* text, uint8_t size, uint16_t color)
{
    DrawAccess access;
    if (!access.ok()) return access.error();
    if (!text) return HOST_ERR_INVALID_ARG;
    auto* d = disp();
    if (!d) return HOST_ERR_GENERIC;
    PluginSurface surface(*d);
    CaptureScope capture(surface);
    surface.setTextSize(size ? size : 1);
    surface.setTextColor(color);
    surface.setCursor(x, y);
    cdc::ui::render::printText(&surface, cdc::plugin_manager::toDisplay(text).c_str());
    return HOST_OK;
}

// refresh_mode: 0 = FULL, 1 = PARTIAL, 2 = FAST (single-flash waveform).
// Plugins choose per flush. A FULL resets the HAL ghost escalation counters;
// a FAST resets the partial counter and counts towards the next forced FULL,
// so it can itself become FULL. Unknown values map to FULL.
int host_display_flush(uint8_t refresh_mode)
{
    DrawAccess access;
    if (!access.ok()) return access.error();
    auto* d = disp();
    if (!d) return HOST_ERR_GENERIC;
    cdc::hal::RefreshMode mode = cdc::hal::RefreshMode::FULL;
    if (refresh_mode == 1) mode = cdc::hal::RefreshMode::PARTIAL;
    else if (refresh_mode == 2) mode = cdc::hal::RefreshMode::FAST;
    cdc::ui::ViewStack::drawPluginFrame(d);
    d->flush(mode);
    s_frameLayer = nullptr;
    cdc::ui::ViewStack::instance().announceDrawn();
    return HOST_OK;
}

bool host_display_is_busy(void)
{
    auto* d = disp();
    return (allowed() && d) ? d->isBusy() : false;
}

// Backlight control is not framebuffer access, so - like host_ui_wink - it is
// NOT gated on the display_lowlevel capability, only on the foreground plugin
// of an unlocked badge. The value is applied live and is NOT persisted to NVS
// (the firmware persists only via saveBacklight()).
int host_display_set_backlight(uint16_t level)
{
    if (!cdc::plugin_manager::PluginUiState::callerMayUseUi()) return HOST_ERR_BUSY;
    auto* d = disp();
    if (!d) return HOST_ERR_GENERIC;
    d->setBacklight(level);  // clamped to the panel maximum inside the HAL
    return HOST_OK;
}

uint16_t host_display_get_backlight(void)
{
    auto* d = disp();
    return (d && cdc::plugin_manager::PluginUiState::callerMayUseUi()) ? d->getBacklight() : 0;
}

}  // extern "C"
