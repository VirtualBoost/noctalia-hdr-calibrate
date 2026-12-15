#pragma once

#include <stdint.h>

#define FONT_WIDTH 5
#define FONT_HEIGHT 7

#define FONT_MARK_HEIGHT 3

struct font_glyph {
  uint32_t c;
  uint8_t rows[FONT_HEIGHT];          // top to bottom; bit 4 is the leftmost column
  uint8_t mark[FONT_MARK_HEIGHT];     // drawn just above the cell: Å's ring, Ä's and Ö's dots
};

// Takes a Unicode code point: ASCII plus Å, Ä and Ö. Lowercase maps to
// uppercase, and characters without a glyph draw as blanks.
const struct font_glyph* font_glyph(uint32_t codepoint);
