/* Standalone adapter for the generated Spleen bitmap, no cp_boot dependency. */
#pragma once

#include <stdint.h>

typedef struct {
    uint8_t width;
    uint8_t height;
    uint16_t first;
    uint16_t count;
    const uint8_t *bitmap; /* One byte per row, MSB at the left. */
} td_font_t;

extern const td_font_t td_font_spleen_5x8;

static inline const uint8_t *td_font_glyph(const td_font_t *font, uint32_t code)
{
    if (code < font->first || code >= (uint32_t)font->first + font->count) {
        code = '?';
    }
    return font->bitmap + (code - font->first) * font->height;
}
