/**
 * \file gdey029T94.h
 * \brief Host build: the drawing calls of ContextMenuView as no-ops.
 */
#pragma once
#include <cstdint>

#define EPD_BLACK 0x0000
#define EPD_WHITE 0xFFFF

class Adafruit_GFX {};

class Gdey029T94 : public Adafruit_GFX {
public:
    void getTextBounds(const char*, int16_t, int16_t, int16_t* x1, int16_t* y1, uint16_t* w,
                       uint16_t* h) {
        *x1 = 0;
        *y1 = 0;
        *w = 0;
        *h = 0;
    }
    void setTextColor(uint16_t) {}
    void setCursor(int16_t, int16_t) {}
    void fillRect(int16_t, int16_t, int16_t, int16_t, uint16_t) {}
    void drawRect(int16_t, int16_t, int16_t, int16_t, uint16_t) {}
    void drawFastHLine(int16_t, int16_t, int16_t, uint16_t) {}
    void fillTriangle(int16_t, int16_t, int16_t, int16_t, int16_t, int16_t, uint16_t) {}
};
