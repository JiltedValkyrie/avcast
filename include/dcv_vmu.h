/*
   AVCast: 8 Glossy Color Themes & Dreamcast VMU Save/Bookmark State

   dcv_vmu.h
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

#ifndef DCV_VMU_H
#define DCV_VMU_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DCV_THEME_COUNT     8u
#define DCV_VMU_MAGIC       0x31435641u /* 'AVC1' */
#define DCV_VMU_VERSION     1u
#define DCV_VMU_MARKS_MAX   8u

typedef struct dcv_theme {
    const char *name;
    uint32_t    bg_tint;        /* Translucent overlay tint on backdrop */
    uint32_t    panel_bg;       /* Main bar/panel glass fill */
    uint32_t    panel_dark;     /* Darker inner panel (playlist/info) */
    uint32_t    border;         /* Panel border */
    uint32_t    btn_bg;         /* Unfocused button fill */
    uint32_t    btn_border;     /* Unfocused button border */
    uint32_t    btn_foc_bg;     /* Focused button fill */
    uint32_t    btn_foc_glow;   /* Focused button outer glow */
    uint32_t    btn_foc_border; /* Focused button border */
    uint32_t    accent;         /* Scrubber played bar & highlights */
    uint32_t    sel_bg;         /* Active playlist row fill */
} dcv_theme_t;

typedef struct dcv_vmu_mark {
    uint32_t path_hash;
    uint32_t pos_sec;
    uint64_t byte_off;
} dcv_vmu_mark_t;

typedef struct dcv_vmu_state {
    uint32_t       magic;
    uint16_t       version;
    uint8_t        theme_idx;
    uint8_t        loop_mode;
    uint8_t        audio_mode;
    uint8_t        pad[3];
    uint32_t       last_track_idx;
    uint32_t       last_path_hash;
    dcv_vmu_mark_t marks[DCV_VMU_MARKS_MAX];
} dcv_vmu_state_t;

const dcv_theme_t *dcv_theme_get(uint32_t idx);
uint32_t dcv_vmu_hash(const char *path);
void dcv_vmu_init_defaults(dcv_vmu_state_t *st);
void dcv_vmu_set_mark(dcv_vmu_state_t *st, const char *path,
                      uint32_t pos_sec, uint64_t byte_off);
int dcv_vmu_find_mark(const dcv_vmu_state_t *st, const char *path,
                      uint32_t *out_sec, uint64_t *out_byte_off);

#ifdef _arch_dreamcast
int dcv_vmu_find_path(char *out_path, uint32_t cap);
int dcv_vmu_load(dcv_vmu_state_t *st);
int dcv_vmu_save(const dcv_vmu_state_t *st);
#else
static inline int dcv_vmu_load(dcv_vmu_state_t *st) { (void)st; return -1; }
static inline int dcv_vmu_save(const dcv_vmu_state_t *st) { (void)st; return -1; }
#endif

#ifdef __cplusplus
}
#endif

#endif /* DCV_VMU_H */
