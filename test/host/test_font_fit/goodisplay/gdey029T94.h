/**
 * \file gdey029T94.h
 * \brief Host build: the panel driver as an Adafruit_GFX that draws nothing.
 */
#pragma once
#include "../../../../components/Adafruit-GFX/Adafruit_GFX.h"

#define EPD_BLACK 0x0000
#define EPD_WHITE 0xFFFF

class Gdey029T94 : public Adafruit_GFX {
public:
    Gdey029T94(int16_t w, int16_t h) : Adafruit_GFX(w, h) {}
    void drawPixel(int16_t, int16_t, uint16_t) override {}
};
