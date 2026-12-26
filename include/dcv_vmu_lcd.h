/*
   AVCast: Dreamcast VMU 48x32 LCD Now-Playing Display

   dcv_vmu_lcd.h
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

/** \file    dcv_vmu_lcd.h
    \brief   Live 48x32 monochrome VMU LCD renderer displaying a scrolling video
             title header, Play/Pause icon, elapsed timestamp, time remaining,
             and a mini progress bar.
*/

#ifndef DCV_VMU_LCD_HEADER_H
#define DCV_VMU_LCD_HEADER_H

#include <stdint.h>
#include <sh4zam/shz_sh4zam.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DCV_VMU_LCD_W     48u   /**< VMU screen width in pixels. */
#define DCV_VMU_LCD_H     32u   /**< VMU screen height in pixels. */
#define DCV_VMU_LCD_BYTES 192u  /**< 48x32 1bpp framebuffer size (6 * 32 bytes). */

/* ======================================================================== */
/* VMU LCD State                                                            */
/* ======================================================================== */

/** \brief Persistent state for throttled VMU LCD marquee updates. */
typedef struct dcv_vmu_lcd {
    uint8_t  fb[DCV_VMU_LCD_BYTES] SHZ_ALIGNAS(8); /**< 48x32 1bpp top-left MSB-first. */
    uint64_t last_update_us;                        /**< Timestamp of last push to Maple. */
    int32_t  scroll_px;                             /**< Current title marquee offset (px). */
    uint32_t title_hash;                            /**< FNV-1a hash of active title. */
    uint32_t last_cur_sec;                          /**< Last rendered elapsed seconds. */
    uint32_t last_rem_sec;                          /**< Last rendered remaining seconds. */
    uint8_t  last_paused;                           /**< Last rendered pause state. */
    uint8_t  initialized;                           /**< Non-zero after first init. */
    uint8_t  pad[2];
} dcv_vmu_lcd_t;

/* ======================================================================== */
/* Public API                                                               */
/* ======================================================================== */

/** \brief Initialize VMU LCD state and clear the 48x32 framebuffer. */
void dcv_vmu_lcd_init(dcv_vmu_lcd_t *lcd);

/** \brief Render one 48x32 1bpp frame (top-left MSB-first for vmu_draw_lcd_rotated). */
void dcv_vmu_lcd_render(uint8_t out_fb[DCV_VMU_LCD_BYTES],
                        const char *title,
                        int32_t scroll_px,
                        uint32_t cur_sec,
                        uint32_t dur_sec,
                        int paused);

/** \brief Throttled (~8 Hz) update that scrolls the title and pushes to connected VMUs. */
void dcv_vmu_lcd_tick(dcv_vmu_lcd_t *lcd,
                      uint64_t now_us,
                      const char *title,
                      uint32_t cur_sec,
                      uint32_t dur_sec,
                      int paused);

#ifdef __cplusplus
}
#endif

#endif /* DCV_VMU_LCD_HEADER_H */
