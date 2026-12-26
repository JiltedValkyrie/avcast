/*
   AVCast: 8 Glossy Color Themes & Dreamcast VMU Save/Bookmark State

   dcv_vmu.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

#include "dcv_vmu.h"

#include <ksma_fill.h>
#include <sh4zam/shz_sh4zam.h>
#include <stdio.h>

#ifdef _arch_dreamcast
#include <dc/maple.h>
#include <dc/vmu_pkg.h>
#include <kos/fs.h>
#include <stdlib.h>
#endif

static const dcv_theme_t g_themes[DCV_THEME_COUNT] = {
    { /* 0: Blue (Classic Dreamcast) */
      "Blue",    0x00000000u, 0xba123486u, 0xbc0e286cu, 0xc894ceffu,
      0xb8184098u, 0xb08ec2f8u, 0xe02a78e8u, 0x8060d0ffu, 0xffdaf6ffu,
      0xff4bc3ffu, 0xb8306ac0u },
    { /* 1: Orange (Dreamcast Swirl) */
      "Orange",  0x506a2400u, 0xba7c2c0au, 0xbc4a1a06u, 0xc8ffb47au,
      0xb88e380eu, 0xb0f8b478u, 0xe0e86218u, 0x80ff9a3cu, 0xffffe6c8u,
      0xffff8428u, 0xb8c05212u },
    { /* 2: Emerald */
      "Emerald", 0x50004824u, 0xba0e5c34u, 0xbc083a22u, 0xc880f0b4u,
      0xb8147040u, 0xb078e4a8u, 0xe01ea85cu, 0x8044e88cu, 0xffd2ffe4u,
      0xff3ce888u, 0xb81c884cu },
    { /* 3: Crimson */
      "Crimson", 0x505a0818u, 0xba741628u, 0xbc460c18u, 0xc8ff90a4u,
      0xb8881e34u, 0xb0f48096u, 0xe0d82c4au, 0x80ff5874u, 0xffffd8e0u,
      0xffff4c68u, 0xb8b0243eu },
    { /* 4: Violet */
      "Violet",  0x5034105eu, 0xba481c86u, 0xbc2a1054u, 0xc8d2a2ffu,
      0xb85c26a0u, 0xb0c894f8u, 0xe08e3ce0u, 0x80c070ffu, 0xffeedaffu,
      0xffb468ffu, 0xb87630b8u },
    { /* 5: Teal */
      "Teal",    0x50003c46u, 0xba0e5c68u, 0xbc083840u, 0xc886f0f8u,
      0xb812707eu, 0xb078dce8u, 0xe01ca0b4u, 0x8048e8f8u, 0xffd6fcffu,
      0xff3ce6f2u, 0xb81e8290u },
    { /* 6: Gold */
      "Gold",    0x50463200u, 0xba684c10u, 0xbc402e08u, 0xc8ffe08au,
      0xb87e5c16u, 0xb0f2d074u, 0xe0c89620u, 0x80ffd24au, 0xfffff4c8u,
      0xffffcc38u, 0xb8a47a18u },
    { /* 7: Mono */
      "Mono",    0x68141820u, 0xba2c323cu, 0xbc1c2028u, 0xc8d4dce8u,
      0xb83c424eu, 0xb0b8c0d0u, 0xe0687082u, 0x80c8d0e0u, 0xffffffffu,
      0xffe0e8f4u, 0xb8545c6cu },
};

const dcv_theme_t *dcv_theme_get(uint32_t idx) {
    return &g_themes[idx % DCV_THEME_COUNT];
}

uint32_t dcv_vmu_hash(const char *path) {
    uint32_t h = 2166136261u;
    if (!path) return 0u;
    while (*path != '\0') {
        uint8_t c = (uint8_t)(*path++);
        if (c >= 'a' && c <= 'z') c = (uint8_t)(c - 32u);
        h ^= (uint32_t)c;
        h *= 16777619u;
    }
    return h ? h : 1u;
}

void dcv_vmu_init_defaults(dcv_vmu_state_t *st) {
    KSMA_ZERO_OBJECT(st);
    st->magic = DCV_VMU_MAGIC;
    st->version = DCV_VMU_VERSION;
    st->theme_idx = 0u;
    st->loop_mode = 2u; /* LOOP_ALL */
    st->audio_mode = 0u; /* STEREO */
}

void dcv_vmu_set_mark(dcv_vmu_state_t *st, const char *path,
                      uint32_t pos_sec, uint64_t byte_off) {
    const uint32_t h = dcv_vmu_hash(path);
    uint32_t i, empty = DCV_VMU_MARKS_MAX;

    if (!st || h == 0u) return;
    st->last_path_hash = h;

    for (i = 0u; i < DCV_VMU_MARKS_MAX; i++) {
        if (st->marks[i].path_hash == h) {
            st->marks[i].pos_sec = pos_sec;
            st->marks[i].byte_off = byte_off;
            return;
        }
        if (empty == DCV_VMU_MARKS_MAX && st->marks[i].path_hash == 0u) {
            empty = i;
        }
    }
    if (empty == DCV_VMU_MARKS_MAX) {
        /* Rotate slot 0 out */
        for (i = 0u; i + 1u < DCV_VMU_MARKS_MAX; i++) {
            st->marks[i] = st->marks[i + 1u];
        }
        empty = DCV_VMU_MARKS_MAX - 1u;
    }
    st->marks[empty].path_hash = h;
    st->marks[empty].pos_sec = pos_sec;
    st->marks[empty].byte_off = byte_off;
}

int dcv_vmu_find_mark(const dcv_vmu_state_t *st, const char *path,
                      uint32_t *out_sec, uint64_t *out_byte_off) {
    const uint32_t h = dcv_vmu_hash(path);
    uint32_t i;
    if (!st || h == 0u) return 0;
    for (i = 0u; i < DCV_VMU_MARKS_MAX; i++) {
        if (st->marks[i].path_hash == h) {
            if (out_sec) *out_sec = st->marks[i].pos_sec;
            if (out_byte_off) *out_byte_off = st->marks[i].byte_off;
            return 1;
        }
    }
    return 0;
}

#ifdef _arch_dreamcast

static const uint16_t g_vmu_pal[16] = {
    0xf128u, 0xf46cu, 0xfd8eu, 0xffffu,
    0xf4bcu, 0xf248u, 0xf888u, 0xfaacu,
    0xf000u, 0xf000u, 0xf000u, 0xf000u,
    0xf000u, 0xf000u, 0xf000u, 0xf000u
};

static void build_vmu_icon(uint8_t out[512]) {
    uint32_t y, x;
    shz_memset8(out, 0u, 512u);
    for (y = 0u; y < 32u; y++) {
        for (x = 0u; x < 32u; x++) {
            uint8_t c = 0u;
            /* Vertical filmstrip matching AVCast logo */
            if (x >= 8u && x <= 23u && y >= 2u && y <= 29u) {
                c = 1u;
                if (x >= 11u && x <= 20u && ((y >= 5u && y <= 14u) || (y >= 17u && y <= 26u))) {
                    c = 4u;
                } else if ((x == 9u || x == 22u) && (y % 4u == 1u || y % 4u == 2u)) {
                    c = 3u;
                }
            }
            out[y * 16u + (x >> 1)] |= (x & 1u) ? c : (uint8_t)(c << 4);
        }
    }
}

int dcv_vmu_find_path(char *out_path, uint32_t cap) {
    maple_device_t *dev = maple_enum_type(0, MAPLE_FUNC_MEMCARD);
    if (!dev || !out_path || cap < 20u) {
        return -1;
    }
    snprintf(out_path, cap, "/vmu/%c%d/AVCAST", 'a' + dev->port, dev->unit);
    return 0;
}

int dcv_vmu_load(dcv_vmu_state_t *st) {
    char path[32];
    file_t fd;
    ssize_t sz;
    uint8_t *buf;
    vmu_pkg_t pkg;

    dcv_vmu_init_defaults(st);
    if (dcv_vmu_find_path(path, sizeof(path)) != 0) {
        return -1;
    }
    fd = fs_open(path, O_RDONLY | O_META);
    if (fd < 0) {
        return -1;
    }
    sz = (ssize_t)fs_total(fd);
    if (sz <= 0 || sz > 8192) {
        fs_close(fd);
        return -1;
    }
    buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) {
        fs_close(fd);
        return -1;
    }
    if (fs_read(fd, buf, (size_t)sz) != sz) {
        free(buf);
        fs_close(fd);
        return -1;
    }
    fs_close(fd);

    if (vmu_pkg_parse(buf, (size_t)sz, &pkg) == 0 &&
        pkg.data_len >= (int)sizeof(dcv_vmu_state_t)) {
        shz_memcpy(st, pkg.data, sizeof(dcv_vmu_state_t));
    } else if ((size_t)sz >= sizeof(dcv_vmu_state_t)) {
        /* Fallback for previously saved files without O_META header wrapping. */
        shz_memcpy(st, buf, sizeof(dcv_vmu_state_t));
    } else {
        free(buf);
        return -1;
    }
    free(buf);

    if (st->magic != DCV_VMU_MAGIC || st->version != DCV_VMU_VERSION) {
        dcv_vmu_init_defaults(st);
        return -1;
    }
    st->theme_idx %= DCV_THEME_COUNT;
    if (st->loop_mode >= 3u) st->loop_mode = 2u;
    if (st->audio_mode >= 3u) st->audio_mode = 0u;
    return 0;
}

int dcv_vmu_save(const dcv_vmu_state_t *st) {
    char path[32];
    uint8_t icon[512] SHZ_ALIGNAS(8);
    vmu_pkg_t pkg;
    uint8_t *pkg_buf = NULL;
    int pkg_sz = 0;
    file_t fd;
    uint32_t i;

    if (!st || dcv_vmu_find_path(path, sizeof(path)) != 0) {
        return -1;
    }

    KSMA_ZERO_OBJECT(&pkg);
    snprintf(pkg.desc_short, sizeof(pkg.desc_short), "AVCast Save");
    snprintf(pkg.desc_long, sizeof(pkg.desc_long), "AVCast Theme & Bookmarks");
    snprintf(pkg.app_id, sizeof(pkg.app_id), "AVCAST");
    pkg.icon_cnt = 1;
    pkg.icon_anim_speed = 0;
    pkg.eyecatch_type = VMUPKG_EC_NONE;
    for (i = 0u; i < 16u; i++) {
        pkg.icon_pal[i] = g_vmu_pal[i];
    }
    build_vmu_icon(icon);
    pkg.icon_data = icon;
    pkg.data_len = (int)sizeof(dcv_vmu_state_t);
    pkg.data = (const uint8_t *)st;

    if (vmu_pkg_build(&pkg, &pkg_buf, &pkg_sz) != 0 || !pkg_buf || pkg_sz <= 0) {
        return -1;
    }

    fd = fs_open(path, O_WRONLY | O_TRUNC | O_META);
    if (fd < 0) {
        free(pkg_buf);
        return -1;
    }
    if ((int)fs_write(fd, pkg_buf, (size_t)pkg_sz) != pkg_sz) {
        fs_close(fd);
        free(pkg_buf);
        return -1;
    }
    fs_close(fd);
    free(pkg_buf);
    return 0;
}

#endif /* _arch_dreamcast */
