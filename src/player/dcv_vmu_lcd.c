/*
   AVCast: Dreamcast VMU 48x32 LCD Now-Playing Display

   dcv_vmu_lcd.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

/** \file    dcv_vmu_lcd.c
    \brief   Compact 3x5 bitmap font renderer and throttled Maple LCD driver
             for the Dreamcast VMU secondary display.
*/

#include "dcv_vmu_lcd.h"
#include "dcv_vmu.h"

#include <ksma_fill.h>
#include <stdio.h>

#ifdef _arch_dreamcast
#include <dc/maple.h>
#include <dc/maple/vmu.h>
#endif

#define VMU_LCD_PITCH_X   4
#define VMU_LCD_TICK_US   125000ull /* ~8 Hz marquee scroll / clock refresh */
#define VMU_LCD_TITLE_GAP 16

/* ======================================================================== */
/* Compact 3x5 Bitmap Font (15 bits per glyph: row0 bits 14..12, etc.)      */
/* ======================================================================== */

static uint16_t glyph_3x5(char ch) {
    if (ch >= 'a' && ch <= 'z') {
        ch = (char)(ch - 32);
    }
    switch (ch) {
    case '0': return 0x7b6fu; /* 111 101 101 101 111 */
    case '1': return 0x2492u; /* 010 010 010 010 010 */
    case '2': return 0x73e7u; /* 111 001 111 100 111 */
    case '3': return 0x739fu; /* 111 001 111 001 111 */
    case '4': return 0x5bc9u; /* 101 101 111 001 001 */
    case '5': return 0x79cfu; /* 111 100 111 001 111 */
    case '6': return 0x79efu; /* 111 100 111 101 111 */
    case '7': return 0x7249u; /* 111 001 001 001 001 */
    case '8': return 0x7befu; /* 111 101 111 101 111 */
    case '9': return 0x7bcfu; /* 111 101 111 001 111 */
    case 'A': return 0x2bedu; /* 010 101 111 101 101 */
    case 'B': return 0x6b6eu; /* 110 101 110 101 110 */
    case 'C': return 0x7927u; /* 111 100 100 100 111 */
    case 'D': return 0x6b6eu; /* 110 101 101 101 110 */
    case 'E': return 0x79e7u; /* 111 100 111 100 111 */
    case 'F': return 0x79e4u; /* 111 100 111 100 100 */
    case 'G': return 0x796fu; /* 111 100 101 101 111 */
    case 'H': return 0x5bedu; /* 101 101 111 101 101 */
    case 'I': return 0x7497u; /* 111 010 010 010 111 */
    case 'J': return 0x124eu; /* 001 001 001 101 110 */
    case 'K': return 0x5b5au; /* 101 101 110 101 101 */
    case 'L': return 0x4927u; /* 100 100 100 100 111 */
    case 'M': return 0x5f6du; /* 101 111 101 101 101 */
    case 'N': return 0x6b6du; /* 110 101 101 101 101 */
    case 'O': return 0x7b6fu; /* 111 101 101 101 111 */
    case 'P': return 0x7be4u; /* 111 101 111 100 100 */
    case 'Q': return 0x7b6bu; /* 111 101 101 111 001 */
    case 'R': return 0x7be5u; /* 111 101 111 101 101 */
    case 'S': return 0x79cfu; /* 111 100 111 001 111 */
    case 'T': return 0x7492u; /* 111 010 010 010 010 */
    case 'U': return 0x5b6fu; /* 101 101 101 101 111 */
    case 'V': return 0x5b6au; /* 101 101 101 101 010 */
    case 'W': return 0x5b7du; /* 101 101 101 111 101 */
    case 'X': return 0x5aaau; /* 101 101 010 101 101 */
    case 'Y': return 0x5a92u; /* 101 101 010 010 010 */
    case 'Z': return 0x72a7u; /* 111 001 010 100 111 */
    case ':': return 0x0410u; /* 000 010 000 010 000 */
    case '-': return 0x01c0u; /* 000 000 111 000 000 */
    case '.': return 0x0002u; /* 000 000 000 000 010 */
    case '/': return 0x12a4u; /* 001 001 010 100 100 */
    case '*': return 0x0540u; /* 000 101 010 101 000 */
    default:  return 0x0000u;
    }
}

/* ======================================================================== */
/* 1bpp Framebuffer Primitives (MSB-first, top-left origin)                 */
/* ======================================================================== */

static inline void fb_set_px(uint8_t fb[DCV_VMU_LCD_BYTES], int x, int y, int on) {
    uint32_t idx;
    uint8_t mask;
    if (x < 0 || x >= (int)DCV_VMU_LCD_W || y < 0 || y >= (int)DCV_VMU_LCD_H) {
        return;
    }
    idx = (uint32_t)y * 6u + (uint32_t)(x >> 3);
    mask = (uint8_t)(0x80u >> (x & 7));
    if (on) {
        fb[idx] |= mask;
    } else {
        fb[idx] &= (uint8_t)~mask;
    }
}

static void fb_fill_rect(uint8_t fb[DCV_VMU_LCD_BYTES],
                         int x0, int y0, int x1, int y1, int on) {
    int y, x;
    for (y = y0; y <= y1; y++) {
        for (x = x0; x <= x1; x++) {
            fb_set_px(fb, x, y, on);
        }
    }
}

static void fb_draw_glyph(uint8_t fb[DCV_VMU_LCD_BYTES],
                          int x, int y, char ch, int on, int min_x, int max_x) {
    const uint16_t bits = glyph_3x5(ch);
    int r, c;
    for (r = 0; r < 5; r++) {
        for (c = 0; c < 3; c++) {
            const int px = x + c;
            if (px < min_x || px > max_x) continue;
            if (bits & (1u << (14 - (r * 3 + c)))) {
                fb_set_px(fb, px, y + r, on);
            }
        }
    }
}

static void fb_draw_text(uint8_t fb[DCV_VMU_LCD_BYTES],
                         int x, int y, const char *s, int on, int min_x, int max_x) {
    while (*s != '\0') {
        fb_draw_glyph(fb, x, y, *s++, on, min_x, max_x);
        x += VMU_LCD_PITCH_X;
    }
}

static int text_px_width(const char *s) {
    int n = 0;
    while (s && s[n] != '\0') n++;
    return (n > 0) ? (n * VMU_LCD_PITCH_X - 1) : 0;
}

static void format_time(char *dst, uint32_t cap, uint32_t sec, int negative) {
    const uint32_t h = sec / 3600u;
    const uint32_t m = (sec % 3600u) / 60u;
    const uint32_t s = sec % 60u;
    if (h > 0u) {
        snprintf(dst, cap, "%s%lu:%02lu:%02lu",
                 negative ? "-" : "",
                 (unsigned long)h, (unsigned long)m, (unsigned long)s);
    } else {
        snprintf(dst, cap, "%s%02lu:%02lu",
                 negative ? "-" : "",
                 (unsigned long)m, (unsigned long)s);
    }
}

/* ======================================================================== */
/* Public API                                                               */
/* ======================================================================== */

void dcv_vmu_lcd_init(dcv_vmu_lcd_t *lcd) {
    if (!lcd) return;
    KSMA_ZERO_OBJECT(lcd);
    shz_memset8(lcd->fb, 0u, DCV_VMU_LCD_BYTES);
    lcd->initialized = 1u;
}

void dcv_vmu_lcd_render(uint8_t out_fb[DCV_VMU_LCD_BYTES],
                        const char *title,
                        int32_t scroll_px,
                        uint32_t cur_sec,
                        uint32_t dur_sec,
                        int paused) {
    const char *safe_title = (title && title[0] != '\0') ? title : "AVCAST";
    const int tw = text_px_width(safe_title);
    const uint32_t rem_sec = (dur_sec > cur_sec) ? (dur_sec - cur_sec) : 0u;
    char cur_str[16];
    char rem_str[16];

    ksma_zero_bytes(out_fb, DCV_VMU_LCD_BYTES);

    /* 1. Inverted title header bar (y = 0..7) with smooth marquee scrolling */
    fb_fill_rect(out_fb, 0, 0, 47, 7, 1);
    if (tw <= 46) {
        const int tx = 1 + ((46 - tw) >> 1);
        fb_draw_text(out_fb, tx, 1, safe_title, 0, 1, 46);
    } else {
        const int span = tw + VMU_LCD_TITLE_GAP;
        int off = (int)(scroll_px % span);
        if (off < 0) off += span;
        fb_draw_text(out_fb, 1 - off, 1, safe_title, 0, 1, 46);
        fb_draw_text(out_fb, 1 - off + tw + 4, 1, "*", 0, 1, 46);
        fb_draw_text(out_fb, 1 - off + span, 1, safe_title, 0, 1, 46);
    }

    /* 2. Play/Pause glyph + elapsed timestamp (y = 10..14) */
    if (paused) {
        fb_fill_rect(out_fb, 1, 10, 2, 14, 1);
        fb_fill_rect(out_fb, 4, 10, 5, 14, 1);
    } else {
        fb_fill_rect(out_fb, 1, 10, 1, 14, 1);
        fb_fill_rect(out_fb, 2, 11, 2, 13, 1);
        fb_set_px(out_fb, 3, 12, 1);
    }
    format_time(cur_str, sizeof(cur_str), cur_sec, 0);
    {
        const int cw = text_px_width(cur_str);
        fb_draw_text(out_fb, 47 - cw, 10, cur_str, 1, 8, 46);
    }

    /* 3. Time remaining (y = 17..21) */
    format_time(rem_str, sizeof(rem_str), rem_sec, 1);
    {
        const int rw = text_px_width(rem_str);
        if (rem_sec < 3600u) {
            fb_draw_text(out_fb, 1, 17, "REM", 1, 1, 14);
        }
        fb_draw_text(out_fb, 47 - rw, 17, rem_str, 1, 1, 46);
    }

    /* 4. Mini progress bar (y = 25..29) */
    fb_fill_rect(out_fb, 1, 25, 46, 25, 1);
    fb_fill_rect(out_fb, 1, 29, 46, 29, 1);
    fb_fill_rect(out_fb, 1, 25, 1, 29, 1);
    fb_fill_rect(out_fb, 46, 25, 46, 29, 1);
    if (dur_sec > 0u) {
        float ratio = shz_clampf((float)cur_sec * shz_invf_fsrra((float)dur_sec), 0.0f, 1.0f);
        int fill_w = (int)(ratio * 44.0f + 0.5f);
        if (fill_w > 0) {
            if (fill_w > 44) fill_w = 44;
            fb_fill_rect(out_fb, 2, 26, 1 + fill_w, 28, 1);
        }
    }
}

void dcv_vmu_lcd_tick(dcv_vmu_lcd_t *lcd,
                      uint64_t now_us,
                      const char *title,
                      uint32_t cur_sec,
                      uint32_t dur_sec,
                      int paused) {
    uint32_t th, rem_sec;
    int changed, due;

    if (!lcd) return;
    th = dcv_vmu_hash(title ? title : "AVCAST");
    rem_sec = (dur_sec > cur_sec) ? (dur_sec - cur_sec) : 0u;
    changed = (!lcd->initialized) ||
              (th != lcd->title_hash) ||
              (cur_sec != lcd->last_cur_sec) ||
              (rem_sec != lcd->last_rem_sec) ||
              ((uint8_t)(paused ? 1u : 0u) != lcd->last_paused);
    due = (now_us >= lcd->last_update_us + VMU_LCD_TICK_US);
    if (!changed && !due) return;

    if (th != lcd->title_hash) {
        lcd->title_hash = th;
        lcd->scroll_px = 0;
    } else if (due) {
        lcd->scroll_px++;
    }

    lcd->last_update_us = now_us;
    lcd->last_cur_sec = cur_sec;
    lcd->last_rem_sec = rem_sec;
    lcd->last_paused = (uint8_t)(paused ? 1u : 0u);
    lcd->initialized = 1u;

    dcv_vmu_lcd_render(lcd->fb, title, lcd->scroll_px, cur_sec, dur_sec, paused);

#ifdef _arch_dreamcast
    {
        maple_device_t *dev;
        int i = 0;
        int sent_front = 0;
        while ((dev = maple_enum_type(i++, MAPLE_FUNC_LCD)) != NULL) {
            if (dev->unit == 1) {
                (void)vmu_draw_lcd_rotated(dev, lcd->fb);
                sent_front = 1;
            }
        }
        if (!sent_front) {
            dev = maple_enum_type(0, MAPLE_FUNC_LCD);
            if (dev) {
                (void)vmu_draw_lcd_rotated(dev, lcd->fb);
            }
        }
    }
#endif
}
