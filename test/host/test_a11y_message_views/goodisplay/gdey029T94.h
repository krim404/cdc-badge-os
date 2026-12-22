/**
 * \file gdey029T94.h
 * \brief Host build: the drawing calls of the message views as no-ops.
 */
#pragma once
#include <cstdint>
#include <gfxfont.h>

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
    void fillScreen(uint16_t) {}
    void setFont(const GFXfont*) {}
    void setTextSize(uint8_t) {}
    void setTextColor(uint16_t) {}
    void setCursor(int16_t, int16_t) {}
    void print(char) {}
    void print(const char*) {}
    void fillRect(int16_t, int16_t, int16_t, int16_t, uint16_t) {}
    void drawLine(int16_t, int16_t, int16_t, int16_t, uint16_t) {}
    void drawCircle(int16_t, int16_t, int16_t, uint16_t) {}
    void drawTriangle(int16_t, int16_t, int16_t, int16_t, int16_t, int16_t, uint16_t) {}
    void fillTriangle(int16_t, int16_t, int16_t, int16_t, int16_t, int16_t, uint16_t) {}
    void drawBitmap(int16_t, int16_t, const uint8_t*, int16_t, int16_t, uint16_t) {}
};
