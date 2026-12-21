/**
 * \file
 * \brief Registration and lookup of the built-in menu actions.
 */

#include "cdc_os_ui/MenuActions.h"

#include <cstring>

namespace cdc::ui {

// Zero-initialized before any static constructor registers a table.
MenuActionTable* MenuActionTable::head_ = nullptr;

MenuActionTable::MenuActionTable(const MenuAction* actions, uint8_t count)
    : actions_(actions), count_(count), next_(head_) {
    head_ = this;
}

const MenuAction* MenuActionTable::find(const char* id) {
    if (!id) return nullptr;
    for (const MenuActionTable* t = head_; t; t = t->next_) {
        for (uint8_t i = 0; i < t->count_; ++i) {
            if (std::strcmp(t->actions_[i].id, id) == 0) return &t->actions_[i];
        }
    }
    return nullptr;
}

void MenuActionTable::forEach(void (*visit)(const MenuAction& action, void* context), void* context) {
    for (const MenuActionTable* t = head_; t; t = t->next_) {
        for (uint8_t i = 0; i < t->count_; ++i) visit(t->actions_[i], context);
    }
}

} // namespace cdc::ui
