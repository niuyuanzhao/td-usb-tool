/* Host-only tests; no ESP-IDF, GPIO, USB, or device access.
 * cc -std=c11 -Wall -Wextra -Werror -I. -Ifonts tests/test_pure.c \
 *    fonts/spleen_5x8.c -o tests/test_pure && tests/test_pure
 * Run from components/td_board; remove tests/test_pure afterwards.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "td_font.h"

static void test_font(void)
{
    const td_font_t *font = &td_font_spleen_5x8;
    assert(font->width == 5 && font->height == 8);
    assert(font->first == 32 && font->count == 95);
    for (unsigned ch = 32; ch < 127; ++ch) {
        const uint8_t *glyph = td_font_glyph(font, ch);
        assert(glyph == font->bitmap + (ch - 32) * 8);
        for (int y = 0; y < 8; ++y) {
            assert((glyph[y] & 7) == 0);
        }
    }
    for (int y = 0; y < 8; ++y) {
        assert(td_font_glyph(font, ' ')[y] == 0);
    }
    assert(td_font_glyph(font, 0) == td_font_glyph(font, '?'));
    assert(td_font_glyph(font, 127) == td_font_glyph(font, '?'));
    assert(td_font_glyph(font, 255) == td_font_glyph(font, '?'));
    assert(td_font_glyph(font, UINT32_MAX) == td_font_glyph(font, '?'));
    assert(td_font_glyph(font, 'A')[4] == 0xf0);
}

int main(void)
{
    test_font();
    puts("td_board pure tests passed");
    return 0;
}
