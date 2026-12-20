// SPDX-License-Identifier: Apache-2.0

#include "app_rhythm_text.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "ft2build.h"
#include FT_FREETYPE_H

static const char *TAG = "app.text";

/* Embedded Noto Sans SC subset (SIL OFL 1.1, license in assets/OFL.txt): ASCII,
 * Latin-1 and Extended-A/B, Greek, Cyrillic, symbols, GB2312 Chinese, JIS X 0208
 * Japanese kanji/kana and half/full-width forms, placed in flash by EMBED_FILES
 * in the component that shows song titles. */
extern const uint8_t _binary_font_cjk_ttf_start[];
extern const uint8_t _binary_font_cjk_ttf_end[];

#define TEXT_MAX_CODEPOINTS 64
#define TEXT_PAD_Y 1

static FT_Library s_library;
static FT_Face s_face;
static bool s_tried;

static inline int fixed_to_px(FT_Pos value)
{
    return (int)((value + (value >= 0 ? 32 : -32)) >> 6);
}

static int decode_utf8(const char *text, uint32_t *out, int max_count)
{
    const uint8_t *p = (const uint8_t *)text;
    int count = 0;
    while (*p && count < max_count) {
        uint32_t cp = *p++;
        if (cp < 0x80u) {
            /* keep */
        } else if ((cp & 0xE0u) == 0xC0u && (p[0] & 0xC0u) == 0x80u) {
            cp = ((cp & 0x1Fu) << 6) | (p[0] & 0x3Fu);
            p += 1;
        } else if ((cp & 0xF0u) == 0xE0u && (p[0] & 0xC0u) == 0x80u &&
                   (p[1] & 0xC0u) == 0x80u) {
            cp = ((cp & 0x0Fu) << 12) | ((uint32_t)(p[0] & 0x3Fu) << 6) |
                 (p[1] & 0x3Fu);
            p += 2;
        } else if ((cp & 0xF8u) == 0xF0u && (p[0] & 0xC0u) == 0x80u &&
                   (p[1] & 0xC0u) == 0x80u && (p[2] & 0xC0u) == 0x80u) {
            cp = ((cp & 0x07u) << 18) | ((uint32_t)(p[0] & 0x3Fu) << 12) |
                 ((uint32_t)(p[1] & 0x3Fu) << 6) | (p[2] & 0x3Fu);
            p += 3;
        } else {
            cp = '?';
        }
        if (cp < 0x20u) {
            cp = ' ';
        }
        out[count++] = cp;
    }
    return count;
}

static int advance_of(uint32_t cp)
{
    if (FT_Load_Char(s_face, cp, FT_LOAD_DEFAULT) != 0) {
        return 0;
    }
    return fixed_to_px(s_face->glyph->advance.x);
}

static bool has_glyph(uint32_t cp)
{
    return FT_Get_Char_Index(s_face, cp) != 0;
}

static int ellipsis_width(uint32_t *out, int *out_count)
{
    if (has_glyph(0x2026u)) {
        out[0] = 0x2026u;
        *out_count = 1;
        return advance_of(0x2026u);
    }
    out[0] = '.';
    out[1] = '.';
    out[2] = '.';
    *out_count = 3;
    return advance_of('.') * 3;
}

bool app_rhythm_text_init(void)
{
    if (s_face != NULL) {
        return true;
    }
    if (s_tried) {
        return false;
    }
    s_tried = true;
    const size_t font_size =
        (size_t)(_binary_font_cjk_ttf_end - _binary_font_cjk_ttf_start);
    if (font_size < 1024u) {
        ESP_LOGE(TAG, "embedded font missing");
        return false;
    }
    if (FT_Init_FreeType(&s_library) != 0) {
        ESP_LOGE(TAG, "FreeType init failed");
        return false;
    }
    if (FT_New_Memory_Face(s_library, _binary_font_cjk_ttf_start, (FT_Long)font_size,
                           0, &s_face) != 0) {
        ESP_LOGE(TAG, "font face load failed (%u bytes)", (unsigned)font_size);
        s_face = NULL;
        return false;
    }
    ESP_LOGI(TAG, "CJK font ready (%u bytes, %ld glyphs)", (unsigned)font_size,
             (long)s_face->num_glyphs);
    return true;
}

int app_rhythm_text_height(int px)
{
    if (s_face == NULL) {
        return px + 4;
    }
    if (FT_Set_Pixel_Sizes(s_face, 0, (FT_UInt)px) != 0) {
        return px + 4;
    }
    int ascent = fixed_to_px(s_face->size->metrics.ascender);
    int descent = fixed_to_px(s_face->size->metrics.descender);
    if (ascent <= 0) {
        ascent = px;
    }
    if (descent > 0) {
        descent = 0;
    }
    return ascent - descent + 2 * TEXT_PAD_Y + 1;
}

bool app_rhythm_text_render(const char *utf8, int px, int max_width,
                            rhythm_text_bitmap_t *out)
{
    if (out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (utf8 == NULL || px <= 0) {
        return false;
    }
    if (!app_rhythm_text_init()) {
        return false;
    }
    if (FT_Set_Pixel_Sizes(s_face, 0, (FT_UInt)px) != 0) {
        return false;
    }

    uint32_t cps[TEXT_MAX_CODEPOINTS];
    int count = decode_utf8(utf8, cps, TEXT_MAX_CODEPOINTS);
    if (count <= 0) {
        return false;
    }

    int advances[TEXT_MAX_CODEPOINTS];
    int pen[TEXT_MAX_CODEPOINTS + 1];
    pen[0] = 0;
    for (int i = 0; i < count; ++i) {
        advances[i] = has_glyph(cps[i]) ? advance_of(cps[i]) : advance_of(' ');
        pen[i + 1] = pen[i] + advances[i];
    }

    int fit = count;
    bool truncated = false;
    if (max_width > 0 && pen[count] > max_width) {
        truncated = true;
        /* Find how many characters fit once an ellipsis is appended. */
        uint32_t ell_cps[3];
        int ell_count = 0;
        const int ell_w = ellipsis_width(ell_cps, &ell_count);
        const int budget = max_width > ell_w ? max_width - ell_w : 0;
        fit = 0;
        while (fit < count && pen[fit + 1] <= budget) {
            ++fit;
        }
        if (fit >= count) {
            truncated = false;
        }
    }
    if (fit <= 0 && !truncated) {
        return false;
    }

    const int ascent = fixed_to_px(s_face->size->metrics.ascender) > 0
                           ? fixed_to_px(s_face->size->metrics.ascender)
                           : px;
    int descent = fixed_to_px(s_face->size->metrics.descender);
    if (descent > 0) {
        descent = 0;
    }
    const int height = ascent - descent + 2 * TEXT_PAD_Y + 1;
    const int baseline = TEXT_PAD_Y + ascent;

    uint32_t ell_cps[3] = {0};
    int ell_count = 0;
    int width = pen[fit];
    if (truncated) {
        const int ell_w = ellipsis_width(ell_cps, &ell_count);
        width = pen[fit] + ell_w;
        if (max_width > 0 && width > max_width) {
            width = max_width;
        }
    }
    if (width <= 0) {
        return false;
    }

    uint8_t *alpha = heap_caps_calloc(1, (size_t)width * (size_t)height,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (alpha == NULL) {
        alpha = heap_caps_calloc(1, (size_t)width * (size_t)height,
                                 MALLOC_CAP_8BIT);
    }
    if (alpha == NULL) {
        ESP_LOGW(TAG, "no memory for %dx%d text", width, height);
        return false;
    }

    int x = 0;
    const int total = fit + (truncated ? ell_count : 0);
    for (int i = 0; i < total; ++i) {
        const uint32_t cp = i < fit ? cps[i] : ell_cps[i - fit];
        /* A missing glyph would otherwise rasterise glyph 0 (.notdef), which is
         * the tofu box; leave its space advance blank instead. */
        if (!has_glyph(cp)) {
            x += advance_of(' ');
            continue;
        }
        if (FT_Load_Char(s_face, cp, FT_LOAD_RENDER) != 0) {
            continue;
        }
        const FT_GlyphSlot glyph = s_face->glyph;
        const int adv = fixed_to_px(glyph->advance.x);
        if (cp != ' ' && glyph->bitmap.buffer != NULL && glyph->bitmap.rows > 0 &&
            glyph->bitmap.width > 0) {
            const int gx = x + glyph->bitmap_left;
            const int gy = baseline - glyph->bitmap_top;
            const int pitch = glyph->bitmap.pitch >= 0 ? glyph->bitmap.pitch
                                                       : -glyph->bitmap.pitch;
            const int gw = (int)glyph->bitmap.width;
            const int gh = (int)glyph->bitmap.rows;
            for (int row = 0; row < gh; ++row) {
                const int dy = gy + row;
                if (dy < 0 || dy >= height) {
                    continue;
                }
                const uint8_t *src = glyph->bitmap.buffer + row * pitch;
                for (int col = 0; col < gw; ++col) {
                    const int dx = gx + col;
                    if (dx < 0 || dx >= width) {
                        continue;
                    }
                    const uint8_t a = src[col];
                    uint8_t *dst = &alpha[(size_t)dy * width + dx];
                    if (a > *dst) {
                        *dst = a;
                    }
                }
            }
        }
        x += adv;
        if (truncated && i + 1 == fit) {
            /* Make sure the ellipsis may overlap the previous advance slightly. */
        }
    }

    out->alpha = alpha;
    out->width = width;
    out->height = height;
    return true;
}

void app_rhythm_text_free(rhythm_text_bitmap_t *bitmap)
{
    if (bitmap == NULL) {
        return;
    }
    if (bitmap->alpha != NULL) {
        heap_caps_free(bitmap->alpha);
    }
    memset(bitmap, 0, sizeof(*bitmap));
}
