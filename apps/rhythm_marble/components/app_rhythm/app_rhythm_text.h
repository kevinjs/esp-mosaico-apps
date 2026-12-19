// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** One rasterised line of UTF-8 text: 8-bit coverage per pixel in PSRAM. */
typedef struct {
    uint8_t *alpha;
    int width;
    int height;
} rhythm_text_bitmap_t;

/** Loads the embedded CJK font. Safe to call more than once. */
bool app_rhythm_text_init(void);

/** Rasterises one line of UTF-8 text at `px` pixels, truncating with an ellipsis
 * when it is wider than `max_width`. A `max_width` of 0 or less disables
 * truncation and returns the whole line (used for marquee scrolling). The
 * caller owns `out` until it is passed to app_rhythm_text_free(). Covered
 * pixels hold 0..255 alpha. Returns false when the font is unavailable or
 * allocation fails. */
bool app_rhythm_text_render(const char *utf8, int px, int max_width,
                            rhythm_text_bitmap_t *out);

/** Frees the bitmap storage and clears the struct. */
void app_rhythm_text_free(rhythm_text_bitmap_t *bitmap);

/** Height in pixels a line rendered at `px` will occupy. */
int app_rhythm_text_height(int px);

#ifdef __cplusplus
}
#endif
