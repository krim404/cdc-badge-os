/**
 * \file
 * \brief I18n for host tests whose tr() returns the English text of a core
 *        key (the firmware's core table, CoreStrings.inc) and the key itself
 *        for any other key.
 */
#pragma once

#include "cdc_ui/I18n.h"

#include <cstring>

namespace cdc::ui {

#ifndef APP_VERSION
#define APP_VERSION "0.0.0"
#endif

namespace {
#include "../../../components/cdc_ui/src/CoreStrings.inc"
}  // namespace

I18n::I18n() = default;

I18n& I18n::instance() {
    static I18n i18n;
    return i18n;
}

const char* I18n::tr(const char* key) const {
    for (const I18nEntry& e : kCoreStrings) {
        if (strcmp(e.key, key) == 0) return e.en;
    }
    return key;
}

}  // namespace cdc::ui
