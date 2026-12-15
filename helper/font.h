#pragma once

#include <stdint.h>

#define FONT_WIDTH 5
#define FONT_HEIGHT 7

// Rows top to bottom; bit 4 is the leftmost column. Lowercase maps to uppercase,
// and characters without a glyph draw as blanks.
const uint8_t* font_glyph(char c);
