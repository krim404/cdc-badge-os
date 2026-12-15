/**
 * \file
 * \brief List menu of fixed entries around the entries modules register for
 *        one menu location.
 */

#include "AppUiInternal.h"

namespace cdc::ui {

void openModuleMenuItem(const core::ModuleMenuItem& item) {
    if (item.getView) {
        IView* view = item.getView();
        if (view) ViewStack::instance().push(view);
    } else if (item.onSelect) {
        item.onSelect();
    }
}

ModuleMenu::ModuleMenu(const char* titleKey, core::MenuLocation location,
                       const Entry* top, uint8_t topCount,
                       const Entry* bottom, uint8_t bottomCount)
    : titleKey_(titleKey), location_(location),
      top_(top), topCount_(topCount), bottom_(bottom), bottomCount_(bottomCount),
      topActions_(top, topCount), bottomActions_(bottom, bottomCount) {
    view_.setOnSelect(onSelect);
}

void ModuleMenu::show() {
    build();
    ViewStack::instance().push(&view_);
}

void ModuleMenu::rebuild() {
    view_.preservePosition();
    build();
}

void ModuleMenu::build() {
    uint8_t n = 0;
    auto addFixed = [&](const Entry& e) {
        items_[n++] = {menuActionLabel(e), e.glyph ? e.glyph() : uint8_t{0}, false, this, e.id};
    };

    for (uint8_t i = 0; i < topCount_; i++) addFixed(top_[i]);

    moduleCount_ = core::ModuleRegistry::instance().getMenuItems(
        location_, moduleItems_, MAX_ITEMS - topCount_ - bottomCount_);
    for (uint8_t i = 0; i < moduleCount_; i++) {
        items_[n++] = {moduleItems_[i].label, 0, false, this, moduleItems_[i].id};
    }

    for (uint8_t i = 0; i < bottomCount_; i++) addFixed(bottom_[i]);

    view_.init(ui::tr(titleKey_), items_, n);
    view_.setEmptyText(ui::tr("core.empty"));
}

void ModuleMenu::onSelect(uint16_t index, void* userData) {
    static_cast<ModuleMenu*>(userData)->select(index);
}

void ModuleMenu::select(uint16_t index) {
    if (index < topCount_) {
        top_[index].run();
        return;
    }
    index -= topCount_;
    if (index < moduleCount_) {
        openModuleMenuItem(moduleItems_[index]);
        return;
    }
    index -= moduleCount_;
    if (index < bottomCount_) bottom_[index].run();
}

} // namespace cdc::ui
