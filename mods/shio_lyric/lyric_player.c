/* SPDX-License-Identifier: MIT
 *
 * lyric_player.c — HaloOS Dual-Mode BT/MP3 & Wi-Fi HD Music Lyric Card
 * Target: DJI Goggles 2 (HaloOS 0.9.203+, aarch64-linux-android28, panel=640,140)
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "halo_mod.h"
#include "sd_media.h"

#define MOD_VERSION      "1.0.0"
#define HTTP_PORT        8099
#define SD_LRC_LEAD_MS   180u
#define MAX_CLIENTS      6
#define CLIENT_TIMEOUTMS 1500u

#define PANEL_W          640
#define PANEL_H          140
#define CARD_RADIUS      20

#define COVER_X          18
#define COVER_Y          18
#define COVER_SIZE       104
#define COVER_RADIUS     14
#define COVER_BYTES      (COVER_SIZE * COVER_SIZE * 2) /* 21632 */

#define TEXT_W           484
#define TEXT_H           94
#define TEXT_Y           14
#define MASK_BYTES       ((TEXT_W * TEXT_H) / 2)       /* 22748 */

#define CLOCK_BOX_X      548
#define CLOCK_BOX_Y      11
#define CLOCK_BOX_W      78
#define CLOCK_BOX_H      26

#define BAR_Y_RECT       109
#define BAR_H_RECT       24
#define BAR_W_RECT       604

#define RX_CAP           26624u
#define TX_CAP           1024u

#define ACCENT_DJI_GOLD  0xFFFFCC00u
#define ACCENT_HALO_MINT 0xFF7DF5D6u

#define OUTLINE_DARK     0xFF0A1014u
#define PLACEHOLDER_BG   0xFF162127u
#define HEAD_DOT_COLOR   0xFFFFFFFFu

#define MUSIC_STATUS_PATH   "/blackbox/halo/music_status"
#define MUSIC_CMD_TMP_PATH  "/blackbox/halo/music_cmd.lp"
#define MUSIC_CMD_PATH      "/blackbox/halo/music_cmd"
#define BT_STATUS_PATH      "/tmp/halo_bt_status"
#define BT_PHONE_PORT       5622
#define BT_PH_MAGIC         0x50425448u

#define SRC_AUTO            0
#define SRC_BLUETOOTH       1
#define SRC_WIFI            2

#define ACTIVE_IDLE         0
#define ACTIVE_WIFI         1
#define ACTIVE_BT           2

#define FLIGHT_MINIMAL      0
#define FLIGHT_CLOCK        1
#define FLIGHT_HIDE         2

#define BT5622_DISC         0
#define BT5622_CONN         1
#define BT5622_OPEN         2

#define MODS_SCREEN_PATH    "/tmp/halo_mods.screen"
#define TAP_MAX_SLOTS       16
#define TAP_HOLD_MAX_MS     260u
#define TAP_GAP_MAX_MS      320u
#define TAP_QUIET_MS        340u
#define TAP_COOLDOWN_MS     500u
#define IDLE_HIDE_MS     900000u /* no link + no touch/action for 15 min: hide panel, so it stays off DJI screensaver */

/* ---- "HCF1" Offline 4-bit Font Binary Format ---- */
typedef struct {
    char     magic[4];
    uint16_t version;
    uint16_t flags;
    uint32_t glyph_count;
    uint8_t  small_px;
    uint8_t  large_px;
    uint8_t  small_ascent;
    uint8_t  large_ascent;
    uint32_t index_off;
    uint32_t bitmap_off;
    uint32_t total_size;
    uint32_t reserved;
} hcf_header_t;

typedef struct {
    uint32_t data_off;
    uint8_t  w;
    uint8_t  h;
    int8_t   xoff;
    int8_t   yoff;
    uint8_t  xadv;
    uint8_t  pad[3];
} hcf_glyph_t;

typedef struct {
    uint32_t    codepoint;
    hcf_glyph_t small;
    hcf_glyph_t large;
} hcf_entry_t;

typedef char hcf_hdr_sz_chk[(sizeof(hcf_header_t) == 32) ? 1 : -1];
typedef char hcf_glyph_sz_chk[(sizeof(hcf_glyph_t) == 12) ? 1 : -1];
typedef char hcf_entry_sz_chk[(sizeof(hcf_entry_t) == 28) ? 1 : -1];

/* ---- Mobile-First Chinese Web Player & Console (GET /) ----
 * Served from page.html, loaded read-only at startup from the directory of
 * this executable into the static buffer web_html[] by load_web_html().
 * No heap allocation: the page is plain static HTML/CSS/JS text. */

/* ---- Static Buffers & Global State (< 1 MB total, zero heap alloc) ---- */
typedef struct {
    int fd;
    int state; /* 0=free, 1=read, 2=write */
    uint8_t rx[RX_CAP];
    size_t rx_len;
    size_t hdr_end;
    size_t content_len;
    char tx[TX_CAP];
    size_t tx_len;
    size_t tx_sent;
    const char *ext_tx;
    size_t ext_len;
    size_t ext_sent;
    uint64_t last_ms;
} client_t;

static uint8_t card_mask[PANEL_W * PANEL_H];
static uint8_t cover_mask[COVER_SIZE * COVER_SIZE];
static uint32_t card_bg[PANEL_W * PANEL_H];
static uint32_t cover_argb[COVER_SIZE * COVER_SIZE];
static uint8_t cover_rgb565[COVER_BYTES];
static uint8_t wifi_cover_rgb565[COVER_BYTES];
static uint8_t wifi_text_mask[MASK_BYTES];
static uint8_t bt_text_mask[MASK_BYTES];
static char web_html[65536];
static size_t web_html_len;
static client_t clients[MAX_CLIENTS];

static struct {
    int style_float;
    int style_frost;
    int theme_mint;
    int cover_on;
    int auto_hide;
    int flight_mode;
    int flight_minimal;
    int flight_clock_only;
    int anim_on;
    int clock_on;
    int hidden;
    int idle_hidden;
    uint64_t last_activity_ms;
    int source_pref;
    int active_mode;

    uint32_t bg_col;
    uint32_t fg_col;
    uint32_t gui_accent_col;
    uint32_t accent_col;
    uint32_t ambient_col;
    uint32_t muted_col;

    int has_track;
    int playing;
    uint32_t pos_ms;
    uint32_t dur_ms;
    uint64_t last_pos_mono_ms;
    int has_cover;
    int loaded_cover_src;          /* what cover_rgb565 currently holds: 0=none, 1=wifi, 2=sd */
    char loaded_cover_key[256];    /* g_sd.last_key of the SD cover in cover_rgb565 */
    int use_mask;
    int mask_has_ink;

    char title[256];
    char lyric[256];
    char next_lyric[256];

    struct {
        int has_track;
        int playing;
        uint32_t pos_ms;
        uint32_t dur_ms;
        uint64_t last_pos_mono_ms;
        uint64_t last_push_ms;
        uint32_t last_synced_pos_ms; /* last wifi.pos_ms adopted into the local playback clock */
        int pos_synced;              /* 0 until the first adoption */
        int pos_dirty;               /* set only when a POST /api/state carried a pos_ms value */
        uint32_t active_cover_id;
        int has_cover;
        uint32_t ambient_col;
        int use_mask;
        int mask_has_ink;
        char title[128];
        char lyric[128];
        char next_lyric[128];
    } wifi;

    struct {
        int has_track;
        int playing;
        int has_cover;
        uint32_t ambient_col;
        uint32_t pos_ms;
        uint32_t dur_ms;
        uint64_t last_pos_mono_ms;
        char source[16];
        char title[256];
        char lyric[256];
        char next_lyric[256];
        int mask_valid;
        int mask_has_ink;
        int mask_cover_on;
        int mask_clock_on;
        char mask_title[256];
        char mask_lyric[256];
        char mask_next[256];

        int ms_active;
        int ms_state;
        int ms_pos_s;
        int ms_dur_s;
        int ms_index;
        int ms_count;
        int ms_shuffle;
        char ms_source[16];
        char ms_raw_title[256];

        int bt_up;
        int bt_stream;
        int bt_play;
        int bt_phone_conn;
        char bt_dev_name[128];

        int p5622_fd;
        int p5622_state;
        uint64_t p5622_last_try_ms;
        uint8_t p5622_rx[2048];
        size_t p5622_rx_len;
        uint32_t p5622_skip_rem;
        int p5622_link;
        int p5622_stream;
        int p5622_play;
        int32_t p5622_pos_ms;
        int32_t p5622_dur_ms;
        char p5622_name[128];
        char p5622_title[256];
        char p5622_artist[128];
        uint32_t last_synced_pos_ms;
        int last_synced_index;
        char last_synced_raw[256];
    } bt;

    struct {
        int fd;
        uint64_t last_scan_ms;
        int cur_slot;
        int32_t id[TAP_MAX_SLOTS];
        int32_t x[TAP_MAX_SLOTS];
        int32_t y[TAP_MAX_SLOTS];
        int32_t xspan;
        int32_t yspan;
        int active_n;
        int gesture_valid;
        int gesture_slot;
        int32_t down_x;
        int32_t down_y;
        int32_t last_x;
        int32_t last_y;
        uint64_t down_ms;
        int swipe_active;
        int swipe_from_desktop;
        int swipe_consumed;
        int drawer_state; /* 0 = desktop, -1 = bottom bar open, +1 = top bar open */
        uint64_t bottom_until_ms;
        int two_finger_back;
        uint64_t two_finger_ms;
        int tap_count;
        uint64_t last_up_ms;
        int pending_dbltap;
        uint64_t pending_fire_ms;
        uint64_t cooldown_until_ms;
        uint64_t swipe_hide_until_ms;
    } tap;

    const uint8_t *hcf_base;
    size_t hcf_map_size;
    const hcf_entry_t *hcf_entries;
    const uint8_t *hcf_bitmaps;
    uint32_t hcf_glyph_count;
    uint32_t hcf_bitmap_avail;
    int hcf_ok;

    uint8_t eq_phase;
    uint64_t next_eq_ms;

    int has_phone_time;
    int64_t phone_epoch_s;
    int phone_tz_min;
    uint64_t phone_sync_mono_ms;
    int64_t drawn_clock_min;
    int drawn_clock_on;

    char ip_str[20];
    uint32_t cmd_seq;
    char last_cmd[16];

    int dirty_full;
    int dirty_cover;
    int dirty_text;
    int dirty_bar;
    int dirty_clock;
} g;

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
}

static uint32_t blend_rgb(uint32_t fg, uint32_t bg, uint8_t a17) {
    const uint32_t inv = 255u - (uint32_t)a17;
    const uint32_t fr = (fg >> 16) & 0xFFu, fgr = (fg >> 8) & 0xFFu, fb = fg & 0xFFu;
    const uint32_t br = (bg >> 16) & 0xFFu, bgr = (bg >> 8) & 0xFFu, bb = bg & 0xFFu;
    const uint32_t r = (fr * a17 + br * inv + 128u) >> 8;
    const uint32_t gr = (fgr * a17 + bgr * inv + 128u) >> 8;
    const uint32_t b = (fb * a17 + bb * inv + 128u) >> 8;
    return 0xFF000000u | (r << 16) | (gr << 8) | b;
}

static void hcf_unload(void) {
    if (g.hcf_base && g.hcf_map_size > 0u) {
        munmap((void *)g.hcf_base, g.hcf_map_size);
    }
    g.hcf_base = NULL;
    g.hcf_map_size = 0u;
    g.hcf_entries = NULL;
    g.hcf_bitmaps = NULL;
    g.hcf_glyph_count = 0u;
    g.hcf_bitmap_avail = 0u;
    g.hcf_ok = 0;
}

static int hcf_load(void) {
    char exe[448], path[512];
    ssize_t elen = readlink("/proc/self/exe", exe, sizeof(exe) - 1u);
    if (elen > 0) {
        exe[elen] = '\0';
        char *slash = strrchr(exe, '/');
        if (slash) {
            *slash = '\0';
            snprintf(path, sizeof(path), "%s/font_cjk.bin", exe);
        } else {
            snprintf(path, sizeof(path), "font_cjk.bin");
        }
    } else {
        snprintf(path, sizeof(path), "font_cjk.bin");
    }

    const int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(hcf_header_t)) {
        close(fd);
        return 0;
    }
    const size_t fsize = (size_t)st.st_size;
    void *m = mmap(NULL, fsize, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return 0;

    const hcf_header_t *hdr = (const hcf_header_t *)m;
    if (memcmp(hdr->magic, "HCF1", 4) != 0 ||
        hdr->version != 1u ||
        hdr->glyph_count == 0u ||
        hdr->index_off < 32u ||
        (hdr->index_off & 3u) != 0u ||
        (uint64_t)hdr->total_size != (uint64_t)st.st_size ||
        (uint64_t)hdr->index_off + (uint64_t)hdr->glyph_count * 28ULL > (uint64_t)hdr->bitmap_off ||
        (uint64_t)hdr->bitmap_off > (uint64_t)hdr->total_size) {
        munmap(m, fsize);
        return 0;
    }

    g.hcf_base = (const uint8_t *)m;
    g.hcf_map_size = fsize;
    g.hcf_entries = (const hcf_entry_t *)(g.hcf_base + hdr->index_off);
    g.hcf_bitmaps = g.hcf_base + hdr->bitmap_off;
    g.hcf_glyph_count = hdr->glyph_count;
    g.hcf_bitmap_avail = hdr->total_size - hdr->bitmap_off;
    g.hcf_ok = 1;
    return 1;
}


/* ---- Static web page loader (page.html next to the executable, zero heap) ---- */
static void web_html_fallback(void) {
    /* 2-line minimal error page shown only when page.html is missing/unreadable/oversized. */
    static const char msg[] =
        "<!doctype html><meta charset=\"utf-8\"><title>Shio-Lyric</title>\n"
        "<p>page.html missing or unreadable; please reinstall the Shio-Lyric mod.</p>\n";
    size_t n = sizeof(msg) - 1u;
    if (n >= sizeof(web_html)) n = sizeof(web_html) - 1u;
    memcpy(web_html, msg, n);
    web_html[n] = '\0';
    web_html_len = n;
}

static void load_web_html(void) {
    char exe[448], path[512];
    const ssize_t elen = readlink("/proc/self/exe", exe, sizeof(exe) - 1u);
    if (elen <= 0 || (size_t)elen >= sizeof(exe) - 1u) {
        web_html_fallback();
        return;
    }
    exe[elen] = '\0';
    char *slash = strrchr(exe, '/');
    if (!slash) {
        web_html_fallback();
        return;
    }
    *slash = '\0';
    const int wn = snprintf(path, sizeof(path), "%s/page.html", exe);
    if (wn <= 0 || (size_t)wn >= sizeof(path)) {
        web_html_fallback();
        return;
    }
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        web_html_fallback();
        return;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        (uint64_t)st.st_size > (uint64_t)(sizeof(web_html) - 1u)) {
        close(fd);
        web_html_fallback();
        return;
    }
    size_t len = 0u;
    int failed = 0;
    for (;;) {
        if (len >= sizeof(web_html) - 1u) {
            /* Buffer is full: peek one more byte to distinguish EOF from a file that grew
             * past the limit. Never serve a truncated page: fall back instead. */
            char extra = '\0';
            ssize_t er;
            do {
                er = read(fd, &extra, 1u);
            } while (er < 0 && errno == EINTR);
            if (er != 0) failed = 1;
            break;
        }
        const ssize_t r = read(fd, web_html + len, sizeof(web_html) - 1u - len);
        if (r < 0) {
            if (errno == EINTR) continue;
            failed = 1;
            break;
        }
        if (r == 0) break; /* EOF */
        len += (size_t)r;
    }
    close(fd);
    if (failed || len == 0u) {
        web_html_fallback();
        return;
    }
    web_html[len] = '\0';
    web_html_len = len;
}

static uint32_t utf8_next(const char **sp) {
    const uint8_t *p = (const uint8_t *)(*sp);
    const uint8_t b0 = p[0];
    if (b0 == 0u) return 0u;
    if (b0 < 0x80u) {
        *sp += 1;
        return (uint32_t)b0;
    }
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        const uint8_t b1 = p[1];
        if ((b1 & 0xC0u) == 0x80u) {
            *sp += 2;
            return ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)(b1 & 0x3Fu);
        }
    } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
        /* Confirm the continuation bytes before reading them: a truncated sequence at
         * the end of the string must not read past the terminating '\0'. */
        if (p[1] != 0u && p[2] != 0u) {
            const uint8_t b1 = p[1], b2 = p[2];
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
                if (!((b0 == 0xE0u && b1 < 0xA0u) || (b0 == 0xEDu && b1 >= 0xA0u))) {
                    *sp += 3;
                    return ((uint32_t)(b0 & 0x0Fu) << 12) | ((uint32_t)(b1 & 0x3Fu) << 6) | (uint32_t)(b2 & 0x3Fu);
                }
            }
        }
    } else if (b0 >= 0xF0u && b0 <= 0xF4u) {
        if (p[1] != 0u && p[2] != 0u && p[3] != 0u) {
            const uint8_t b1 = p[1], b2 = p[2], b3 = p[3];
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
                if (!((b0 == 0xF0u && b1 < 0x90u) || (b0 == 0xF4u && b1 >= 0x90u))) {
                    *sp += 4;
                    return ((uint32_t)(b0 & 0x07u) << 18) | ((uint32_t)(b1 & 0x3Fu) << 12) |
                           ((uint32_t)(b2 & 0x3Fu) << 6) | (uint32_t)(b3 & 0x3Fu);
                }
            }
        }
    }
    *sp += 1;
    return 0x003Fu;
}

static const hcf_entry_t *hcf_bsearch(uint32_t cp) {
    if (!g.hcf_ok || g.hcf_glyph_count == 0u) return NULL;
    uint32_t lo = 0u, hi = g.hcf_glyph_count;
    while (lo < hi) {
        const uint32_t mid = lo + ((hi - lo) >> 1);
        const uint32_t mc = g.hcf_entries[mid].codepoint;
        if (mc == cp) return &g.hcf_entries[mid];
        if (mc < cp) lo = mid + 1u;
        else hi = mid;
    }
    return NULL;
}

static const hcf_glyph_t *hcf_find_glyph(uint32_t cp, int is_large) {
    const hcf_entry_t *e = hcf_bsearch(cp);
    if (!e && cp >= 0xFF01u && cp <= 0xFF5Eu) e = hcf_bsearch(cp - 0xFEE0u);
    if (!e && cp == 0x3000u) e = hcf_bsearch(0x0020u);
    if (!e && cp != 0x003Fu) e = hcf_bsearch(0x003Fu);
    if (!e) return NULL;
    return is_large ? &e->large : &e->small;
}

static int hcf_measure_str(const char *s, int is_large) {
    int w = 0;
    const char *p = s;
    while (*p) {
        const uint32_t cp = utf8_next(&p);
        const hcf_glyph_t *gl = hcf_find_glyph(cp, is_large);
        if (gl) w += (int)gl->xadv;
    }
    return w;
}

static void hcf_put_glyph(uint8_t *mask, const hcf_glyph_t *gl, int pen_x, int baseline, int y_min, int y_max) {
    if (!gl || gl->w == 0u || gl->h == 0u) return;
    const uint32_t stride = ((uint32_t)gl->w + 1u) >> 1;
    if ((uint64_t)gl->data_off + (uint64_t)stride * (uint64_t)gl->h > (uint64_t)g.hcf_bitmap_avail) return;
    const uint8_t *src = g.hcf_bitmaps + gl->data_off;
    for (int row = 0; row < (int)gl->h; row++) {
        const int ty = baseline + (int)gl->yoff + row;
        if (ty < y_min || ty >= y_max) continue;
        const int dst_row = ty * (TEXT_W / 2);
        const uint8_t *srow = src + (uint32_t)row * stride;
        for (int col = 0; col < (int)gl->w; col++) {
            const int tx = pen_x + (int)gl->xoff + col;
            if (tx < 0 || tx >= TEXT_W) continue;
            const uint8_t sb = srow[col >> 1];
            const uint8_t nib = (col & 1) ? (sb & 0x0Fu) : (uint8_t)(sb >> 4);
            if (nib == 0u) continue;
            const int idx = dst_row + (tx >> 1);
            if (tx & 1) {
                const uint8_t old = mask[idx] & 0x0Fu;
                if (nib > old) mask[idx] = (uint8_t)((mask[idx] & 0xF0u) | nib);
            } else {
                const uint8_t old = (uint8_t)(mask[idx] >> 4);
                if (nib > old) mask[idx] = (uint8_t)((mask[idx] & 0x0Fu) | (nib << 4));
            }
        }
    }
}

static int hcf_draw_row(uint8_t *mask, const char *s, int is_large, int y_min, int y_max, int baseline, int max_w) {
    if (!s || !*s || !g.hcf_ok) return 0;
    const int full_w = hcf_measure_str(s, is_large);
    int pen_x = 4;
    if (full_w <= max_w) {
        const char *p = s;
        while (*p) {
            const uint32_t cp = utf8_next(&p);
            const hcf_glyph_t *gl = hcf_find_glyph(cp, is_large);
            if (gl) {
                hcf_put_glyph(mask, gl, pen_x, baseline, y_min, y_max);
                pen_x += (int)gl->xadv;
            }
        }
        return full_w > 0;
    }

    const hcf_glyph_t *dot = hcf_find_glyph('.', is_large);
    const int ell_w = dot ? (int)dot->xadv * 3 : 12;
    const int lim_w = (max_w > ell_w) ? (max_w - ell_w) : 0;
    const char *p = s;
    while (*p) {
        const char *prev = p;
        const uint32_t cp = utf8_next(&p);
        const hcf_glyph_t *gl = hcf_find_glyph(cp, is_large);
        if (!gl) continue;
        if ((pen_x - 4) + (int)gl->xadv > lim_w) {
            p = prev;
            break;
        }
        hcf_put_glyph(mask, gl, pen_x, baseline, y_min, y_max);
        pen_x += (int)gl->xadv;
    }
    if (dot) {
        for (int i = 0; i < 3; i++) {
            hcf_put_glyph(mask, dot, pen_x, baseline, y_min, y_max);
            pen_x += (int)dot->xadv;
        }
    }
    return 1;
}

static void rasterize_bt_mask(void) {
    memset(bt_text_mask, 0, sizeof(bt_text_mask));
    int ink = 0;
    if (g.hcf_ok) {
        const int w1 = g.clock_on ? (g.bt.has_cover ? 404 : 464) : 476;
        ink |= hcf_draw_row(bt_text_mask, g.bt.title, 0, 0, 28, 20, w1);
        ink |= hcf_draw_row(bt_text_mask, g.bt.lyric, 1, 28, 64, 53, 476);
        ink |= hcf_draw_row(bt_text_mask, g.bt.next_lyric, 0, 64, 94, 84, 476);
    }
    g.bt.mask_has_ink = ink;
    g.bt.mask_valid = 1;
    g.bt.mask_cover_on = g.bt.has_cover;
    g.bt.mask_clock_on = g.clock_on;
    snprintf(g.bt.mask_title, sizeof(g.bt.mask_title), "%s", g.bt.title);
    snprintf(g.bt.mask_lyric, sizeof(g.bt.mask_lyric), "%s", g.bt.lyric);
    snprintf(g.bt.mask_next, sizeof(g.bt.mask_next), "%s", g.bt.next_lyric);
}

static void build_round_mask(uint8_t *dst, int w, int h, int r) {
    const int r2_4 = 4 * r * r;
    for (int y = 0; y < h; y++) {
        int dy = 0;
        if (y < r) dy = r - 1 - y;
        else if (y >= h - r) dy = y - (h - r);
        const int dy2 = (2 * dy + 1) * (2 * dy + 1);
        for (int x = 0; x < w; x++) {
            int dx = 0;
            if (x < r) dx = r - 1 - x;
            else if (x >= w - r) dx = x - (w - r);
            const int dx2 = (2 * dx + 1) * (2 * dx + 1);
            dst[y * w + x] = (dx2 + dy2 <= r2_4) ? 255u : 0u;
        }
    }
}

static uint32_t compute_cover_ambient(const uint8_t *rgb565) {
    uint64_t sr = 0, sg = 0, sb = 0, sw = 0;
    for (int y = 4; y < COVER_SIZE - 4; y += 2) {
        for (int x = 4; x < COVER_SIZE - 4; x += 2) {
            const size_t idx = (size_t)(y * COVER_SIZE + x) * 2u;
            const uint32_t v = (uint32_t)rgb565[idx] | ((uint32_t)rgb565[idx + 1u] << 8);
            uint32_t r = (v >> 11) & 0x1Fu; r = (r << 3) | (r >> 2);
            uint32_t gr = (v >> 5) & 0x3Fu; gr = (gr << 2) | (gr >> 4);
            uint32_t b = v & 0x1Fu; b = (b << 3) | (b >> 2);
            uint32_t maxc = r > gr ? r : gr;
            if (b > maxc) maxc = b;
            uint32_t minc = r < gr ? r : gr;
            if (b < minc) minc = b;
            const uint32_t sat = maxc - minc;
            if (maxc < 28u || (r + gr + b) < 60u || minc > 235u || sat < 24u) continue;
            const uint64_t w = (uint64_t)(sat + (maxc >> 3));
            sr += (uint64_t)r * w;
            sg += (uint64_t)gr * w;
            sb += (uint64_t)b * w;
            sw += w;
        }
    }
    if (sw == 0u) return g.gui_accent_col;
    uint32_t ar = (uint32_t)(sr / sw);
    uint32_t ag = (uint32_t)(sg / sw);
    uint32_t ab = (uint32_t)(sb / sw);
    uint32_t mx = ar > ag ? ar : ag;
    if (ab > mx) mx = ab;
    if (mx > 0u && mx < 168u) {
        ar = (ar * 168u) / mx;
        ag = (ag * 168u) / mx;
        ab = (ab * 168u) / mx;
    } else if (mx > 235u) {
        ar = (ar * 235u) / mx;
        ag = (ag * 235u) / mx;
        ab = (ab * 235u) / mx;
    }
    if (ar + ag + ab < 240u) {
        const uint32_t add = (240u - (ar + ag + ab)) / 3u;
        ar += add; ag += add; ab += add;
    }
    if (ar > 255u) ar = 255u;
    if (ag > 255u) ag = 255u;
    if (ab > 255u) ab = 255u;
    return 0xFF000000u | (ar << 16) | (ag << 8) | ab;
}

static void extract_cover_ambient(void) {
    if (!g.wifi.has_cover || g.wifi.active_cover_id == 0u) {
        g.wifi.ambient_col = g.gui_accent_col;
        return;
    }
    g.wifi.ambient_col = compute_cover_ambient(wifi_cover_rgb565);
}

static void decode_cover_argb(void) {
    for (int i = 0; i < COVER_SIZE * COVER_SIZE; i++) {
        const uint32_t v = (uint32_t)cover_rgb565[i * 2] | ((uint32_t)cover_rgb565[i * 2 + 1] << 8);
        uint32_t r = (v >> 11) & 0x1Fu; r = (r << 3) | (r >> 2);
        uint32_t gr = (v >> 5) & 0x3Fu; gr = (gr << 2) | (gr >> 4);
        uint32_t b = v & 0x1Fu; b = (b << 3) | (b >> 2);
        cover_argb[i] = 0xFF000000u | (r << 16) | (gr << 8) | b;
    }
}

static void rebuild_card_bg(void) {
    const int custom_bg = (g.bg_col != 0xFF0D1418u);
    const uint32_t preset_acc = g.theme_mint ? ACCENT_HALO_MINT : ACCENT_DJI_GOLD;
    const int use_wifi_cov = (g.active_mode == ACTIVE_WIFI && g.wifi.has_cover && g.wifi.active_cover_id != 0u);
    const int use_sd_cov   = (g.active_mode == ACTIVE_BT && g.bt.has_cover);
    g.ambient_col = use_wifi_cov ? g.wifi.ambient_col : (use_sd_cov ? g.bt.ambient_col : preset_acc);
    g.accent_col  = preset_acc;

    if (!g.style_frost) {
        const int r0 = custom_bg ? (int)((g.bg_col >> 16) & 0xFFu) : 0x0B;
        const int g0 = custom_bg ? (int)((g.bg_col >> 8) & 0xFFu) : 0x10;
        const int b0 = custom_bg ? (int)(g.bg_col & 0xFFu) : 0x16;
        const int r1 = custom_bg ? (r0 + 7 > 255 ? 255 : r0 + 7) : 0x12;
        const int g1 = custom_bg ? (g0 + 9 > 255 ? 255 : g0 + 9) : 0x19;
        const int b1 = custom_bg ? (b0 + 13 > 255 ? 255 : b0 + 13) : 0x23;
        const int glow_cx = g.has_cover ? (COVER_X + COVER_SIZE / 2) : 110;
        const int glow_cy = COVER_Y + COVER_SIZE / 2;
        const int glow_r2 = 32400; /* 180^2 */
        const uint32_t glow_k = g.has_cover ? 46u : 22u;
        for (int y = 0; y < PANEL_H; y++) {
            const uint32_t t = (uint32_t)((y * 472) >> 8);
            const uint32_t rr = (uint32_t)(r0 + (((r1 - r0) * (int)t) >> 8));
            const uint32_t gg = (uint32_t)(g0 + (((g1 - g0) * (int)t) >> 8));
            const uint32_t bb = (uint32_t)(b0 + (((b1 - b0) * (int)t) >> 8));
            const uint32_t row_base = 0xFF000000u | (rr << 16) | (gg << 8) | bb;
            const int dy = y - glow_cy;
            const int dy2 = dy * dy * 2;
            for (int x = 0; x < PANEL_W; x++) {
                const int idx = y * PANEL_W + x;
                if (!card_mask[idx]) { card_bg[idx] = 0u; continue; }
                uint32_t c = row_base;
                const int dx = x - glow_cx;
                const int d2 = dx * dx + dy2;
                if (d2 < glow_r2) {
                    const uint32_t u = (uint32_t)((glow_r2 - d2) >> 7);
                    const uint32_t w = (u * u * glow_k) >> 16;
                    if (w > 0u) c = blend_rgb(g.ambient_col, c, (uint8_t)(w > 255u ? 255u : w));
                }
                if (x == 0 || x == PANEL_W - 1 || y == 0 || y == PANEL_H - 1 ||
                    !card_mask[idx - 1] || !card_mask[idx + 1] ||
                    !card_mask[idx - PANEL_W] || !card_mask[idx + PANEL_W]) {
                    const uint8_t rim_a = (y < 36) ? 48u : 26u;
                    c = blend_rgb(0xFFFFFFFFu, c, rim_a);
                }
                card_bg[idx] = c;
            }
        }
        return;
    }

    /* Extra preset: Apple / VisionOS-inspired thick frosted glass (~78% milky slate glass, ~22% micro-translucency) */
    const int r0 = custom_bg ? (int)((g.bg_col >> 16) & 0xFFu) + 22 : 0x24;
    const int g0 = custom_bg ? (int)((g.bg_col >> 8) & 0xFFu) + 25 : 0x2D;
    const int b0 = custom_bg ? (int)(g.bg_col & 0xFFu) + 32 : 0x39;
    const int r1 = custom_bg ? (int)((g.bg_col >> 16) & 0xFFu) + 8  : 0x15;
    const int g1 = custom_bg ? (int)((g.bg_col >> 8) & 0xFFu) + 10 : 0x1B;
    const int b1 = custom_bg ? (int)(g.bg_col & 0xFFu) + 14 : 0x24;

    const int glow_cx = g.has_cover ? (COVER_X + COVER_SIZE / 2) : 148;
    const int glow_cy = COVER_Y + COVER_SIZE / 2;
    const int glow_r2 = 57600; /* 240^2 wide soft frost scatter */
    const uint32_t glow_k = g.has_cover ? 46u : 28u;

    static const uint8_t bayer4[4][4] = {
        {  0,  8,  2, 10 },
        { 12,  4, 14,  6 },
        {  3, 11,  1,  9 },
        { 15,  7, 13,  5 }
    };

    for (int y = 0; y < PANEL_H; y++) {
        const uint32_t t = (uint32_t)((y * 472) >> 8);
        const int br = r0 + (((r1 - r0) * (int)t) >> 8);
        const int bg = g0 + (((g1 - g0) * (int)t) >> 8);
        const int bb = b0 + (((b1 - b0) * (int)t) >> 8);
        const int dy = y - glow_cy;
        const int dy2 = dy * dy * 2;
        /* Soft top specular reflection band across top ~44px */
        const uint32_t top_sheen = (y < 44) ? (uint32_t)(((44 - y) * (44 - y)) >> 6) : 0u;

        for (int x = 0; x < PANEL_W; x++) {
            const int idx = y * PANEL_W + x;
            if (!card_mask[idx]) {
                card_bg[idx] = 0u;
                continue;
            }
            /* Silky satin micro-frost grain (-2..+2) */
            uint32_t h = ((uint32_t)x * 374761393u) ^ ((uint32_t)y * 668265263u);
            h = (h ^ (h >> 13)) * 1274126177u;
            const int grain = (int)((h >> 24) & 3u) - 2;
            int rr = br + grain, gg = bg + grain, bbv = bb + grain;
            if (rr < 0) rr = 0; else if (rr > 255) rr = 255;
            if (gg < 0) gg = 0; else if (gg > 255) gg = 255;
            if (bbv < 0) bbv = 0; else if (bbv > 255) bbv = 255;
            uint32_t c = 0xFF000000u | ((uint32_t)rr << 16) | ((uint32_t)gg << 8) | (uint32_t)bbv;

            /* Curved upper glass sheen + subtle diagonal specular frost */
            int diag = (x + y * 4) - 240;
            if (diag < 0) diag = -diag;
            uint32_t sheen = top_sheen;
            if (diag < 180) sheen += (uint32_t)((180 - diag) >> 4);
            if (sheen > 44u) sheen = 44u;
            if (sheen > 0u) c = blend_rgb(0xFFF2F8FFu, c, (uint8_t)sheen);

            /* Diffused theme / cover glow scattered inside frosted glass */
            const int dx = x - glow_cx;
            const int d2 = dx * dx + dy2;
            if (d2 < glow_r2) {
                const uint32_t u = (uint32_t)((glow_r2 - d2) >> 8);
                const uint32_t w = (u * u * glow_k) >> 15;
                if (w > 0u) c = blend_rgb(g.ambient_col, c, (uint8_t)(w > 255u ? 255u : w));
            }

            /* Apple-style multi-layer glass rim: outer dark hairline + bright chamfered specular inner rim */
            const int edge0 = (x == 0 || x == PANEL_W - 1 || y == 0 || y == PANEL_H - 1 ||
                !card_mask[idx - 1] || !card_mask[idx + 1] ||
                !card_mask[idx - PANEL_W] || !card_mask[idx + PANEL_W]);
            const int edge1 = (!edge0 && (x == 1 || x == PANEL_W - 2 || y == 1 || y == PANEL_H - 2 ||
                !card_mask[idx - 2] || !card_mask[idx + 2] ||
                !card_mask[idx - 2 * PANEL_W] || !card_mask[idx + 2 * PANEL_W]));
            const int edge2 = (!edge0 && !edge1 && (x == 2 || x == PANEL_W - 3 || y == 2 || y == PANEL_H - 3 ||
                !card_mask[idx - 3] || !card_mask[idx + 3] ||
                !card_mask[idx - 3 * PANEL_W] || !card_mask[idx + 3 * PANEL_W]));

            if (edge0) {
                /* Subtle dark outer edge for crisp separation over bright sky, slightly lit on top */
                const uint32_t oc = (y < 20) ? blend_rgb(0xFFD8E6F8u, 0xFF0A0E14u, 72u) : 0xFF0C1016u;
                card_bg[idx] = oc;
            } else if (edge1) {
                /* Signature luminous specular chamfer: brightest top-left, smooth side falloff, tinted bottom bounce */
                if (y < 24) {
                    const uint8_t a = (x < PANEL_W / 2) ? 185u : 145u;
                    card_bg[idx] = blend_rgb(0xFFF6FAFFu, c, a);
                } else if (y > PANEL_H - 24) {
                    card_bg[idx] = blend_rgb(g.ambient_col, blend_rgb(0xFFFFFFFFu, c, 46u), 42u);
                } else {
                    const uint8_t a = (uint8_t)(100u - ((uint32_t)(y - 24) * 56u) / (uint32_t)(PANEL_H - 48));
                    card_bg[idx] = blend_rgb(0xFFEAF3FFu, c, a);
                }
            } else if (edge2) {
                /* Soft inner frost glow immediately inside specular rim */
                if (y < 28) card_bg[idx] = blend_rgb(0xFFFFFFFFu, c, 54u);
                else if (y > PANEL_H - 22) card_bg[idx] = blend_rgb(g.ambient_col, c, 24u);
                else card_bg[idx] = blend_rgb(0xFFFFFFFFu, c, 22u);
            } else {
                /* Thick frosted body: ~78% milky slate glass, ~22% subtle micro-translucency (Bayer 4x4 thr=11..12) */
                const uint8_t thr = (y < 28) ? 12u : 11u;
                card_bg[idx] = (bayer4[y & 3][x & 3] > thr) ? 0u : c;
            }
        }
    }
}

static void get_clock_hm(uint64_t now_ms, int *out_h, int *out_m, int64_t *out_abs_min) {
    if (g.has_phone_time) {
        const int64_t elap_s = (now_ms >= g.phone_sync_mono_ms)
            ? (int64_t)((now_ms - g.phone_sync_mono_ms) / 1000u) : 0;
        const int64_t local_s = g.phone_epoch_s + elap_s + (int64_t)g.phone_tz_min * 60;
        const int64_t day_s = ((local_s % 86400) + 86400) % 86400;
        *out_h = (int)(day_s / 3600);
        *out_m = (int)((day_s % 3600) / 60);
        *out_abs_min = local_s / 60;
    } else {
        const time_t t = time(NULL);
        struct tm tm_now;
        localtime_r(&t, &tm_now);
        *out_h = tm_now.tm_hour;
        *out_m = tm_now.tm_min;
        *out_abs_min = (int64_t)tm_now.tm_year * 525600 + (int64_t)tm_now.tm_yday * 1440 +
                       (int64_t)tm_now.tm_hour * 60 + (int64_t)tm_now.tm_min;
    }
}

static int panel_content_x(void) {
    return g.has_cover ? (COVER_X + COVER_SIZE + 16) : 24;
}

static void restore_rect_bg(hm_panel *p, int x, int y, int w, int h, int skip_clock) {
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > PANEL_W ? PANEL_W : x + w;
    int y1 = y + h > PANEL_H ? PANEL_H : y + h;
    for (int py = y0; py < y1; py++) {
        for (int px = x0; px < x1; px++) {
            if (skip_clock && px >= CLOCK_BOX_X && px < CLOCK_BOX_X + CLOCK_BOX_W &&
                py >= CLOCK_BOX_Y && py < CLOCK_BOX_Y + CLOCK_BOX_H) continue;
            const int idx = py * PANEL_W + px;
            p->px[idx] = g.style_float ? 0u : card_bg[idx];
        }
    }
}

static void draw_cover(hm_panel *p) {
    if (!g.has_cover) return;
    if (g.style_float) {
        for (int py = COVER_Y - 2; py < COVER_Y + COVER_SIZE + 2; py++) {
            for (int px = COVER_X - 2; px < COVER_X + COVER_SIZE + 2; px++) {
                const int lx = px - COVER_X;
                const int ly = py - COVER_Y;
                if (lx >= 0 && lx < COVER_SIZE && ly >= 0 && ly < COVER_SIZE && cover_mask[ly * COVER_SIZE + lx])
                    continue;
                int hit = 0;
                for (int dy = -2; dy <= 2 && !hit; dy++) {
                    const int sy = ly + dy;
                    if (sy < 0 || sy >= COVER_SIZE) continue;
                    for (int dx = -2; dx <= 2; dx++) {
                        if (dx * dx + dy * dy > 5) continue;
                        const int sx = lx + dx;
                        if (sx >= 0 && sx < COVER_SIZE && cover_mask[sy * COVER_SIZE + sx]) {
                            hit = 1;
                            break;
                        }
                    }
                }
                if (hit) p->px[py * PANEL_W + px] = OUTLINE_DARK;
            }
        }
    }
    for (int ly = 0; ly < COVER_SIZE; ly++) {
        const int py = COVER_Y + ly;
        for (int lx = 0; lx < COVER_SIZE; lx++) {
            if (!cover_mask[ly * COVER_SIZE + lx]) continue;
            p->px[py * PANEL_W + (COVER_X + lx)] = cover_argb[ly * COVER_SIZE + lx];
        }
    }
    /* 20x20 rounded badge (r=5) at (100, 100) clipped to cover_mask */
    const int bx0 = 100, by0 = 100, bsz = 20, br = 5;
    const int br2_4 = 4 * br * br;
    const uint32_t badge_bg = g.style_float ? OUTLINE_DARK : 0xFF0E151Cu;
    for (int by = 0; by < bsz; by++) {
        int dy = 0;
        if (by < br) dy = br - 1 - by;
        else if (by >= bsz - br) dy = by - (bsz - br);
        const int dy2 = (2 * dy + 1) * (2 * dy + 1);
        const int ly = (by0 + by) - COVER_Y;
        for (int bx = 0; bx < bsz; bx++) {
            int dx = 0;
            if (bx < br) dx = br - 1 - bx;
            else if (bx >= bsz - br) dx = bx - (bsz - br);
            if ((2 * dx + 1) * (2 * dx + 1) + dy2 > br2_4) continue;
            const int lx = (bx0 + bx) - COVER_X;
            if (lx < 0 || lx >= COVER_SIZE || ly < 0 || ly >= COVER_SIZE || !cover_mask[ly * COVER_SIZE + lx])
                continue;
            uint32_t c = badge_bg;
            if (g.playing) {
                if (by >= 5 && by <= 14 && ((bx >= 6 && bx <= 8) || (bx >= 11 && bx <= 13)))
                    c = g.accent_col;
            } else {
                if (bx >= 7 && bx <= 14 && by >= 5 && by <= 14) {
                    const int d = by < 10 ? (by - 5) : (14 - by);
                    if (bx - 7 <= d + 2 && (bx - 7) * 2 <= 9 - (by < 10 ? (9 - by) : (by - 10)) * 2 + 1)
                        c = g.accent_col;
                }
            }
            p->px[(by0 + by) * PANEL_W + (bx0 + bx)] = c;
        }
    }
}

static void hcf_draw_panel_str(hm_panel *p, int x0, int baseline, int is_large,
                               uint32_t fg, int shadow_mode, const char *s) {
    if (!s || !*s || !g.hcf_ok) return;
    if (shadow_mode > 0) {
        static const int8_t off_drop[1][2] = { { 1, 1 } };
        static const int8_t off_ring[5][2] = { { -1, 0 }, { 1, 0 }, { 0, -1 }, { 0, 1 }, { 1, 1 } };
        const int n_off = (shadow_mode >= 2) ? 5 : 1;
        const int8_t (*offs)[2] = (shadow_mode >= 2) ? off_ring : off_drop;
        int pen_x = x0;
        const char *q = s;
        while (*q) {
            const uint32_t cp = utf8_next(&q);
            const hcf_glyph_t *gl = hcf_find_glyph(cp, is_large);
            if (!gl) continue;
            if (gl->w > 0u && gl->h > 0u) {
                const uint32_t stride = ((uint32_t)gl->w + 1u) >> 1;
                if ((uint64_t)gl->data_off + (uint64_t)stride * (uint64_t)gl->h <= (uint64_t)g.hcf_bitmap_avail) {
                    const uint8_t *src = g.hcf_bitmaps + gl->data_off;
                    for (int row = 0; row < (int)gl->h; row++) {
                        const int base_py = baseline + (int)gl->yoff + row;
                        const uint8_t *srow = src + (uint32_t)row * stride;
                        for (int col = 0; col < (int)gl->w; col++) {
                            const uint8_t sb = srow[col >> 1];
                            const uint8_t nib = (col & 1) ? (sb & 0x0Fu) : (uint8_t)(sb >> 4);
                            if (nib < 6u) continue;
                            const int base_px = pen_x + (int)gl->xoff + col;
                            for (int oi = 0; oi < n_off; oi++) {
                                const int px = base_px + offs[oi][0];
                                const int py = base_py + offs[oi][1];
                                if (px >= 0 && px < PANEL_W && py >= 0 && py < PANEL_H)
                                    p->px[py * PANEL_W + px] = OUTLINE_DARK;
                            }
                        }
                    }
                }
            }
            pen_x += (int)gl->xadv;
        }
    }
    int pen_x = x0;
    const char *q = s;
    while (*q) {
        const uint32_t cp = utf8_next(&q);
        const hcf_glyph_t *gl = hcf_find_glyph(cp, is_large);
        if (!gl) continue;
        if (gl->w > 0u && gl->h > 0u) {
            const uint32_t stride = ((uint32_t)gl->w + 1u) >> 1;
            if ((uint64_t)gl->data_off + (uint64_t)stride * (uint64_t)gl->h <= (uint64_t)g.hcf_bitmap_avail) {
                const uint8_t *src = g.hcf_bitmaps + gl->data_off;
                for (int row = 0; row < (int)gl->h; row++) {
                    const int py = baseline + (int)gl->yoff + row;
                    if (py < 0 || py >= PANEL_H) continue;
                    const uint8_t *srow = src + (uint32_t)row * stride;
                    for (int col = 0; col < (int)gl->w; col++) {
                        const int px = pen_x + (int)gl->xoff + col;
                        if (px < 0 || px >= PANEL_W) continue;
                        const uint8_t sb = srow[col >> 1];
                        const uint8_t nib = (col & 1) ? (sb & 0x0Fu) : (uint8_t)(sb >> 4);
                        if (nib == 0u) continue;
                        const int idx = py * PANEL_W + px;
                        if (nib == 15u) {
                            p->px[idx] = fg;
                        } else if (p->px[idx] == 0u) {
                            if (nib >= 8u) p->px[idx] = fg;
                            else if (nib >= 4u) p->px[idx] = blend_rgb(fg, 0xFF0E141Cu, (uint8_t)(nib * 17u));
                        } else {
                            p->px[idx] = blend_rgb(fg, p->px[idx], (uint8_t)(nib * 17u));
                        }
                    }
                }
            }
        }
        pen_x += (int)gl->xadv;
    }
}

static void draw_clock_active(hm_panel *p, uint64_t now_ms) {
    if (!g.clock_on || !g.has_track) {
        g.drawn_clock_on = g.clock_on;
        return;
    }
    restore_rect_bg(p, CLOCK_BOX_X, CLOCK_BOX_Y, CLOCK_BOX_W, CLOCK_BOX_H, 0);
    int hh = 0, mm = 0;
    int64_t abs_min = 0;
    get_clock_hm(now_ms, &hh, &mm, &abs_min);
    char clk[16];
    snprintf(clk, sizeof(clk), "%02u:%02u", (unsigned)hh % 24u, (unsigned)mm % 60u);
    if (g.hcf_ok) {
        const int tw = hcf_measure_str(clk, 1);
        const int cx_clk = 620 - tw;
        const uint32_t col = (g.style_float || g.style_frost) ? 0xFFFFFFFFu : g.fg_col;
        const int sh = g.style_float ? 2 : (g.style_frost ? 1 : 0);
        hcf_draw_panel_str(p, cx_clk, 31, 1, col, sh, clk);
    } else if (g.style_float || g.style_frost) {
        hm_text_in(p->px, PANEL_W, PANEL_H, 560, 17, 2, 1, OUTLINE_DARK, clk);
        hm_text_in(p->px, PANEL_W, PANEL_H, 560, 17, 2, 0, 0xFFFFFFFFu, clk);
    } else {
        hm_text_in(p->px, PANEL_W, PANEL_H, 560, 17, 2, 0, g.fg_col, clk);
    }
    g.drawn_clock_min = abs_min;
    g.drawn_clock_on = g.clock_on;
}

static void ascii_trunc(const char *src, char *dst, size_t cap, int max_chars) {
    size_t n = 0;
    while (*src && n + 1 < cap) {
        const unsigned char ch = (unsigned char)*src++;
        dst[n++] = (ch >= 32 && ch <= 126) ? (char)ch : ' ';
    }
    dst[n] = '\0';
    if ((int)n > max_chars && max_chars >= 4) {
        dst[max_chars - 3] = '.';
        dst[max_chars - 2] = '.';
        dst[max_chars - 1] = '.';
        dst[max_chars] = '\0';
    }
}

static inline uint8_t sample_mask_nib(const uint8_t *m, int sy, int tx) {
    const uint8_t byte = m[sy * (TEXT_W / 2) + (tx >> 1)];
    return (tx & 1) ? (byte & 0x0Fu) : (uint8_t)(byte >> 4);
}

static void draw_text_area(hm_panel *p) {
    const int cx = panel_content_x();
    restore_rect_bg(p, cx - 2, TEXT_Y - 2, TEXT_W + 4, TEXT_H + 4, g.clock_on);

    if (!g.use_mask) {
        char r1[44], r2[32], r3[44];
        ascii_trunc(g.title, r1, sizeof(r1), g.clock_on ? (g.cover_on ? 32 : 37) : 40);
        ascii_trunc(g.lyric, r2, sizeof(r2), 26);
        ascii_trunc(g.next_lyric, r3, sizeof(r3), 40);
        if (g.style_float) {
            hm_text_in(p->px, PANEL_W, PANEL_H, cx, 20, 2, 1, OUTLINE_DARK, r1);
            hm_text_in(p->px, PANEL_W, PANEL_H, cx, 48, 3, 2, OUTLINE_DARK, r2);
            hm_text_in(p->px, PANEL_W, PANEL_H, cx, 82, 2, 1, OUTLINE_DARK, r3);
        }
        hm_text_in(p->px, PANEL_W, PANEL_H, cx, 20, 2, 0, g.fg_col, r1);
        hm_text_in(p->px, PANEL_W, PANEL_H, cx, 48, 3, 0, g.accent_col, r2);
        hm_text_in(p->px, PANEL_W, PANEL_H, cx, 82, 2, 0, g.muted_col, r3);
        return;
    }

    const uint8_t *active_mask = (g.active_mode == ACTIVE_BT) ? bt_text_mask : wifi_text_mask;

    if (g.style_float) {
        for (int pass = 0; pass < 2; pass++) {
            for (int ty = 0; ty < TEXT_H; ty++) {
                const int py = TEXT_Y + ty;
                const int is_hdr = (ty < 28);
                for (int tx = 0; tx < TEXT_W; tx++) {
                    const int px = cx + tx;
                    if (g.clock_on && px >= CLOCK_BOX_X && py < 38) continue;
                    const uint8_t nib = sample_mask_nib(active_mask, ty, tx);
                    if (nib < 8u) continue;
                    const uint32_t fg = is_hdr ? g.fg_col : ((ty < 64) ? g.accent_col : g.muted_col);
                    if (pass == 0) {
                        for (int ody = -2; ody <= 2; ody++) {
                            const int oy = py + ody;
                            if (oy < TEXT_Y - 2 || oy >= TEXT_Y + TEXT_H + 2) continue;
                            for (int odx = -2; odx <= 2; odx++) {
                                if (odx * odx + ody * ody > 5) continue;
                                const int ox = px + odx;
                                if (ox < cx - 2 || ox >= cx + TEXT_W + 2) continue;
                                if (g.clock_on && ox >= CLOCK_BOX_X && oy < 38) continue;
                                p->px[oy * PANEL_W + ox] = OUTLINE_DARK;
                            }
                        }
                    } else {
                        p->px[py * PANEL_W + px] = fg;
                    }
                }
            }
        }
        return;
    }

    const uint32_t hdr_col = g.style_frost ? 0xFFFFFFFFu : g.fg_col;
    const uint32_t sub_col = g.style_frost ? 0xFFDCE6F0u : g.muted_col;

    for (int ty = 0; ty < TEXT_H; ty++) {
        const int py = TEXT_Y + ty;
        const int is_hdr = (ty < 28);
        for (int tx = 0; tx < TEXT_W; tx++) {
            const int px = cx + tx;
            if (g.clock_on && px >= CLOCK_BOX_X && py < 38) continue;
            const int idx = py * PANEL_W + px;

            const uint8_t nib = sample_mask_nib(active_mask, ty, tx);
            const uint32_t fg = is_hdr ? hdr_col : ((ty < 64) ? g.accent_col : sub_col);

            if (nib == 0u) {
                if (g.style_frost && tx > 0 && ty > 0) {
                    const int sy_sh = ty - 1;
                    if ((is_hdr && sy_sh < 28) || (!is_hdr && sy_sh >= 28)) {
                        if (sample_mask_nib(active_mask, sy_sh, tx - 1) >= 7u) {
                            p->px[idx] = OUTLINE_DARK;
                            continue;
                        }
                    }
                }
                p->px[idx] = card_bg[idx];
            } else if (nib == 15u) {
                p->px[idx] = fg;
            } else if (card_bg[idx] == 0u) {
                if (nib >= 8u) p->px[idx] = fg;
                else if (nib >= 4u) p->px[idx] = blend_rgb(fg, 0xFF0E141Cu, (uint8_t)(nib * 17u));
                else p->px[idx] = 0u;
            } else {
                p->px[idx] = blend_rgb(fg, card_bg[idx], (uint8_t)(nib * 17u));
            }
        }
    }
}

static void draw_bottom_bar(hm_panel *p) {
    static const uint8_t eq_lut[8][3] = {
        {4, 10, 6}, {7, 13, 9}, {11, 6, 12}, {8, 11, 5},
        {13, 8, 10}, {6, 12, 7}, {10, 5, 13}, {5, 9, 8}
    };
    const int cx = panel_content_x();
    restore_rect_bg(p, cx - 2, BAR_Y_RECT, (PANEL_W - 14) - (cx - 2), BAR_H_RECT, 0);

    /* 14x14 3-bar EQ or Play/Pause icon at (cx, 113) */
    if (g.playing && g.anim_on) {
        const uint8_t *h = eq_lut[g.eq_phase & 7u];
        for (int b = 0; b < 3; b++) {
            const int bx = cx + 1 + b * 5;
            const int by = 127 - (int)h[b];
            if (g.style_float) hm_fill_in(p->px, PANEL_W, PANEL_H, bx - 2, by - 2, 7, (int)h[b] + 4, OUTLINE_DARK);
            hm_fill_in(p->px, PANEL_W, PANEL_H, bx, by, 3, (int)h[b], g.accent_col);
        }
    } else if (g.playing) {
        if (g.style_float) {
            hm_fill_in(p->px, PANEL_W, PANEL_H, cx + 1, 113, 6, 14, OUTLINE_DARK);
            hm_fill_in(p->px, PANEL_W, PANEL_H, cx + 7, 113, 6, 14, OUTLINE_DARK);
        }
        hm_fill_in(p->px, PANEL_W, PANEL_H, cx + 2, 115, 3, 10, g.accent_col);
        hm_fill_in(p->px, PANEL_W, PANEL_H, cx + 9, 115, 3, 10, g.accent_col);
    } else {
        if (g.style_float) {
            for (int row = 0; row < 10; row++) {
                const int w = 1 + (row < 5 ? row : 9 - row) * 2;
                const int len = w > 8 ? 8 : w;
                hm_fill_in(p->px, PANEL_W, PANEL_H, cx + 1, 113 + row, len + 4, 5, OUTLINE_DARK);
            }
        }
        for (int row = 0; row < 10; row++) {
            const int w = 1 + (row < 5 ? row : 9 - row) * 2;
            const int len = w > 8 ? 8 : w;
            hm_fill_in(p->px, PANEL_W, PANEL_H, cx + 3, 115 + row, len, 1, g.muted_col);
        }
    }

    /* Format duration first so progress bar cleanly adapts to smooth anti-aliased timer width */
    uint32_t ps = g.pos_ms / 1000u, ds = g.dur_ms / 1000u;
    if (ps > 5999u) ps = 5999u;
    if (ds > 5999u) ds = 5999u;
    char tbuf[16];
    snprintf(tbuf, sizeof(tbuf), "%02u:%02u / %02u:%02u", ps / 60u, ps % 60u, ds / 60u, ds % 60u);
    const int tw_bar = g.hcf_ok ? hcf_measure_str(tbuf, 0) : hm_text_width(tbuf, 1);
    const int tx_bar = (PANEL_W - 20) - tw_bar;

    /* Capsule progress bar (bar_h = 5, y = 118..122, center y = 120) */
    const int bar_x = cx + (g.has_cover ? 20 : 22);
    const int bar_w = (tx_bar - bar_x - 14 > 60) ? (tx_bar - bar_x - 14) : 60;
    const int bar_y = 118, bar_h = 5;
    int fill_w = 0;
    if (g.dur_ms > 0u) {
        const uint32_t clamped = g.pos_ms > g.dur_ms ? g.dur_ms : g.pos_ms;
        fill_w = (int)(((uint64_t)clamped * (uint64_t)bar_w) / (uint64_t)g.dur_ms);
    }
    if (g.style_float) {
        hm_fill_in(p->px, PANEL_W, PANEL_H, bar_x - 1, bar_y - 2, bar_w + 2, bar_h + 4, OUTLINE_DARK);
        hm_fill_in(p->px, PANEL_W, PANEL_H, bar_x - 2, bar_y - 1, bar_w + 4, bar_h + 2, OUTLINE_DARK);
    }
    const uint32_t trk_col = (g.style_float || g.style_frost) ? 0xFF0E141Cu : 0xFF26323Eu;
    for (int x = 0; x < bar_w; x++) {
        const int cap_end = (x == 0 || x == bar_w - 1);
        const int y0 = cap_end ? (bar_y + 1) : bar_y;
        const int hh = cap_end ? (bar_h - 2) : bar_h;
        for (int dy = 0; dy < hh; dy++) {
            p->px[(y0 + dy) * PANEL_W + (bar_x + x)] = trk_col;
        }
    }
    for (int x = 0; x < fill_w; x++) {
        const int cap_end = (x == 0 || (fill_w >= 4 && x == fill_w - 1));
        const int y0 = cap_end ? (bar_y + 1) : bar_y;
        const int hh = cap_end ? (bar_h - 2) : bar_h;
        for (int dy = 0; dy < hh; dy++) {
            p->px[(y0 + dy) * PANEL_W + (bar_x + x)] = g.accent_col;
        }
    }
    if (g.anim_on && g.playing && g.dur_ms > 0u) {
        const int hx = bar_x + fill_w, hy = 120;
        if (g.style_float) {
            for (int dy = -5; dy <= 5; dy++) {
                for (int dx = -5; dx <= 5; dx++) {
                    if (dx * dx + dy * dy <= 25)
                        p->px[(hy + dy) * PANEL_W + (hx + dx)] = OUTLINE_DARK;
                }
            }
        }
        for (int dy = -3; dy <= 3; dy++) {
            for (int dx = -3; dx <= 3; dx++) {
                if (dx * dx + dy * dy <= 10)
                    p->px[(hy + dy) * PANEL_W + (hx + dx)] = HEAD_DOT_COLOR;
            }
        }
    }

    if (g.hcf_ok) {
        const uint32_t tcol = (g.style_float || g.style_frost) ? 0xFFFFFFFFu : g.muted_col;
        const int sh = g.style_float ? 2 : (g.style_frost ? 1 : 0);
        hcf_draw_panel_str(p, tx_bar, 126, 0, tcol, sh, tbuf);
    } else if (g.style_float || g.style_frost) {
        hm_text_in(p->px, PANEL_W, PANEL_H, tx_bar, 116, 1, 1, OUTLINE_DARK, tbuf);
        hm_text_in(p->px, PANEL_W, PANEL_H, tx_bar, 116, 1, 0, 0xFFFFFFFFu, tbuf);
    } else {
        hm_text_in(p->px, PANEL_W, PANEL_H, tx_bar, 116, 1, 0, g.muted_col, tbuf);
    }
}

static void draw_compact_card_bg(hm_panel *p, int bx, int by, int bw, int bh, int br) {
    memset(p->px, 0, (size_t)PANEL_W * (size_t)PANEL_H * sizeof(uint32_t));
    if (g.style_float) return;

    const int custom_bg = (g.bg_col != 0xFF0D1418u);
    const int r0 = g.style_frost
        ? (custom_bg ? (int)((g.bg_col >> 16) & 0xFFu) + 22 : 0x24)
        : (custom_bg ? (int)((g.bg_col >> 16) & 0xFFu) : 0x0B);
    const int g0 = g.style_frost
        ? (custom_bg ? (int)((g.bg_col >> 8) & 0xFFu) + 25 : 0x2D)
        : (custom_bg ? (int)((g.bg_col >> 8) & 0xFFu) : 0x10);
    const int b0 = g.style_frost
        ? (custom_bg ? (int)(g.bg_col & 0xFFu) + 32 : 0x39)
        : (custom_bg ? (int)(g.bg_col & 0xFFu) : 0x16);
    const int r1 = g.style_frost
        ? (custom_bg ? (int)((g.bg_col >> 16) & 0xFFu) + 8 : 0x15)
        : (custom_bg ? (r0 + 7 > 255 ? 255 : r0 + 7) : 0x12);
    const int g1 = g.style_frost
        ? (custom_bg ? (int)((g.bg_col >> 8) & 0xFFu) + 10 : 0x1B)
        : (custom_bg ? (g0 + 9 > 255 ? 255 : g0 + 9) : 0x19);
    const int b1 = g.style_frost
        ? (custom_bg ? (int)(g.bg_col & 0xFFu) + 14 : 0x24)
        : (custom_bg ? (b0 + 13 > 255 ? 255 : b0 + 13) : 0x23);

    const int r2_4 = 4 * br * br;
    const int glow_cx = bw / 2, glow_cy = bh / 2;
    const int glow_r2 = 16384; /* 128^2 */
    for (int ly = 0; ly < bh; ly++) {
        int dy = 0;
        if (ly < br) dy = br - 1 - ly;
        else if (ly >= bh - br) dy = ly - (bh - br);
        const int dy2_r = (2 * dy + 1) * (2 * dy + 1);
        const int py = by + ly;
        if (py < 0 || py >= PANEL_H) continue;

        const uint32_t t = (bh > 1) ? (uint32_t)((ly * 255) / (bh - 1)) : 0u;
        const int br_c = r0 + (((r1 - r0) * (int)t) >> 8);
        const int bg_c = g0 + (((g1 - g0) * (int)t) >> 8);
        const int bb_c = b0 + (((b1 - b0) * (int)t) >> 8);
        const int gdy = ly - glow_cy;
        const int gdy2 = gdy * gdy * 2;
        const uint32_t top_sheen = (g.style_frost && ly < 40) ? (uint32_t)(((40 - ly) * (40 - ly)) >> 6) : 0u;

        for (int lx = 0; lx < bw; lx++) {
            int dx = 0;
            if (lx < br) dx = br - 1 - lx;
            else if (lx >= bw - br) dx = lx - (bw - br);
            const int d2_r = (2 * dx + 1) * (2 * dx + 1) + dy2_r;
            if (d2_r > r2_4) continue;
            const int px = bx + lx;
            if (px < 0 || px >= PANEL_W) continue;

            int rr = br_c, gg = bg_c, bbv = bb_c;
            if (g.style_frost) {
                uint32_t h = ((uint32_t)px * 374761393u) ^ ((uint32_t)py * 668265263u);
                h = (h ^ (h >> 13)) * 1274126177u;
                const int grain = (int)((h >> 24) & 7u) - 3;
                rr += grain; gg += grain; bbv += grain;
                if (rr < 0) rr = 0; else if (rr > 255) rr = 255;
                if (gg < 0) gg = 0; else if (gg > 255) gg = 255;
                if (bbv < 0) bbv = 0; else if (bbv > 255) bbv = 255;
            }
            uint32_t c = 0xFF000000u | ((uint32_t)rr << 16) | ((uint32_t)gg << 8) | (uint32_t)bbv;

            if (g.style_frost) {
                int diag = (lx + ly * 2) - 96;
                if (diag < 0) diag = -diag;
                uint32_t sheen = top_sheen;
                if (diag < 96) sheen += (uint32_t)((96 - diag) >> 3);
                if (sheen > 30u) sheen = 30u;
                if (sheen > 0u) c = blend_rgb(0xFFEAF3FFu, c, (uint8_t)sheen);
            }

            const int gdx = lx - glow_cx;
            const int gd2 = gdx * gdx + gdy2;
            if (gd2 < glow_r2) {
                const uint32_t u = (uint32_t)((glow_r2 - gd2) >> 6);
                const uint32_t w = (u * u * 22u) >> 16;
                if (w > 0u) c = blend_rgb(g.accent_col, c, (uint8_t)(w > 255u ? 255u : w));
            }

            const int edge0 = (lx == 0 || lx == bw - 1 || ly == 0 || ly == bh - 1 ||
                d2_r > (4 * (br - 1) * (br - 1)));
            const int edge1 = (!edge0 && (lx == 1 || lx == bw - 2 || ly == 1 || ly == bh - 2 ||
                d2_r > (4 * (br - 2) * (br - 2))));
            if (g.style_frost) {
                if (edge0) {
                    p->px[py * PANEL_W + px] = (ly < 18) ? blend_rgb(0xFFD8E6F8u, 0xFF0A0E14u, 72u) : 0xFF0C1016u;
                } else if (edge1) {
                    if (ly < 20) p->px[py * PANEL_W + px] = blend_rgb(0xFFF6FAFFu, c, (lx < bw / 2) ? 185u : 145u);
                    else if (ly > bh - 20) p->px[py * PANEL_W + px] = blend_rgb(g.accent_col, blend_rgb(0xFFFFFFFFu, c, 46u), 42u);
                    else p->px[py * PANEL_W + px] = blend_rgb(0xFFEAF3FFu, c, 78u);
                } else {
                    static const uint8_t bayer4[4][4] = {
                        {  0,  8,  2, 10 },
                        { 12,  4, 14,  6 },
                        {  3, 11,  1,  9 },
                        { 15,  7, 13,  5 }
                    };
                    const uint8_t thr = (ly < 22) ? 12u : 11u;
                    p->px[py * PANEL_W + px] = (bayer4[py & 3][px & 3] > thr) ? 0u : c;
                }
            } else {
                if (edge0) {
                    const uint8_t rim_a = (ly < 28) ? 48u : 26u;
                    c = blend_rgb(0xFFFFFFFFu, c, rim_a);
                }
                p->px[py * PANEL_W + px] = c;
            }
        }
    }
}

static void draw_standby_card(hm_panel *p, uint64_t now_ms) {
    const char *brand = "Shio-Lyric";

    if (g.clock_on) {
        const int bw = 232, bh = 94, bx = PANEL_W - bw, by = 0;
        draw_compact_card_bg(p, bx, by, bw, bh, 18);
        int hh = 0, mm = 0;
        int64_t abs_min = 0;
        get_clock_hm(now_ms, &hh, &mm, &abs_min);
        char clk[16];
        snprintf(clk, sizeof(clk), "%02u:%02u", (unsigned)hh % 24u, (unsigned)mm % 60u);
        const int clk_x = bx + (bw - hm_text_width(clk, 5)) / 2;
        if (g.style_float || g.style_frost) {
            hm_text_in(p->px, PANEL_W, PANEL_H, clk_x, by + 16, 5, g.style_float ? 2 : 1, OUTLINE_DARK, clk);
        }
        hm_text_in(p->px, PANEL_W, PANEL_H, clk_x, by + 16, 5, 0, g.style_frost ? 0xFFFFFFFFu : g.fg_col, clk);
        if (g.hcf_ok) {
            const int br_x = bx + (bw - hcf_measure_str(brand, 0)) / 2;
            const uint32_t bcol = (g.style_float || g.style_frost) ? 0xFFF0F6FCu : g.muted_col;
            const int sh = g.style_float ? 2 : (g.style_frost ? 1 : 0);
            hcf_draw_panel_str(p, br_x, by + 77, 0, bcol, sh, brand);
        } else {
            const int br_x = bx + (bw - hm_text_width(brand, 1)) / 2;
            if (g.style_float || g.style_frost) {
                hm_text_in(p->px, PANEL_W, PANEL_H, br_x, by + 68, 1, 1, OUTLINE_DARK, brand);
            }
            hm_text_in(p->px, PANEL_W, PANEL_H, br_x, by + 68, 1, 0, g.style_frost ? 0xFFE8F2FCu : g.muted_col, brand);
        }
        g.drawn_clock_min = abs_min;
    } else {
        const int bw = 160, bh = 46, bx = PANEL_W - bw, by = 0;
        draw_compact_card_bg(p, bx, by, bw, bh, 14);
        if (g.hcf_ok) {
            const int br_x = bx + (bw - hcf_measure_str(brand, 0)) / 2;
            const int sh = g.style_float ? 2 : (g.style_frost ? 1 : 0);
            hcf_draw_panel_str(p, br_x, by + 29, 0, g.accent_col, sh, brand);
        } else {
            const int br_x = bx + (bw - hm_text_width(brand, 1)) / 2;
            if (g.style_float || g.style_frost) {
                hm_text_in(p->px, PANEL_W, PANEL_H, br_x, by + 18, 1, 1, OUTLINE_DARK, brand);
            }
            hm_text_in(p->px, PANEL_W, PANEL_H, br_x, by + 18, 1, 0, g.accent_col, brand);
        }
    }
    g.drawn_clock_on = g.clock_on;
}

static void draw_flight_minimal(hm_panel *p, uint64_t now_ms) {
    memset(p->px, 0, (size_t)PANEL_W * (size_t)PANEL_H * sizeof(uint32_t));

    if (g.clock_on || g.flight_clock_only) {
        int hh = 0, mm = 0;
        int64_t abs_min = 0;
        get_clock_hm(now_ms, &hh, &mm, &abs_min);
        char clk[16];
        snprintf(clk, sizeof(clk), "%02u:%02u", (unsigned)hh % 24u, (unsigned)mm % 60u);
        if (g.flight_clock_only) {
            hm_text_in(p->px, PANEL_W, PANEL_H, 536, 14, 3, 2, OUTLINE_DARK, clk);
            hm_text_in(p->px, PANEL_W, PANEL_H, 536, 14, 3, 0, g.fg_col, clk);
        } else {
            hm_text_in(p->px, PANEL_W, PANEL_H, 564, 15, 2, 1, OUTLINE_DARK, clk);
            hm_text_in(p->px, PANEL_W, PANEL_H, 564, 15, 2, 0, g.fg_col, clk);
        }
        g.drawn_clock_min = abs_min;
    }
    g.drawn_clock_on = g.clock_on || g.flight_clock_only;

    if (g.flight_clock_only || !g.has_track) return;

    const int right_edge = g.clock_on ? 548 : 626;

    if (!g.use_mask) {
        char line[36];
        const char *src = g.lyric[0] ? g.lyric : g.title;
        ascii_trunc(src, line, sizeof(line), g.clock_on ? 32 : 36);
        if (line[0]) {
            const int tw = hm_text_width(line, 2);
            int x = right_edge - tw;
            if (x < 8) x = 8;
            hm_text_in(p->px, PANEL_W, PANEL_H, x, 14, 2, 1, OUTLINE_DARK, line);
            hm_text_in(p->px, PANEL_W, PANEL_H, x, 14, 2, 0, g.fg_col, line);
        }
        return;
    }

    const uint8_t *active_mask = (g.active_mode == ACTIVE_BT) ? bt_text_mask : wifi_text_mask;
    int min_tx = TEXT_W, max_tx = -1;
    for (int ty = 28; ty < 64; ty++) {
        const int row_off = ty * (TEXT_W / 2);
        for (int tx = 0; tx < TEXT_W; tx++) {
            const uint8_t byte = active_mask[row_off + (tx >> 1)];
            const uint8_t nib = (tx & 1) ? (byte & 0x0Fu) : (uint8_t)(byte >> 4);
            if (nib >= 7u) {
                if (tx < min_tx) min_tx = tx;
                if (tx > max_tx) max_tx = tx;
            }
        }
    }
    if (max_tx < min_tx) return;

    const int ink_w = max_tx - min_tx + 1;
    int dst_x0 = right_edge - ink_w;
    if (dst_x0 < 16) dst_x0 = 16;
    const int dst_y0 = 4;

    /* Subtle status dot to the left of the lyric line */
    if (dst_x0 >= 14) {
        const int dcx = dst_x0 - 10, dcy = 23;
        const uint32_t dot_c = g.playing ? g.accent_col : g.muted_col;
        for (int dy = -4; dy <= 4; dy++) {
            for (int dx = -4; dx <= 4; dx++) {
                const int d2 = dx * dx + dy * dy;
                if (d2 <= 16) p->px[(dcy + dy) * PANEL_W + (dcx + dx)] = OUTLINE_DARK;
            }
        }
        for (int dy = -2; dy <= 2; dy++) {
            for (int dx = -2; dx <= 2; dx++) {
                if (dx * dx + dy * dy <= 5) p->px[(dcy + dy) * PANEL_W + (dcx + dx)] = dot_c;
            }
        }
    }

    /* Pass 1: crisp dark outline */
    for (int ty = 28; ty < 64; ty++) {
        const int py = dst_y0 + (ty - 28);
        const int row_off = ty * (TEXT_W / 2);
        for (int tx = min_tx; tx <= max_tx; tx++) {
            const int px = dst_x0 + (tx - min_tx);
            if (px >= right_edge + 2) break;
            const uint8_t byte = active_mask[row_off + (tx >> 1)];
            const uint8_t nib = (tx & 1) ? (byte & 0x0Fu) : (uint8_t)(byte >> 4);
            if (nib < 7u) continue;
            for (int ody = -2; ody <= 2; ody++) {
                const int oy = py + ody;
                if (oy < 0 || oy >= 48) continue;
                for (int odx = -2; odx <= 2; odx++) {
                    if (odx * odx + ody * ody > 5) continue;
                    const int ox = px + odx;
                    if (ox < 0 || ox >= (g.clock_on ? 556 : PANEL_W)) continue;
                    p->px[oy * PANEL_W + ox] = OUTLINE_DARK;
                }
            }
        }
    }
    /* Pass 2: crisp foreground glyph fill */
    for (int ty = 28; ty < 64; ty++) {
        const int py = dst_y0 + (ty - 28);
        const int row_off = ty * (TEXT_W / 2);
        for (int tx = min_tx; tx <= max_tx; tx++) {
            const int px = dst_x0 + (tx - min_tx);
            if (px >= right_edge + 2) break;
            const uint8_t byte = active_mask[row_off + (tx >> 1)];
            const uint8_t nib = (tx & 1) ? (byte & 0x0Fu) : (uint8_t)(byte >> 4);
            if (nib >= 7u) p->px[py * PANEL_W + px] = g.fg_col;
        }
    }
}


/* ---- JSON & HTTP Helpers (Zero malloc) ---- */
static const char *skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

static const char *skip_json_val(const char *p) {
    p = skip_ws(p);
    if (*p == '"') {
        p++;
        while (*p) {
            if (*p == '\\' && p[1]) { p += 2; continue; }
            if (*p == '"') return p + 1;
            p++;
        }
        return p;
    }
    if (*p == '{' || *p == '[') {
        const char open_c = *p, close_c = (*p == '{') ? '}' : ']';
        int depth = 1;
        p++;
        while (*p && depth > 0) {
            if (*p == '"') {
                p++;
                while (*p) {
                    if (*p == '\\' && p[1]) { p += 2; continue; }
                    if (*p == '"') { p++; break; }
                    p++;
                }
                continue;
            }
            if (*p == open_c) depth++;
            else if (*p == close_c) depth--;
            p++;
        }
        return p;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
    return p;
}

static const char *json_find_key(const char *js, const char *key) {
    const size_t klen = strlen(key);
    const char *p = skip_ws(js);
    if (*p != '{') return NULL;
    p = skip_ws(p + 1);
    while (*p && *p != '}') {
        if (*p != '"') return NULL;
        const char *kstart = p + 1;
        p++;
        while (*p && *p != '"') {
            if (*p == '\\' && p[1]) { p += 2; continue; }
            p++;
        }
        if (*p != '"') return NULL;
        const size_t cur_len = (size_t)(p - kstart);
        p = skip_ws(p + 1);
        if (*p != ':') return NULL;
        p = skip_ws(p + 1);
        if (cur_len == klen && memcmp(kstart, key, klen) == 0) return p;
        p = skip_json_val(p);
        p = skip_ws(p);
        if (*p == ',') p = skip_ws(p + 1);
        else break;
    }
    return NULL;
}

static int json_get_bool(const char *js, const char *key, int *out) {
    const char *v = json_find_key(js, key);
    if (!v) return 0;
    if (strncmp(v, "true", 4) == 0) { *out = 1; return 1; }
    if (strncmp(v, "false", 5) == 0) { *out = 0; return 1; }
    if (*v == '1' && !isdigit((unsigned char)v[1])) { *out = 1; return 1; }
    if (*v == '0' && !isdigit((unsigned char)v[1])) { *out = 0; return 1; }
    return 0;
}

static int json_get_u64(const char *js, const char *key, uint64_t *out) {
    const char *v = json_find_key(js, key);
    if (!v || !isdigit((unsigned char)*v)) return 0;
    char *end = NULL;
    const unsigned long long val = strtoull(v, &end, 10);
    if (end == v) return 0;
    *out = (uint64_t)val;
    return 1;
}

static int json_get_i64(const char *js, const char *key, int64_t *out) {
    const char *v = json_find_key(js, key);
    if (!v || (!isdigit((unsigned char)*v) && *v != '-')) return 0;
    char *end = NULL;
    const long long val = strtoll(v, &end, 10);
    if (end == v) return 0;
    *out = (int64_t)val;
    return 1;
}

static int json_get_str(const char *js, const char *key, char *out, size_t cap) {
    const char *v = json_find_key(js, key);
    if (!v || *v != '"') return 0;
    v++;
    size_t n = 0;
    while (*v && *v != '"') {
        char ch = *v++;
        if (ch == '\\' && *v) {
            const char esc = *v++;
            if (esc == 'n') ch = '\n';
            else if (esc == 'r') ch = '\r';
            else if (esc == 't') ch = '\t';
            else ch = esc;
        }
        if (n + 1 < cap) out[n++] = ch;
    }
    out[n] = '\0';
    return 1;
}

static int set_nonblock(int fd) {
    const int fl = fcntl(fd, F_GETFL, 0);
    return (fl >= 0 && fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0);
}

static void close_client(client_t *c) {
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->state = 0;
    c->rx_len = 0;
    c->hdr_end = 0;
    c->content_len = 0;
    c->tx_len = 0;
    c->tx_sent = 0;
    c->ext_tx = NULL;
    c->ext_len = 0;
    c->ext_sent = 0;
}

static void send_reply(client_t *c, int code, const char *st, const char *ctype, const char *body) {
    const size_t blen = body ? strlen(body) : 0u;
    const int n = snprintf(c->tx, sizeof(c->tx),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "Cache-Control: no-store\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
        "Access-Control-Allow-Headers: Content-Type, X-Cover-Id\r\n"
        "\r\n%s",
        code, st, ctype, blen, body ? body : "");
    c->tx_len = (n > 0 && (size_t)n < sizeof(c->tx)) ? (size_t)n : (sizeof(c->tx) - 1u);
    c->tx_sent = 0;
    c->ext_tx = NULL;
    c->ext_len = 0;
    c->ext_sent = 0;
    c->state = 2;
}

static void send_web(client_t *c) {
    const int n = snprintf(c->tx, sizeof(c->tx),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "Cache-Control: no-store\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
        "Access-Control-Allow-Headers: Content-Type, X-Cover-Id\r\n"
        "\r\n",
        web_html_len);
    c->tx_len = (n > 0 && (size_t)n < sizeof(c->tx)) ? (size_t)n : (sizeof(c->tx) - 1u);
    c->tx_sent = 0;
    c->ext_tx = web_html;
    c->ext_len = web_html_len;
    c->ext_sent = 0;
    c->state = 2;
}

/* ---- HaloOS BT / Local MP3 IPC & Mode Arbitration ---- */
static void write_music_cmd(const char *cmd) {
    const int fd = open(MUSIC_CMD_TMP_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    char buf[32];
    const int n = snprintf(buf, sizeof(buf), "%s\n", cmd);
    int ok = (n > 0 && (size_t)n < sizeof(buf));
    if (ok) {
        size_t off = 0u;
        const size_t len = (size_t)n;
        while (off < len) {
            const ssize_t w = write(fd, buf + off, len - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                ok = 0;
                break;
            }
            if (w == 0) {
                ok = 0;
                break;
            }
            off += (size_t)w;
        }
    }
    if (close(fd) != 0) ok = 0;
    if (!ok) {
        unlink(MUSIC_CMD_TMP_PATH);
        return;
    }
    if (rename(MUSIC_CMD_TMP_PATH, MUSIC_CMD_PATH) != 0) {
        unlink(MUSIC_CMD_TMP_PATH);
    }
}

static void send_5622_cmd(const char *cmd) {
    if (g.bt.p5622_fd < 0 || g.bt.p5622_state != BT5622_OPEN) return;
    char buf[32];
    const int n = snprintf(buf, sizeof(buf), "%s\n", cmd);
    if (n > 0) {
        ssize_t w;
        do {
            w = send(g.bt.p5622_fd, buf, (size_t)n, MSG_NOSIGNAL);
        } while (w < 0 && errno == EINTR);
        (void)w;
    }
}

static int split_pipe_field(const char **pp, char *out, size_t cap) {
    if (!pp || !*pp) {
        if (cap > 0u) out[0] = '\0';
        return 0;
    }
    const char *s = *pp;
    const char *bar = strchr(s, '|');
    size_t len = bar ? (size_t)(bar - s) : strlen(s);
    if (cap > 0u) {
        if (len >= cap) len = cap - 1u;
        memcpy(out, s, len);
        out[len] = '\0';
    }
    *pp = bar ? (bar + 1) : NULL;
    return 1;
}

static void poll_music_status(void) {
    struct stat st;
    if (stat(MUSIC_STATUS_PATH, &st) != 0 || st.st_size <= 0) {
        g.bt.ms_active = 0;
        return;
    }
    const time_t rt = time(NULL);
    if (rt > st.st_mtime + 5) {
        g.bt.ms_active = 0;
        return;
    }
    const int fd = open(MUSIC_STATUS_PATH, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        g.bt.ms_active = 0;
        return;
    }
    char buf[512];
    ssize_t n;
    do {
        n = read(fd, buf, sizeof(buf) - 1u);
    } while (n < 0 && errno == EINTR);
    close(fd);
    if (n <= 0) {
        g.bt.ms_active = 0;
        return;
    }
    buf[n] = '\0';
    for (ssize_t i = n - 1; i >= 0 && (buf[i] == '\n' || buf[i] == '\r'); i--) buf[i] = '\0';

    char f_state[24] = {0}, f_title[256] = {0}, f_idx[16] = {0}, f_cnt[16] = {0};
    char f_vol[16] = {0}, f_src[16] = {0}, f_pos[16] = {0}, f_dur[16] = {0};
    char f_out[16] = {0}, f_shuf[16] = {0};
    const char *p = buf;
    split_pipe_field(&p, f_state, sizeof(f_state));
    split_pipe_field(&p, f_title, sizeof(f_title));
    split_pipe_field(&p, f_idx, sizeof(f_idx));
    split_pipe_field(&p, f_cnt, sizeof(f_cnt));
    split_pipe_field(&p, f_vol, sizeof(f_vol));
    split_pipe_field(&p, f_src, sizeof(f_src));
    split_pipe_field(&p, f_pos, sizeof(f_pos));
    split_pipe_field(&p, f_dur, sizeof(f_dur));
    split_pipe_field(&p, f_out, sizeof(f_out));
    split_pipe_field(&p, f_shuf, sizeof(f_shuf));
    (void)f_vol;
    (void)f_out;

    if (strcmp(f_state, "playing") == 0) {
        g.bt.ms_state = 1;
        g.bt.ms_active = 1;
    } else if (strcmp(f_state, "paused") == 0) {
        g.bt.ms_state = 2;
        g.bt.ms_active = 1;
    } else {
        g.bt.ms_state = 0;
        g.bt.ms_active = 0;
    }
    snprintf(g.bt.ms_raw_title, sizeof(g.bt.ms_raw_title), "%s", f_title);
    snprintf(g.bt.ms_source, sizeof(g.bt.ms_source), "%s", f_src);
    g.bt.ms_index = atoi(f_idx);
    g.bt.ms_count = atoi(f_cnt);
    g.bt.ms_pos_s = atoi(f_pos);
    g.bt.ms_dur_s = atoi(f_dur);
    g.bt.ms_shuffle = atoi(f_shuf);
}

static void poll_bt_status(void) {
    g.bt.bt_up = 0;
    g.bt.bt_stream = 0;
    g.bt.bt_play = -1;
    g.bt.bt_phone_conn = 0;
    g.bt.bt_dev_name[0] = '\0';

    const int fd = open(BT_STATUS_PATH, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char buf[2048];
    ssize_t n;
    do {
        n = read(fd, buf, sizeof(buf) - 1u);
    } while (n < 0 && errno == EINTR);
    close(fd);
    if (n <= 0) return;
    buf[n] = '\0';

    char *p = buf;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        size_t ll = strlen(p);
        while (ll > 0u && p[ll - 1u] == '\r') p[--ll] = '\0';

        if (strncmp(p, "up ", 3) == 0) {
            g.bt.bt_up = atoi(p + 3);
        } else if (strncmp(p, "music ", 6) == 0) {
            int st = 0, pl = -1;
            if (sscanf(p + 6, "%d %d", &st, &pl) >= 1) {
                g.bt.bt_stream = st;
                g.bt.bt_play = pl;
            }
        } else if (strncmp(p, "dev ", 4) == 0) {
            char bda[32] = {0}, kind[24] = {0}, state[24] = {0};
            int known = 0, rssi = 0, off = 0;
            if (sscanf(p + 4, "%31s %23s %23s %d %d %n", bda, kind, state, &known, &rssi, &off) >= 5) {
                (void)bda; (void)known; (void)rssi;
                if (strcmp(kind, "phone") == 0 && strcmp(state, "connected") == 0) {
                    g.bt.bt_phone_conn = 1;
                    if (off > 0 && p[4 + off]) {
                        snprintf(g.bt.bt_dev_name, sizeof(g.bt.bt_dev_name), "%s", p + 4 + off);
                    }
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
}

static void bt5622_close(void) {
    if (g.bt.p5622_fd >= 0) close(g.bt.p5622_fd);
    g.bt.p5622_fd = -1;
    g.bt.p5622_state = BT5622_DISC;
    g.bt.p5622_rx_len = 0u;
    g.bt.p5622_skip_rem = 0u;
    g.bt.p5622_link = 0;
    g.bt.p5622_stream = 0;
    g.bt.p5622_play = -1;
    g.bt.p5622_title[0] = '\0';
    g.bt.p5622_artist[0] = '\0';
    g.bt.p5622_name[0] = '\0';
    g.bt.p5622_pos_ms = 0;
    g.bt.p5622_dur_ms = 0;
}

static uint32_t rd_u32le(const uint8_t *b) {
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static uint16_t rd_u16le(const uint8_t *b) {
    return (uint16_t)((uint16_t)b[0] | ((uint16_t)b[1] << 8));
}

static void bt5622_parse_status(char *txt) {
    char *p = txt;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        size_t ll = strlen(p);
        while (ll > 0u && p[ll - 1u] == '\r') p[--ll] = '\0';
        if (strncmp(p, "link ", 5) == 0) g.bt.p5622_link = atoi(p + 5);
        else if (strncmp(p, "stream ", 7) == 0) g.bt.p5622_stream = atoi(p + 7);
        else if (strncmp(p, "play ", 5) == 0) g.bt.p5622_play = atoi(p + 5);
        else if (strncmp(p, "pos ", 4) == 0) g.bt.p5622_pos_ms = (int32_t)strtol(p + 4, NULL, 10);
        else if (strncmp(p, "dur ", 4) == 0) g.bt.p5622_dur_ms = (int32_t)strtol(p + 4, NULL, 10);
        else if (strncmp(p, "name ", 5) == 0) snprintf(g.bt.p5622_name, sizeof(g.bt.p5622_name), "%s", p + 5);
        else if (strncmp(p, "title ", 6) == 0) snprintf(g.bt.p5622_title, sizeof(g.bt.p5622_title), "%s", p + 6);
        else if (strncmp(p, "artist ", 7) == 0) snprintf(g.bt.p5622_artist, sizeof(g.bt.p5622_artist), "%s", p + 7);
        if (!nl) break;
        p = nl + 1;
    }
}

static void bt5622_maintain(uint64_t now_ms) {
    const int need = (g.source_pref != SRC_WIFI && g.bt.bt_phone_conn && !g.bt.ms_active);
    if (!need) {
        if (g.bt.p5622_fd >= 0) bt5622_close();
        return;
    }
    if (g.bt.p5622_fd >= 0 || now_ms - g.bt.p5622_last_try_ms < 3000u) return;
    g.bt.p5622_last_try_ms = now_ms;

    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;
    set_nonblock(fd);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons((uint16_t)BT_PHONE_PORT);
    const int rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (rc == 0) {
        g.bt.p5622_fd = fd;
        g.bt.p5622_state = BT5622_OPEN;
        g.bt.p5622_rx_len = 0u;
        g.bt.p5622_skip_rem = 0u;
        ssize_t w;
        do {
            w = send(fd, "P\n", 2, MSG_NOSIGNAL);
        } while (w < 0 && errno == EINTR);
        (void)w;
    } else if (errno == EINPROGRESS) {
        g.bt.p5622_fd = fd;
        g.bt.p5622_state = BT5622_CONN;
        g.bt.p5622_rx_len = 0u;
        g.bt.p5622_skip_rem = 0u;
    } else {
        close(fd);
    }
}

static void bt5622_on_poll(short rev) {
    if (g.bt.p5622_fd < 0) return;
    if (rev & (POLLERR | POLLHUP | POLLNVAL)) {
        bt5622_close();
        return;
    }
    if (g.bt.p5622_state == BT5622_CONN && (rev & POLLOUT)) {
        int err = 0;
        socklen_t el = sizeof(err);
        if (getsockopt(g.bt.p5622_fd, SOL_SOCKET, SO_ERROR, &err, &el) != 0 || err != 0) {
            bt5622_close();
            return;
        }
        g.bt.p5622_state = BT5622_OPEN;
        ssize_t w;
        do {
            w = send(g.bt.p5622_fd, "P\n", 2, MSG_NOSIGNAL);
        } while (w < 0 && errno == EINTR);
        if (w != 2) {
            bt5622_close();
            return;
        }
    }
    if (g.bt.p5622_state != BT5622_OPEN || !(rev & POLLIN)) return;

    for (int iter = 0; iter < 16; iter++) {
        if (g.bt.p5622_skip_rem > 0u) {
            uint8_t drain[1024];
            size_t want = g.bt.p5622_skip_rem < sizeof(drain) ? (size_t)g.bt.p5622_skip_rem : sizeof(drain);
            ssize_t n = recv(g.bt.p5622_fd, drain, want, 0);
            if (n <= 0) {
                if (n == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) bt5622_close();
                return;
            }
            g.bt.p5622_skip_rem -= (uint32_t)n;
            continue;
        }
        if (g.bt.p5622_rx_len < sizeof(g.bt.p5622_rx)) {
            ssize_t n = recv(g.bt.p5622_fd, g.bt.p5622_rx + g.bt.p5622_rx_len,
                sizeof(g.bt.p5622_rx) - g.bt.p5622_rx_len, 0);
            if (n <= 0) {
                if (n == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) bt5622_close();
                return;
            }
            g.bt.p5622_rx_len += (size_t)n;
        }
        int progressed = 0;
        while (g.bt.p5622_rx_len >= 24u) {
            const uint32_t magic = rd_u32le(g.bt.p5622_rx);
            /* Official ph_hdr_t: uint32_t magic; uint16_t type, len; uint32_t seq, ts; uint64_t t_us; */
            const uint32_t ptype = rd_u16le(g.bt.p5622_rx + 4);
            const uint32_t plen = rd_u16le(g.bt.p5622_rx + 6);
            if (magic != BT_PH_MAGIC) {
                bt5622_close();
                return;
            }
            if (ptype == 2u && plen < 1024u) {
                if (g.bt.p5622_rx_len < 24u + plen) break;
                char sbuf[1024];
                memcpy(sbuf, g.bt.p5622_rx + 24u, plen);
                sbuf[plen] = '\0';
                bt5622_parse_status(sbuf);
                const size_t rem = g.bt.p5622_rx_len - (24u + plen);
                if (rem > 0u) memmove(g.bt.p5622_rx, g.bt.p5622_rx + 24u + plen, rem);
                g.bt.p5622_rx_len = rem;
                progressed = 1;
            } else {
                const size_t avail = g.bt.p5622_rx_len - 24u;
                if (avail >= plen) {
                    const size_t rem = avail - plen;
                    if (rem > 0u) memmove(g.bt.p5622_rx, g.bt.p5622_rx + 24u + plen, rem);
                    g.bt.p5622_rx_len = rem;
                } else {
                    g.bt.p5622_skip_rem = plen - (uint32_t)avail;
                    g.bt.p5622_rx_len = 0u;
                }
                progressed = 1;
            }
        }
        if (!progressed && g.bt.p5622_skip_rem == 0u) break;
    }
}

static const char *find_last_str(const char *hay, const char *needle) {
    const size_t nlen = strlen(needle);
    if (!hay || !nlen) return NULL;
    const char *last = NULL, *p = hay;
    while ((p = strstr(p, needle)) != NULL) {
        last = p;
        p += nlen;
    }
    return last;
}

static void strip_dup_prefix(const char *hdr, char *lyric, size_t cap) {
    if (!hdr || !hdr[0] || !lyric || !lyric[0]) return;
    /* Try matching full hdr, or the first/second segment split by " · " */
    char segs[3][128];
    int nseg = 0;
    snprintf(segs[nseg++], sizeof(segs[0]), "%s", hdr);
    const char *dot = strstr(hdr, " · ");
    if (dot && dot > hdr) {
        size_t l1 = (size_t)(dot - hdr);
        if (l1 >= sizeof(segs[0])) l1 = sizeof(segs[0]) - 1u;
        memcpy(segs[nseg], hdr, l1);
        segs[nseg][l1] = '\0';
        nseg++;
        if (dot[4]) snprintf(segs[nseg++], sizeof(segs[0]), "%s", dot + 4);
    }
    for (int i = 0; i < nseg; i++) {
        const size_t slen = strlen(segs[i]);
        if (slen == 0u || strncmp(lyric, segs[i], slen) != 0) continue;
        const char *rest = lyric + slen;
        if (strncmp(rest, " - ", 3) == 0) rest += 3;
        else if (strncmp(rest, " — ", 5) == 0) rest += 5;
        else if (strncmp(rest, ": ", 2) == 0) rest += 2;
        else if (strncmp(rest, "：", 3) == 0) rest += 3;
        else if (*rest == '-' || *rest == ':') rest += 1;
        else continue;
        while (*rest == ' ') rest++;
        if (*rest) {
            char tmp[256];
            snprintf(tmp, sizeof(tmp), "%s", rest);
            snprintf(lyric, cap, "%s", tmp);
            return;
        }
    }
}

static int bt_is_word_byte(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

static int bt_token_ieq(const char *tok, size_t len, const char *lit) {
    const size_t ll = strlen(lit);
    if (len != ll) return 0;
    for (size_t i = 0; i < len; i++) {
        if (tolower((unsigned char)tok[i]) != tolower((unsigned char)lit[i])) return 0;
    }
    return 1;
}

static int bt_token_iprefix(const char *tok, size_t len, const char *lit) {
    const size_t ll = strlen(lit);
    if (len < ll) return 0;
    for (size_t i = 0; i < ll; i++) {
        if (tolower((unsigned char)tok[i]) != tolower((unsigned char)lit[i])) return 0;
    }
    return 1;
}

/* Version markers are matched per word/token, case-insensitive: the text is split into ASCII
 * alphanumeric runs on whitespace, brackets, punctuation and non-ASCII bytes. A token counts
 * when it is exactly live / remix / mix / edit / ver / version, or starts with remaster /
 * remix (Remastered, Remastering, Remixes, ...). Plain substring matching would misread
 * Every / Alive / Never / Forever / Mixed / Credit / Deliver as version tags.
 * Handles "Live," "Live)" "(Live)" "（Live）" "Live版" etc. because those separators end the token. */
static int bt_has_version_tag(const char *s) {
    if (!s) return 0;
    const char *p = s;
    while (*p) {
        if (!bt_is_word_byte(*p)) { p++; continue; }
        const char *t0 = p;
        while (bt_is_word_byte(*p)) p++;
        const size_t tl = (size_t)(p - t0);
        if (bt_token_ieq(t0, tl, "live") || bt_token_ieq(t0, tl, "remix") ||
            bt_token_ieq(t0, tl, "mix") || bt_token_ieq(t0, tl, "edit") ||
            bt_token_ieq(t0, tl, "ver") || bt_token_ieq(t0, tl, "version") ||
            bt_token_iprefix(t0, tl, "remaster") || bt_token_iprefix(t0, tl, "remix")) {
            return 1;
        }
    }
    return 0;
}

static void format_bt_hdr_lyric(const char *raw_t, char *t1, size_t c1, char *t2, size_t c2) {
    if (!raw_t) raw_t = "";
    const char *sep1 = strstr(raw_t, " - ");
    if (!sep1 || sep1 == raw_t || !sep1[3]) {
        snprintf(t1, c1, "Bluetooth");
        snprintf(t2, c2, "%s", raw_t[0] ? raw_t : "Bluetooth Audio");
        return;
    }

    int nsep = 0;
    for (const char *p = raw_t; (p = strstr(p, " - ")) != NULL; p += 3) nsep++;

    if (nsep == 1) {
        /* "Artist - Song": a single separator is a plain header / lyric split. */
        size_t l1 = (size_t)(sep1 - raw_t);
        if (l1 >= c1) l1 = c1 - 1u;
        memcpy(t1, raw_t, l1);
        t1[l1] = '\0';
        snprintf(t2, c2, "%s", sep1 + 3);
        strip_dup_prefix(t1, t2, c2);
        return;
    }

    /* Several " - ": three parts are the car-lyric shape "Artist - Song - lyric" and merge
     * their first two parts into the header line with the third as the lyric line.
     * When the third part is recognized as a version tag (word-token match, regardless of
     * Chinese/kana in the first two parts) the string is an ordinary title with a version
     * suffix: keep the song name whole and split at the first " - " into t1 = Artist,
     * t2 = Song - .... A third part that merely repeats p1 or p2 is never a lyric line,
     * whether or not it looks like a version word ("Singer - Song - Singer",
     * "Live - Song - Live"): that also splits at the first " - ".
     * Four or more parts always split at the first " - ". */
    const char *last_sep = find_last_str(raw_t, " - ");
    int car_lyric = 0;
    if (nsep == 2 && last_sep && last_sep > sep1 && last_sep[3]) {
        char p1[128], p2[128];
        size_t n1 = (size_t)(sep1 - raw_t);
        size_t n2 = (size_t)(last_sep - (sep1 + 3));
        if (n1 >= sizeof(p1)) n1 = sizeof(p1) - 1u;
        if (n2 >= sizeof(p2)) n2 = sizeof(p2) - 1u;
        memcpy(p1, raw_t, n1);
        p1[n1] = '\0';
        memcpy(p2, sep1 + 3, n2);
        p2[n2] = '\0';
        const char *p3 = last_sep + 3;
        const int repeated_name = (strcasecmp(p3, p1) == 0 || strcasecmp(p3, p2) == 0);
        if (!repeated_name && !bt_has_version_tag(p3)) {
            car_lyric = 1;
            if (strcmp(p1, p2) == 0) snprintf(t1, c1, "%s", p1);
            else snprintf(t1, c1, "%s · %s", p1, p2);
            snprintf(t2, c2, "%s", p3);
        }
    }
    if (!car_lyric) {
        size_t l1 = (size_t)(sep1 - raw_t);
        if (l1 >= c1) l1 = c1 - 1u;
        memcpy(t1, raw_t, l1);
        t1[l1] = '\0';
        snprintf(t2, c2, "%s", sep1 + 3);
    }
    strip_dup_prefix(t1, t2, c2);
}

static void sync_bt_display(uint64_t now_ms) {
    char t1[256] = {0}, t2[256] = {0}, t3[256] = {0}, src[16] = {0};
    int has = 0, play = 0;
    uint32_t pos = 0u, dur = 0u;

    if (g.bt.ms_active) {
        has = 1;
        play = (g.bt.ms_state == 1);
        pos = (g.bt.ms_pos_s > 0) ? (uint32_t)g.bt.ms_pos_s * 1000u : 0u;
        dur = (g.bt.ms_dur_s > 0) ? (uint32_t)g.bt.ms_dur_s * 1000u : 0u;
        snprintf(src, sizeof(src), "%s", g.bt.ms_source[0] ? g.bt.ms_source : "bt");
        if (strcmp(src, "bt") == 0) {
            const int is_dev_name = (g.bt.bt_dev_name[0] && strcmp(g.bt.ms_raw_title, g.bt.bt_dev_name) == 0);
            const char *raw_t = is_dev_name ? "" : g.bt.ms_raw_title;
            format_bt_hdr_lyric(raw_t, t1, sizeof(t1), t2, sizeof(t2));
            t3[0] = '\0';
            g.bt.has_cover = 0;
        } else if (strcmp(src, "goggles") == 0) {
            const int sd_changed = sd_media_load_track(g.bt.ms_raw_title);
            g.bt.has_cover = g_sd.has_cover ? 1 : 0;
            if (sd_changed && g_sd.has_cover) {
                g.bt.ambient_col = compute_cover_ambient(g_sd.cover_rgb565);
                if (g.active_mode == ACTIVE_BT) {
                    rebuild_card_bg();
                    g.dirty_full = 1;
                }
            }

            const char *song_nm = g_sd.id3_title[0] ? g_sd.id3_title
                : (g.bt.ms_raw_title[0] ? g.bt.ms_raw_title : "SD Music");
            const int same_sd = (!sd_changed && g.active_mode == ACTIVE_BT &&
                g.bt.ms_index == g.bt.last_synced_index &&
                strcmp(g.bt.ms_raw_title, g.bt.last_synced_raw) == 0);
            uint32_t eff_pos = pos;
            if (same_sd && play) {
                if (g.pos_ms >= pos) eff_pos = (g.pos_ms <= pos + 1300u) ? g.pos_ms : (pos + 1300u);
                else if ((pos - g.pos_ms) < 1500u) eff_pos = pos + 50u;
            }
            const uint32_t lrc_pos = play ? (eff_pos + SD_LRC_LEAD_MS) : eff_pos;
            const char *cur_lrc = NULL, *nxt_lrc = NULL;
            if (sd_media_pick_lyric(lrc_pos, &cur_lrc, &nxt_lrc)) {
                if (g_sd.id3_artist[0]) snprintf(t1, sizeof(t1), "%s · %s", song_nm, g_sd.id3_artist);
                else snprintf(t1, sizeof(t1), "%s", song_nm);
                snprintf(t2, sizeof(t2), "%s", cur_lrc ? cur_lrc : "");
                snprintf(t3, sizeof(t3), "%s", nxt_lrc ? nxt_lrc : "");
            } else {
                if (g_sd.id3_artist[0]) snprintf(t1, sizeof(t1), "%s", g_sd.id3_artist);
                else if (g.bt.ms_count > 0) snprintf(t1, sizeof(t1), "SD Music · %d/%d", g.bt.ms_index, g.bt.ms_count);
                else snprintf(t1, sizeof(t1), "SD Music");
                snprintf(t2, sizeof(t2), "%s", song_nm);
                snprintf(t3, sizeof(t3), "%s", g.bt.ms_shuffle ? "Shuffle" : "");
            }
        } else {
            /* "phone": the app's stream. Never scan the SD card for it. */
            g.bt.has_cover = 0;
            snprintf(t1, sizeof(t1), "Phone");
            snprintf(t2, sizeof(t2), "%s", g.bt.ms_raw_title[0] ? g.bt.ms_raw_title : "Phone Audio");
            t3[0] = '\0';
        }
    } else if (g.bt.p5622_state == BT5622_OPEN &&
               (g.bt.p5622_link || g.bt.p5622_stream || g.bt.p5622_play == 1 || g.bt.p5622_title[0])) {
        has = 1;
        g.bt.has_cover = 0;
        play = (g.bt.p5622_play == 1 || (g.bt.p5622_play < 0 && g.bt.p5622_stream));
        pos = (g.bt.p5622_pos_ms > 0) ? (uint32_t)g.bt.p5622_pos_ms : 0u;
        dur = (g.bt.p5622_dur_ms > 0) ? (uint32_t)g.bt.p5622_dur_ms : 0u;
        snprintf(src, sizeof(src), "bt");
        /* 5622 already gives artist and title as separate fields (title is the raw AVRCP song
         * title): t1 is always the artist. Split the title only when it carries the car-lyric
         * form (two or more " - ", handled by format_bt_hdr_lyric into t2 / t3) or when a
         * single " - " is just a repeated artist prefix ("Artist - Song" with the same artist
         * field, which keeps only the song part). Any other single " - " (e.g. "晴天 - Live",
         * "Love - Acoustic") keeps the whole title in t2. */
        snprintf(t1, sizeof(t1), "%s", g.bt.p5622_artist[0] ? g.bt.p5622_artist : "Bluetooth");
        if (g.bt.p5622_title[0]) {
            const char *tsep = strstr(g.bt.p5622_title, " - ");
            if (tsep && tsep > g.bt.p5622_title && tsep[3]) {
                int nsep_t = 0;
                for (const char *p = g.bt.p5622_title; (p = strstr(p, " - ")) != NULL; p += 3) nsep_t++;
                if (nsep_t >= 2) {
                    format_bt_hdr_lyric(g.bt.p5622_title, t2, sizeof(t2), t3, sizeof(t3));
                } else if (g.bt.p5622_artist[0] &&
                           strlen(g.bt.p5622_artist) == (size_t)(tsep - g.bt.p5622_title) &&
                           strncasecmp(g.bt.p5622_title, g.bt.p5622_artist, (size_t)(tsep - g.bt.p5622_title)) == 0) {
                    /* "Artist - Song" with the artist repeated in the title: keep only the song part */
                    char hdummy[256];
                    format_bt_hdr_lyric(g.bt.p5622_title, hdummy, sizeof(hdummy), t2, sizeof(t2));
                } else {
                    snprintf(t2, sizeof(t2), "%s", g.bt.p5622_title);
                }
            } else {
                snprintf(t2, sizeof(t2), "%s", g.bt.p5622_title);
            }
        } else {
            snprintf(t2, sizeof(t2), "Bluetooth Audio");
        }
    } else if (g.bt.bt_phone_conn && (g.bt.bt_stream || g.bt.bt_play == 1)) {
        has = 1;
        g.bt.has_cover = 0;
        play = (g.bt.bt_play == 1 || g.bt.bt_stream);
        snprintf(src, sizeof(src), "bt");
        snprintf(t1, sizeof(t1), "Bluetooth");
        snprintf(t2, sizeof(t2), "%s", play ? "Playing" : "Paused");
        t3[0] = '\0';
    } else {
        g.bt.has_cover = 0;
    }

    g.bt.has_track = has;
    g.bt.playing = play;
    g.bt.pos_ms = pos;
    g.bt.dur_ms = dur;
    g.bt.last_pos_mono_ms = now_ms;
    snprintf(g.bt.source, sizeof(g.bt.source), "%s", src);
    snprintf(g.bt.title, sizeof(g.bt.title), "%s", t1);
    snprintf(g.bt.lyric, sizeof(g.bt.lyric), "%s", t2);
    snprintf(g.bt.next_lyric, sizeof(g.bt.next_lyric), "%s", t3);

    if (has && (!g.bt.mask_valid ||
        g.bt.mask_cover_on != g.bt.has_cover || g.bt.mask_clock_on != g.clock_on ||
        strcmp(g.bt.mask_title, g.bt.title) != 0 ||
        strcmp(g.bt.mask_lyric, g.bt.lyric) != 0 ||
        strcmp(g.bt.mask_next, g.bt.next_lyric) != 0)) {
        rasterize_bt_mask();
        if (g.active_mode == ACTIVE_BT) g.dirty_text = 1;
    }
}

static void arbitrate_active_mode(uint64_t now_ms) {
    int want = ACTIVE_IDLE;
    const int wifi_recent = (g.wifi.has_track && g.wifi.last_push_ms > 0u && (now_ms - g.wifi.last_push_ms) <= 10000u);

    if (g.source_pref == SRC_WIFI) {
        want = g.wifi.has_track ? ACTIVE_WIFI : ACTIVE_IDLE;
    } else if (g.source_pref == SRC_BLUETOOTH) {
        want = g.bt.has_track ? ACTIVE_BT : ACTIVE_IDLE;
    } else {
        if (wifi_recent && g.wifi.playing) want = ACTIVE_WIFI;
        else if (wifi_recent && !(g.bt.has_track && g.bt.playing)) want = ACTIVE_WIFI;
        else if (g.bt.has_track && g.bt.playing) want = ACTIVE_BT;
        else if (g.wifi.has_track) want = ACTIVE_WIFI;
        else if (g.bt.has_track) want = ACTIVE_BT;
    }

    const int mode_chg = (want != g.active_mode);
    const int prev_track = g.has_track;
    const int prev_play = g.playing;
    const int prev_cov = g.has_cover;
    const uint32_t prev_pos_s = g.pos_ms / 1000u;
    const uint32_t prev_dur_s = g.dur_ms / 1000u;

    g.active_mode = want;
    if (want == ACTIVE_WIFI) {
        g.has_track = g.wifi.has_track;
        g.playing = g.wifi.playing;
        g.dur_ms = g.wifi.dur_ms;
        /* Adopt the page's position only on a mode switch, the first sync, a POST /api/state
         * that actually carried pos_ms (pos_dirty), or when the page is more than 1.5 s ahead
         * of the local clock. A repeated / stale page position never pulls the local clock
         * back: the anchor is always now_ms, so a stalled page or a buffering track cannot
         * make the progress bar / lyrics jump backwards. */
        if (mode_chg || !g.wifi.pos_synced || g.wifi.pos_dirty || (g.wifi.pos_ms > g.pos_ms + 1500u)) {
            g.pos_ms = g.wifi.pos_ms;
            g.last_pos_mono_ms = now_ms;
            g.wifi.last_synced_pos_ms = g.wifi.pos_ms;
            g.wifi.pos_synced = 1;
            g.wifi.pos_dirty = 0;
        }
        g.has_cover = g.wifi.has_cover;
        g.cover_on = g.has_cover;
        if (g.has_cover && g.loaded_cover_src != 1) {
            memcpy(cover_rgb565, wifi_cover_rgb565, COVER_BYTES);
            decode_cover_argb();
            g.loaded_cover_src = 1;
        }
        g.use_mask = g.wifi.use_mask;
        g.mask_has_ink = g.wifi.mask_has_ink;
        snprintf(g.title, sizeof(g.title), "%s", g.wifi.title);
        snprintf(g.lyric, sizeof(g.lyric), "%s", g.wifi.lyric);
        snprintf(g.next_lyric, sizeof(g.next_lyric), "%s", g.wifi.next_lyric);
    } else if (want == ACTIVE_BT) {
        const int txt_chg = (strcmp(g.title, g.bt.title) != 0 ||
            strcmp(g.lyric, g.bt.lyric) != 0 || strcmp(g.next_lyric, g.bt.next_lyric) != 0);
        g.has_track = g.bt.has_track;
        g.playing = g.bt.playing;
        const int is_sd_goggles = (g.bt.ms_active && strcmp(g.bt.source, "goggles") == 0);
        if (is_sd_goggles) {
            const int sd_track_chg = mode_chg ||
                (g.bt.ms_index != g.bt.last_synced_index) ||
                (strcmp(g.bt.ms_raw_title, g.bt.last_synced_raw) != 0);
            if (sd_track_chg || !g.bt.playing) {
                g.pos_ms = g.bt.pos_ms;
                g.last_pos_mono_ms = now_ms;
            } else {
                if (g.bt.pos_ms != g.bt.last_synced_pos_ms) {
                    if (g.bt.pos_ms == g.bt.last_synced_pos_ms + 1000u) {
                        /* Normal 1 s integer tick: pull UP if behind, only pull back if >350 ms ahead */
                        if (g.pos_ms < g.bt.pos_ms + 50u) {
                            g.pos_ms = g.bt.pos_ms + 50u;
                            g.last_pos_mono_ms = now_ms;
                        } else if (g.pos_ms > g.bt.pos_ms + 350u) {
                            g.pos_ms = g.bt.pos_ms + 100u;
                            g.last_pos_mono_ms = now_ms;
                        }
                    } else {
                        /* Seek or restart: hard snap */
                        g.pos_ms = g.bt.pos_ms + 50u;
                        g.last_pos_mono_ms = now_ms;
                    }
                } else if (g.pos_ms > g.bt.pos_ms + 1300u) {
                    /* Audio stalled: clamp runaway interpolation */
                    g.pos_ms = g.bt.pos_ms + 1300u;
                    g.last_pos_mono_ms = now_ms;
                }
            }
            g.bt.last_synced_pos_ms = g.bt.pos_ms;
            g.bt.last_synced_index = g.bt.ms_index;
            snprintf(g.bt.last_synced_raw, sizeof(g.bt.last_synced_raw), "%s", g.bt.ms_raw_title);
        } else if (mode_chg || g.bt.pos_ms != g.bt.last_synced_pos_ms ||
            (g.pos_ms > g.bt.pos_ms + 1500u) || (g.bt.pos_ms > g.pos_ms + 1500u)) {
            g.pos_ms = g.bt.pos_ms;
            g.last_pos_mono_ms = now_ms;
            g.bt.last_synced_pos_ms = g.bt.pos_ms;
        }
        g.dur_ms = g.bt.dur_ms;
        g.has_cover = g.bt.has_cover;
        g.cover_on = g.has_cover;
        if (g.has_cover && (g.loaded_cover_src != 2 || strcmp(g.loaded_cover_key, g_sd.last_key) != 0)) {
            memcpy(cover_rgb565, g_sd.cover_rgb565, COVER_BYTES);
            decode_cover_argb();
            g.loaded_cover_src = 2;
            snprintf(g.loaded_cover_key, sizeof(g.loaded_cover_key), "%s", g_sd.last_key);
        }
        g.use_mask = g.hcf_ok ? 1 : 0;
        g.mask_has_ink = g.bt.mask_has_ink;
        snprintf(g.title, sizeof(g.title), "%s", g.bt.title);
        snprintf(g.lyric, sizeof(g.lyric), "%s", g.bt.lyric);
        snprintf(g.next_lyric, sizeof(g.next_lyric), "%s", g.bt.next_lyric);
        if (txt_chg && !mode_chg) {
            g.dirty_text = 1;
        }
    } else {
        g.has_track = 0;
        g.playing = 0;
        g.pos_ms = 0u;
        g.dur_ms = 0u;
        g.has_cover = 0;
        g.cover_on = 0;
    }

    if (g.playing && !prev_play) g.last_pos_mono_ms = now_ms; /* resume: never count the paused time as elapsed */

    if (mode_chg || g.has_track != prev_track || g.has_cover != prev_cov) {
        rebuild_card_bg();
        g.dirty_full = 1;
    }
    if (g.playing != prev_play) {
        g.dirty_cover = 1;
        g.dirty_bar = 1;
        g.next_eq_ms = g.playing ? (now_ms + 250u) : 0u; /* 250ms playback tick: independent of Motion */
    } else if ((g.pos_ms / 1000u) != prev_pos_s || (g.dur_ms / 1000u) != prev_dur_s) {
        g.dirty_bar = 1;
    }
}

/* ---- Unified Action Trigger & Passive cyttsp5_mt Desktop Double-Tap ---- */
static void trigger_action(const char *act, uint64_t now_ms) {
    if (strcmp(act, "play_pause") != 0 && strcmp(act, "next") != 0 && strcmp(act, "prev") != 0) return;
    g.last_activity_ms = now_ms;
    if (++g.cmd_seq == 0u) g.cmd_seq = 1u;
    snprintf(g.last_cmd, sizeof(g.last_cmd), "%s", act);

    if (g.active_mode == ACTIVE_BT) {
        const char *mcmd = (strcmp(act, "play_pause") == 0) ? "toggle" : act;
        if (g.bt.ms_active) {
            write_music_cmd(mcmd);
        } else if (g.bt.p5622_state == BT5622_OPEN) {
            const char *pcmd = (strcmp(act, "play_pause") == 0) ? (g.playing ? "pause" : "play") : act;
            send_5622_cmd(pcmd);
        }
    }

    if (strcmp(act, "play_pause") == 0 && g.has_track) {
        g.playing = !g.playing;
        if (g.active_mode == ACTIVE_WIFI) g.wifi.playing = g.playing;
        else if (g.active_mode == ACTIVE_BT) g.bt.playing = g.playing;
        g.last_pos_mono_ms = now_ms;
        g.next_eq_ms = g.playing ? (now_ms + 250u) : 0u; /* 250ms playback tick: independent of Motion */
        g.dirty_cover = 1;
        g.dirty_bar = 1;
    }
}

static int is_flight_active(void);

static int tap_menu_is_open(void) {
    char m[32] = {0};
    if (hm_gui("menu", m, sizeof(m)) && m[0] && m[0] != '0') return 1;
    if (access(MODS_SCREEN_PATH, F_OK) == 0) return 1;
    return 0;
}

static void tap_expire_drawers(uint64_t now_ms) {
    if (g.tap.drawer_state == -1 && g.tap.bottom_until_ms > 0u && now_ms >= g.tap.bottom_until_ms) {
        g.tap.drawer_state = 0;
        g.tap.bottom_until_ms = 0u;
    }
    if (g.tap.drawer_state == 1 && g.tap.swipe_hide_until_ms > 0u && now_ms >= g.tap.swipe_hide_until_ms) {
        g.tap.drawer_state = 0;
        g.tap.swipe_hide_until_ms = 0u;
    }
}

static int tap_is_desktop_allowed(void) {
    tap_expire_drawers(mono_ms());
    if (g.hidden || g.idle_hidden || g.flight_minimal || is_flight_active() || !g.has_track ||
        g.tap.swipe_hide_until_ms > 0u || g.tap.drawer_state != 0) return 0;
    if (tap_menu_is_open()) return 0;
    return 1;
}

static void tap_close(void) {
    if (g.tap.fd >= 0) close(g.tap.fd);
    g.tap.fd = -1;
    g.tap.active_n = 0;
    g.tap.gesture_valid = 0;
    g.tap.swipe_active = 0;
    g.tap.swipe_from_desktop = 0;
    g.tap.swipe_consumed = 0;
    g.tap.drawer_state = 0;
    g.tap.bottom_until_ms = 0u;
    g.tap.two_finger_back = 0;
    g.tap.two_finger_ms = 0u;
    g.tap.tap_count = 0;
    g.tap.pending_dbltap = 0;
}

static void tap_sync_slots(void) {
    for (int i = 0; i < TAP_MAX_SLOTS; i++) g.tap.id[i] = -1;
    g.tap.cur_slot = 0;
    g.tap.active_n = 0;
    if (g.tap.fd < 0) return;
    struct input_absinfo ai;
    if (ioctl(g.tap.fd, EVIOCGABS(ABS_MT_SLOT), &ai) == 0) {
        if (ai.value >= 0 && ai.value < TAP_MAX_SLOTS) g.tap.cur_slot = ai.value;
    }
    if (ioctl(g.tap.fd, EVIOCGABS(ABS_MT_POSITION_X), &ai) == 0 && ai.maximum > ai.minimum) {
        g.tap.xspan = ai.maximum - ai.minimum;
    }
    if (ioctl(g.tap.fd, EVIOCGABS(ABS_MT_POSITION_Y), &ai) == 0 && ai.maximum > ai.minimum) {
        g.tap.yspan = ai.maximum - ai.minimum;
    }
#ifdef EVIOCGMTSLOTS
    struct {
        uint32_t code;
        int32_t values[TAP_MAX_SLOTS];
    } req;
    memset(&req, 0, sizeof(req));
    req.code = ABS_MT_TRACKING_ID;
    if (ioctl(g.tap.fd, EVIOCGMTSLOTS(sizeof(req)), &req) == 0) {
        for (int i = 0; i < TAP_MAX_SLOTS; i++) {
            g.tap.id[i] = req.values[i];
            if (g.tap.id[i] >= 0) g.tap.active_n++;
        }
    }
    memset(&req, 0, sizeof(req));
    req.code = ABS_MT_POSITION_X;
    if (ioctl(g.tap.fd, EVIOCGMTSLOTS(sizeof(req)), &req) == 0) {
        for (int i = 0; i < TAP_MAX_SLOTS; i++) g.tap.x[i] = req.values[i];
    }
    memset(&req, 0, sizeof(req));
    req.code = ABS_MT_POSITION_Y;
    if (ioctl(g.tap.fd, EVIOCGMTSLOTS(sizeof(req)), &req) == 0) {
        for (int i = 0; i < TAP_MAX_SLOTS; i++) g.tap.y[i] = req.values[i];
    }
#endif
}

static void tap_open(uint64_t now_ms) {
    if (g.tap.fd >= 0) return;
    if (g.tap.last_scan_ms != 0u && now_ms - g.tap.last_scan_ms < 5000u) return;
    g.tap.last_scan_ms = now_ms;

    for (int i = 0; i < 32; i++) {
        char spath[64], name[64];
        snprintf(spath, sizeof(spath), "/sys/class/input/event%d/device/name", i);
        const int nfd = open(spath, O_RDONLY | O_CLOEXEC);
        if (nfd < 0) continue;
        ssize_t n;
        do {
            n = read(nfd, name, sizeof(name) - 1u);
        } while (n < 0 && errno == EINTR);
        close(nfd);
        if (n <= 0) continue;
        name[n] = '\0';
        for (ssize_t j = n - 1; j >= 0 && (name[j] == '\n' || name[j] == '\r' || name[j] == ' '); j--) {
            name[j] = '\0';
        }
        if (strcmp(name, "cyttsp5_mt") == 0) {
            char dpath[32];
            snprintf(dpath, sizeof(dpath), "/dev/input/event%d", i);
            const int fd = open(dpath, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd >= 0) {
                g.tap.fd = fd;
                g.tap.gesture_valid = 0;
                g.tap.swipe_active = 0;
                g.tap.swipe_from_desktop = 0;
                g.tap.swipe_consumed = 0;
                g.tap.drawer_state = 0;
                g.tap.bottom_until_ms = 0u;
                g.tap.two_finger_back = 0;
                g.tap.two_finger_ms = 0u;
                g.tap.tap_count = 0;
                g.tap.pending_dbltap = 0;
                tap_sync_slots();
                return;
            }
        }
    }
}

static void tap_process(uint64_t now_ms) {
    if (g.tap.fd < 0) return;
    struct input_event evs[32];
    for (int iter = 0; iter < 8; iter++) {
        const ssize_t r = read(g.tap.fd, evs, sizeof(evs));
        if (r < 0 && errno == EINTR) continue;
        if (r < (ssize_t)sizeof(struct input_event)) {
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) tap_close();
            return;
        }
        g.last_activity_ms = now_ms;   /* any touchpad event wakes the card */
        const size_t cnt = (size_t)r / sizeof(struct input_event);
        for (size_t i = 0; i < cnt; i++) {
            const struct input_event *ev = &evs[i];
            if (ev->type == EV_ABS) {
                if (ev->code == ABS_MT_SLOT) {
                    int s = ev->value;
                    if (s < 0) s = 0;
                    if (s >= TAP_MAX_SLOTS) s = TAP_MAX_SLOTS - 1;
                    g.tap.cur_slot = s;
                } else if (ev->code == ABS_MT_TRACKING_ID) {
                    g.tap.id[g.tap.cur_slot] = ev->value;
                } else if (ev->code == ABS_MT_POSITION_X) {
                    g.tap.x[g.tap.cur_slot] = ev->value;
                } else if (ev->code == ABS_MT_POSITION_Y) {
                    g.tap.y[g.tap.cur_slot] = ev->value;
                }
            } else if (ev->type == EV_SYN && ev->code == SYN_DROPPED) {
                tap_sync_slots();
                g.tap.gesture_valid = 0;
                g.tap.swipe_active = 0;
                g.tap.swipe_from_desktop = 0;
                g.tap.swipe_consumed = 0;
                g.tap.drawer_state = 0;
                g.tap.bottom_until_ms = 0u;
                g.tap.two_finger_back = 0;
                g.tap.two_finger_ms = 0u;
                g.tap.tap_count = 0;
                g.tap.pending_dbltap = 0;
            } else if (ev->type == EV_SYN && ev->code == SYN_REPORT) {
                int n = 0, fs = -1;
                for (int s = 0; s < TAP_MAX_SLOTS; s++) {
                    if (g.tap.id[s] >= 0) {
                        if (fs < 0) fs = s;
                        n++;
                    }
                }
                const int prev_n = g.tap.active_n;
                int32_t max_dx = g.tap.xspan > 0 ? g.tap.xspan / 8 : 64;
                int32_t max_dy = g.tap.yspan > 0 ? g.tap.yspan / 8 : 64;
                if (max_dx < 32) max_dx = 32;
                if (max_dy < 32) max_dy = 32;

                if (prev_n == 0 && n == 1) {
                    g.tap.two_finger_back = 0;
                    tap_expire_drawers(now_ms);
                    g.tap.swipe_active = 1;
                    g.tap.swipe_from_desktop = !tap_menu_is_open();
                    g.tap.swipe_consumed = 0;
                    g.tap.gesture_slot = fs;
                    g.tap.down_x = g.tap.last_x = g.tap.x[fs];
                    g.tap.down_y = g.tap.last_y = g.tap.y[fs];
                    g.tap.down_ms = now_ms;
                    if (g.tap.pending_dbltap) {
                        g.tap.pending_dbltap = 0;
                        if (now_ms >= g.tap.cooldown_until_ms && tap_is_desktop_allowed() && g.tap.tap_count == 2) {
                            g.tap.gesture_valid = 1;
                        } else {
                            g.tap.tap_count = 0;
                            g.tap.gesture_valid = 0;
                        }
                    } else if (now_ms < g.tap.cooldown_until_ms || !tap_is_desktop_allowed()) {
                        g.tap.gesture_valid = 0;
                        g.tap.tap_count = 0;
                    } else {
                        if (g.tap.tap_count > 0 && (now_ms - g.tap.last_up_ms) > TAP_GAP_MAX_MS) {
                            g.tap.tap_count = 0;
                        }
                        g.tap.gesture_valid = 1;
                    }
                } else if (n > 1) {
                    g.tap.swipe_active = 0;
                    g.tap.swipe_from_desktop = 0;
                    g.tap.swipe_consumed = 0;
                    g.tap.gesture_valid = 0;
                    g.tap.tap_count = 0;
                    g.tap.pending_dbltap = 0;
                    if (n == 2 && prev_n < 2 && (g.tap.drawer_state != 0 || g.tap.swipe_hide_until_ms > 0u)) {
                        g.tap.two_finger_back = 1;
                        g.tap.two_finger_ms = now_ms;
                    } else if (n > 2) {
                        g.tap.two_finger_back = 0;
                    }
                } else if (n == 1 && prev_n == 1) {
                    if (g.tap.swipe_active && !g.tap.swipe_consumed && fs == g.tap.gesture_slot) {
                        g.tap.last_x = g.tap.x[fs];
                        g.tap.last_y = g.tap.y[fs];
                        const int32_t sdx = g.tap.last_x - g.tap.down_x;
                        const int32_t sdy = g.tap.last_y - g.tap.down_y;
                        const int32_t adx = sdx < 0 ? -sdx : sdx;
                        const int32_t ady = sdy < 0 ? -sdy : sdy;
                        if (g.tap.drawer_state == -1 && now_ms >= g.tap.bottom_until_ms) {
                            g.tap.drawer_state = 0;
                            g.tap.bottom_until_ms = 0u;
                        }
                        if (g.tap.drawer_state == 1 && g.tap.swipe_hide_until_ms == 0u) {
                            g.tap.drawer_state = 0;
                        }
                        if (ady > adx && !g.flight_minimal && !is_flight_active()) {
                            if (sdy > 200) {
                                if (g.tap.drawer_state == -1) {
                                    /* Closing DJI's bottom bar: consume gesture, keep overlay visible */
                                    g.tap.drawer_state = 0;
                                    g.tap.bottom_until_ms = 0u;
                                    g.tap.swipe_consumed = 1;
                                } else if (g.tap.swipe_from_desktop && sdy > 240) {
                                    /* Opening DJI's top bar from pure desktop: yield for 8 s */
                                    g.tap.drawer_state = 1;
                                    g.tap.swipe_hide_until_ms = now_ms + 8000u;
                                    g.tap.swipe_consumed = 1;
                                }
                            } else if (sdy < -150) {
                                if (g.tap.swipe_hide_until_ms > 0u || g.tap.drawer_state == 1) {
                                    /* Closing DJI's top bar: restore overlay immediately */
                                    g.tap.swipe_hide_until_ms = 0u;
                                    g.tap.drawer_state = 0;
                                    g.tap.swipe_consumed = 1;
                                } else if (g.tap.swipe_from_desktop && sdy < -200) {
                                    /* Opening DJI's bottom bar from desktop: track state, stay visible */
                                    g.tap.drawer_state = -1;
                                    g.tap.bottom_until_ms = now_ms + 15000u;
                                    g.tap.swipe_consumed = 1;
                                }
                            }
                        }
                    }
                    if (g.tap.gesture_valid) {
                        int32_t dx = g.tap.x[fs] - g.tap.down_x;
                        int32_t dy = g.tap.y[fs] - g.tap.down_y;
                        if (dx < 0) dx = -dx;
                        if (dy < 0) dy = -dy;
                        if (fs != g.tap.gesture_slot || dx > max_dx || dy > max_dy) {
                            g.tap.gesture_valid = 0;
                            g.tap.tap_count = 0;
                        }
                    }
                } else if (prev_n >= 1 && n == 0) {
                    if (g.tap.two_finger_back) {
                        const int short_two = (now_ms >= g.tap.two_finger_ms && (now_ms - g.tap.two_finger_ms) <= 600u);
                        g.tap.two_finger_back = 0;
                        if (short_two) {
                            g.tap.swipe_hide_until_ms = 0u;
                            g.tap.drawer_state = 0;
                            g.tap.bottom_until_ms = 0u;
                        }
                    }
                    if (g.tap.swipe_active && !g.tap.swipe_consumed && g.tap.swipe_hide_until_ms > 0u) {
                        const int32_t sdx = g.tap.last_x - g.tap.down_x;
                        const int32_t sdy = g.tap.last_y - g.tap.down_y;
                        const int32_t adx = sdx < 0 ? -sdx : sdx;
                        const int32_t ady = sdy < 0 ? -sdy : sdy;
                        if (sdy < -150 && ady > adx) {
                            g.tap.swipe_hide_until_ms = 0u;
                            g.tap.drawer_state = 0;
                        }
                    }
                    g.tap.swipe_active = 0;
                    g.tap.swipe_from_desktop = 0;
                    g.tap.swipe_consumed = 0;
                    if (g.tap.gesture_valid && (now_ms - g.tap.down_ms) <= TAP_HOLD_MAX_MS && tap_is_desktop_allowed()) {
                        if (g.tap.tap_count == 0) {
                            g.tap.tap_count = 1;
                            g.tap.last_up_ms = now_ms;
                        } else if (g.tap.tap_count == 1) {
                            g.tap.pending_dbltap = 1;
                            g.tap.pending_fire_ms = now_ms + TAP_QUIET_MS;
                            g.tap.tap_count = 2;
                            g.tap.last_up_ms = now_ms;
                        } else if (g.tap.tap_count == 2) {
                            g.tap.tap_count = 0;
                            g.tap.cooldown_until_ms = now_ms + TAP_COOLDOWN_MS;
                            trigger_action("next", now_ms);
                        } else {
                            g.tap.tap_count = 0;
                        }
                    } else {
                        g.tap.tap_count = 0;
                    }
                    g.tap.gesture_valid = 0;
                }
                g.tap.active_n = n;
            }
        }
    }
}

static void handle_http(client_t *c, uint64_t now_ms) {
    char *hdr = (char *)c->rx;
    const char *hdr_lim = hdr + c->hdr_end;
    /* Request line: the first '\n' inside [hdr, hdr + hdr_end) only. Never search or write
     * past the header: an LF-only header may be followed by a binary body whose bytes can
     * contain '\r' '\n' (e.g. /api/cover RGB565), which must stay untouched. */
    char *line_end = NULL;
    for (char *q = hdr; q < hdr_lim; q++) {
        if (*q == '\n') { line_end = q; break; }
    }
    if (!line_end) {
        send_reply(c, 400, "Bad Request", "application/json", "{\"ok\":false,\"error\":\"bad_request\"}");
        return;
    }
    if (line_end > hdr && line_end[-1] == '\r') line_end[-1] = '\0';
    *line_end = '\0';

    char method[16] = {0}, raw_url[256] = {0};
    if (sscanf(hdr, "%15s %255s", method, raw_url) < 2) {
        send_reply(c, 400, "Bad Request", "application/json", "{\"ok\":false,\"error\":\"bad_request_line\"}");
        return;
    }

    char *query = strchr(raw_url, '?');
    if (query) *query++ = '\0';

    uint32_t x_cov_id = 0u;
    int has_x_cov = 0;
    const char *hp = line_end + 1;
    while (hp < hdr_lim) {
        const char *nl = memchr(hp, '\n', (size_t)(hdr_lim - hp));
        if (!nl) nl = hdr_lim;
        const size_t llen = (size_t)(nl - hp);
        if (llen > 11 && strncasecmp(hp, "X-Cover-Id:", 11) == 0) {
            x_cov_id = (uint32_t)strtoul(hp + 11, NULL, 10);
            has_x_cov = 1;
        }
        if (nl >= hdr_lim) break;
        hp = nl + 1;
    }
    if (!has_x_cov && query) {
        const char *p = query;
        const char *idp = NULL;
        while ((idp = strstr(p, "id=")) != NULL) {
            if (idp == query || idp[-1] == '&') {
                x_cov_id = (uint32_t)strtoul(idp + 3, NULL, 10);
                break;
            }
            p = idp + 3;
        }
    }

    if (strcmp(method, "OPTIONS") == 0) {
        send_reply(c, 204, "No Content", "text/plain", "");
        return;
    }

    if (strcmp(method, "GET") == 0 && (strcmp(raw_url, "/") == 0 || strcmp(raw_url, "/index.html") == 0)) {
        send_web(c);
        return;
    }

    if (strcmp(method, "GET") == 0 && strcmp(raw_url, "/api/ping") == 0) {
        const char *src_s = (g.source_pref == SRC_BLUETOOTH) ? "bluetooth" :
            ((g.source_pref == SRC_WIFI) ? "wifi" : "auto");
        const char *mode_s = (g.active_mode == ACTIVE_WIFI) ? "wifi" :
            ((g.active_mode == ACTIVE_BT) ? "bt" : "idle");
        const char *flt_s = (g.flight_mode == FLIGHT_CLOCK) ? "clock" :
            ((g.flight_mode == FLIGHT_HIDE) ? "hide" : "minimal");
        const char *thm_s = g.style_float ? (g.theme_mint ? "Float Mint" : "Float") :
            (g.style_frost ? (g.theme_mint ? "Frost Mint" : "Frost Gold") :
            (g.theme_mint ? "Mint" : "Gold"));
        char body[512];
        snprintf(body, sizeof(body),
            "{\"ok\":true,\"version\":\"%s\",\"playing\":%s,\"style\":\"%s\",\"theme\":\"%s\","
            "\"cover_on\":%s,\"anim_on\":%s,\"clock_on\":%s,"
            "\"cover_id\":%u,\"hidden\":%s,\"cmd_seq\":%u,\"cmd\":\"%s\","
            "\"source\":\"%s\",\"active_mode\":\"%s\","
            "\"flight_mode\":\"%s\",\"flight_minimal\":%s,\"in_flight\":%s}",
            MOD_VERSION,
            g.playing ? "true" : "false",
            g.style_float ? "float" : "dark",
            thm_s,
            g.cover_on ? "true" : "false",
            g.anim_on ? "true" : "false",
            g.clock_on ? "true" : "false",
            g.wifi.active_cover_id,
            g.hidden ? "true" : "false",
            g.cmd_seq,
            g.last_cmd,
            src_s,
            mode_s,
            flt_s,
            g.flight_minimal ? "true" : "false",
            is_flight_active() ? "true" : "false");
        send_reply(c, 200, "OK", "application/json", body);
        return;
    }

    const uint8_t *body_ptr = c->rx + c->hdr_end;
    const size_t body_len = c->content_len;

    if (strcmp(method, "POST") == 0 && strcmp(raw_url, "/api/cover") == 0) {
        if (body_len != COVER_BYTES) {
            send_reply(c, 400, "Bad Request", "application/json", "{\"ok\":false,\"error\":\"invalid_cover_size\"}");
            return;
        }
        memcpy(wifi_cover_rgb565, body_ptr, COVER_BYTES);
        g.loaded_cover_src = 0; /* new Wi-Fi cover: arbitrate_active_mode() recopies it */
        g.wifi.has_cover = 1;
        g.wifi.active_cover_id = x_cov_id;
        g.wifi.has_track = 1;
        g.wifi.last_push_ms = now_ms;
        if (g.source_pref != SRC_BLUETOOTH) g.last_activity_ms = now_ms; /* valid push wakes idle_hidden */
        extract_cover_ambient();
        arbitrate_active_mode(now_ms);
        if (g.active_mode == ACTIVE_WIFI) {
            rebuild_card_bg();
            g.dirty_full = 1;
        }
        char resp[96];
        snprintf(resp, sizeof(resp), "{\"ok\":true,\"cover_id\":%u,\"bytes\":%u}", g.wifi.active_cover_id, COVER_BYTES);
        send_reply(c, 200, "OK", "application/json", resp);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(raw_url, "/api/text_mask") == 0) {
        if (body_len != MASK_BYTES) {
            send_reply(c, 400, "Bad Request", "application/json", "{\"ok\":false,\"error\":\"invalid_mask_size\"}");
            return;
        }
        if (g.source_pref != SRC_BLUETOOTH) g.last_activity_ms = now_ms; /* valid push wakes idle_hidden */
        const int changed = (memcmp(wifi_text_mask, body_ptr, MASK_BYTES) != 0);
        memcpy(wifi_text_mask, body_ptr, MASK_BYTES);
        int ink = 0;
        for (size_t i = 0; i < MASK_BYTES; i++) {
            if (wifi_text_mask[i] != 0u) { ink = 1; break; }
        }
        const int was_mask = g.wifi.use_mask;
        const int prev_track = g.wifi.has_track;
        g.wifi.mask_has_ink = ink;
        g.wifi.use_mask = 1;
        g.wifi.last_push_ms = now_ms;
        if (ink) g.wifi.has_track = 1;
        else if (!g.wifi.playing && g.wifi.dur_ms == 0u && g.wifi.active_cover_id == 0u) g.wifi.has_track = 0;
        arbitrate_active_mode(now_ms);
        if (g.active_mode == ACTIVE_WIFI) {
            if (g.wifi.has_track != prev_track || !was_mask) {
                g.dirty_full = 1;
            } else if (changed) {
                g.dirty_text = 1;
            }
        }
        char resp[64];
        snprintf(resp, sizeof(resp), "{\"ok\":true,\"bytes\":%u}", MASK_BYTES);
        send_reply(c, 200, "OK", "application/json", resp);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(raw_url, "/api/state") == 0) {
        if (body_len == 0u || body_len >= RX_CAP || c->hdr_end >= RX_CAP - body_len) {
            send_reply(c, 400, "Bad Request", "application/json", "{\"ok\":false,\"error\":\"invalid_state_body\"}");
            return;
        }
        c->rx[c->hdr_end + body_len] = '\0';
        const char *js = skip_ws((const char *)body_ptr);
        if (*js != '{') {
            send_reply(c, 400, "Bad Request", "application/json", "{\"ok\":false,\"error\":\"invalid_json\"}");
            return;
        }
        if (g.source_pref != SRC_BLUETOOTH) g.last_activity_ms = now_ms; /* valid push wakes idle_hidden */

        int bval = 0;
        if (json_get_bool(js, "playing", &bval)) g.wifi.playing = bval;

        uint64_t uval = 0;
        if (json_get_u64(js, "pos_ms", &uval)) {
            g.wifi.pos_ms = (uint32_t)uval;
            g.wifi.pos_dirty = 1; /* only an explicit pos_ms marks the position for adoption */
        }
        if (json_get_u64(js, "dur_ms", &uval)) g.wifi.dur_ms = (uint32_t)uval;
        g.wifi.last_pos_mono_ms = now_ms;
        g.wifi.last_push_ms = now_ms;

        if (json_get_u64(js, "cover_id", &uval) && uval == 0u && (g.wifi.has_cover || g.wifi.active_cover_id != 0u)) {
            g.wifi.active_cover_id = 0u;
            g.wifi.has_cover = 0;
            extract_cover_ambient();
            if (g.active_mode == ACTIVE_WIFI) {
                rebuild_card_bg();
                g.dirty_full = 1;
            }
        }

        uint64_t ep = 0;
        int64_t tz = 0;
        int has_ep = 0;
        if (g.source_pref != SRC_BLUETOOTH) {
            /* Pure Bluetooth ignores the page clock. Values are range-checked so that a
             * wild epoch/tz can never overflow the int64_t math in get_clock_hm(). */
            if (json_get_u64(js, "epoch_s", &ep) &&
                ep >= 1577836800ULL && ep <= 4102444800ULL) {
                has_ep = 1;
            } else if (json_get_u64(js, "now_ms", &ep) && ep > 1000000000ULL) {
                ep /= 1000ULL;
                if (ep >= 1577836800ULL && ep <= 4102444800ULL) has_ep = 1;
            }
        }
        if (has_ep) {
            const int prev_has_time = g.has_phone_time;
            g.has_phone_time = 1;
            g.phone_epoch_s = (int64_t)ep;
            if (json_get_i64(js, "tz_min", &tz) && tz >= -840 && tz <= 840) g.phone_tz_min = (int)tz;
            g.phone_sync_mono_ms = now_ms;
            if (!prev_has_time && g.clock_on) {
                int hh = 0, mm = 0;
                int64_t abs_min = 0;
                get_clock_hm(now_ms, &hh, &mm, &abs_min);
                if (abs_min != g.drawn_clock_min) {
                    if (g.has_track) g.dirty_clock = 1;
                    else g.dirty_full = 1;
                }
            }
        }

        int txt_chg = 0;
        char t1[128] = {0}, t2[128] = {0}, t3[128] = {0};
        const int h1 = json_get_str(js, "title", t1, sizeof(t1));
        const int h2 = json_get_str(js, "lyric", t2, sizeof(t2));
        const int h3 = json_get_str(js, "next_lyric", t3, sizeof(t3));
        if ((h1 && t1[0]) || (h2 && t2[0]) || (h3 && t3[0])) {
            txt_chg = g.wifi.use_mask ||
                (strcmp(g.wifi.title, t1) != 0) || (strcmp(g.wifi.lyric, t2) != 0) || (strcmp(g.wifi.next_lyric, t3) != 0);
            snprintf(g.wifi.title, sizeof(g.wifi.title), "%s", t1);
            snprintf(g.wifi.lyric, sizeof(g.wifi.lyric), "%s", t2);
            snprintf(g.wifi.next_lyric, sizeof(g.wifi.next_lyric), "%s", t3);
            g.wifi.use_mask = 0;
        }

        if (g.wifi.playing || g.wifi.dur_ms > 0u || g.wifi.active_cover_id != 0u ||
            (!g.wifi.use_mask && (g.wifi.title[0] || g.wifi.lyric[0] || g.wifi.next_lyric[0])) ||
            (g.wifi.use_mask && g.wifi.mask_has_ink)) {
            g.wifi.has_track = 1;
        } else {
            g.wifi.has_track = 0;
        }

        arbitrate_active_mode(now_ms);
        if (txt_chg && g.active_mode == ACTIVE_WIFI) {
            g.dirty_text = 1;
        }

        char resp[96];
        snprintf(resp, sizeof(resp), "{\"ok\":true,\"cmd_seq\":%u,\"cmd\":\"%s\"}", g.cmd_seq, g.last_cmd);
        send_reply(c, 200, "OK", "application/json", resp);
        return;
    }

    send_reply(c, 404, "Not Found", "application/json", "{\"ok\":false,\"error\":\"not_found\"}");
}

static int is_flight_active(void) {
    char link[64];
    if (hm_gui("link", link, sizeof(link)) && link[0]) {
        if (strcasecmp(link, "0") != 0 && strcasecmp(link, "off") != 0 &&
            strcasecmp(link, "none") != 0 && strcasecmp(link, "idle") != 0 &&
            strcasecmp(link, "down") != 0 && strcasecmp(link, "disconnected") != 0) {
            return 1;
        }
    }
    return 0;
}

static void refresh_wlan_ip(void) {
    char new_ip[20] = {0};
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd >= 0) {
        struct ifreq ifr;
        memset(&ifr, 0, sizeof(ifr));
        snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "wlan0");
        if (ioctl(fd, SIOCGIFADDR, &ifr) == 0) {
            const struct sockaddr_in *sa = (const struct sockaddr_in *)&ifr.ifr_addr;
            if (!inet_ntop(AF_INET, &sa->sin_addr, new_ip, sizeof(new_ip))) new_ip[0] = '\0';
        }
        close(fd);
    }
    if (strcmp(new_ip, "192.168.2.1") == 0) new_ip[0] = '\0'; /* Goggles 2 default driver address = no network */
    if (strcmp(g.ip_str, new_ip) != 0) {
        snprintf(g.ip_str, sizeof(g.ip_str), "%s", new_ip);
        if (!g.has_track) g.dirty_full = 1;
    }
}

static void poll_settings_and_status(hm_panel *p, uint64_t now_ms) {
    char sval[32];
    int new_float = 0, new_frost = 0, new_mint = 0;
    if (hm_setting("style", sval, sizeof(sval))) {
        if (strcasecmp(sval, "Float") == 0) { new_float = 1; }
        else if (strcasecmp(sval, "Float Mint") == 0) { new_float = 1; new_mint = 1; }
        else if (strcasecmp(sval, "Frost Gold") == 0) { new_frost = 1; }
        else if (strcasecmp(sval, "Frost Mint") == 0) { new_frost = 1; new_mint = 1; }
        else if (strcasecmp(sval, "Mint") == 0) { new_mint = 1; }
    }
    int new_src = SRC_AUTO;
    if (hm_setting("source", sval, sizeof(sval))) {
        if (strcasecmp(sval, "Bluetooth") == 0) new_src = SRC_BLUETOOTH;
        else if (strcasecmp(sval, "Wi-Fi") == 0) new_src = SRC_WIFI;
    }
    int new_flt = FLIGHT_MINIMAL;
    if (hm_setting("auto_hide", sval, sizeof(sval))) {
        if (strcasecmp(sval, "Clock") == 0) new_flt = FLIGHT_CLOCK;
        else if (strcasecmp(sval, "Hide") == 0) new_flt = FLIGHT_HIDE;
        else new_flt = FLIGHT_MINIMAL;
    }
    const int new_anim = hm_on("anim");
    const int new_clock = hm_on("clock");

    const uint32_t new_bg = hm_gui_color("bg", 0xFF0D1418u);
    const uint32_t new_fg = hm_gui_color("fg", 0xFFF2F6F8u);
    const uint32_t new_acc = hm_gui_color("accent", 0xFF5CE1E6u);
    const uint32_t new_mut = hm_gui_color("muted", hm_gui_color("dim", 0xFF9AAAB5u));

    int need_bg = 0;
    if (new_bg != g.bg_col || new_acc != g.gui_accent_col ||
        new_mint != g.theme_mint || new_frost != g.style_frost) need_bg = 1;
    if (new_float != g.style_float || new_frost != g.style_frost || new_mint != g.theme_mint ||
        new_fg != g.fg_col || new_mut != g.muted_col || need_bg) {
        g.style_float = new_float;
        g.style_frost = new_frost;
        g.theme_mint = new_mint;
        g.bg_col = new_bg;
        g.fg_col = new_fg;
        g.gui_accent_col = new_acc;
        g.muted_col = new_mut;
        if (need_bg) {
            extract_cover_ambient();
            rebuild_card_bg();
        }
        g.dirty_full = 1;
    }

    if (new_src != g.source_pref) {
        g.source_pref = new_src;
        g.dirty_full = 1;
    }

    if (new_anim != g.anim_on) {
        g.anim_on = new_anim;
        /* Motion only gates the EQ bars; the 250ms playback tick keeps its cadence. */
        if (g.playing && g.has_track) g.next_eq_ms = now_ms + 250u;
        if (g.has_track) g.dirty_bar = 1;
    }

    if (new_clock != g.clock_on) {
        g.clock_on = new_clock;
        g.dirty_full = 1;
        g.dirty_clock = 0;
    }

    g.flight_mode = new_flt;
    g.auto_hide = 1;
    const int in_flight = is_flight_active();
    const int in_menu = tap_menu_is_open();
    tap_expire_drawers(now_ms);
    if (in_flight || in_menu || (g.tap.swipe_hide_until_ms > 0u && now_ms >= g.tap.swipe_hide_until_ms)) {
        g.tap.swipe_hide_until_ms = 0u;
        if (g.tap.drawer_state == 1 || in_flight || in_menu) g.tap.drawer_state = 0;
    }
    if (in_flight || in_menu) {
        g.tap.bottom_until_ms = 0u;
        g.tap.two_finger_back = 0;
    }
    const int swipe_hidden = (g.tap.swipe_hide_until_ms > 0u) ? 1 : 0;
    const int want_hidden = ((in_flight && new_flt == FLIGHT_HIDE) || swipe_hidden) ? 1 : 0;
    const int want_min = (in_flight && (new_flt == FLIGHT_MINIMAL || new_flt == FLIGHT_CLOCK)) ? 1 : 0;
    const int want_clk_only = (in_flight && new_flt == FLIGHT_CLOCK) ? 1 : 0;

    if (want_min != g.flight_minimal || want_clk_only != g.flight_clock_only) {
        g.flight_minimal = want_min;
        g.flight_clock_only = want_clk_only;
        g.next_eq_ms = 0u;
        g.dirty_full = 1;
    }
    if (want_hidden && !g.hidden) {
        g.hidden = 1;
        g.next_eq_ms = 0u;
        hm_hide(p);
    } else if (!want_hidden && g.hidden) {
        g.hidden = 0;
        g.dirty_full = 1;
    }

    const char *st_txt = "Idle";
    if (g.hidden) st_txt = (in_flight && new_flt == FLIGHT_HIDE) ? "Flight hidden" : "Menu hidden";
    else if (g.idle_hidden) st_txt = "Standby hidden";
    else if (g.flight_clock_only) st_txt = "Flight clock";
    else if (g.flight_minimal) st_txt = "Flight mini";
    else if (g.has_track) {
        if (g.active_mode == ACTIVE_BT) {
            if (strcmp(g.bt.source, "goggles") == 0) st_txt = g.playing ? "SD Playing" : "SD Paused";
            else if (strcmp(g.bt.source, "phone") == 0) st_txt = g.playing ? "Phone Playing" : "Phone Paused";
            else st_txt = g.playing ? "BT Playing" : "BT Paused";
        } else {
            st_txt = g.playing ? "Wi-Fi Playing" : "Wi-Fi Paused";
        }
    }
    hm_status("state", "%s", st_txt);
    if (!g.ip_str[0]) {
        hm_status("address", "No Wi-Fi");
    } else if (strlen(g.ip_str) <= 13u) {
        hm_status("address", "%s:%d", g.ip_str, HTTP_PORT);
    } else {
        hm_status("address", "%s", g.ip_str);
    }
    if (!g.has_track) {
        hm_status("track", "No media");
    } else if (g.active_mode == ACTIVE_BT && g.bt.lyric[0]) {
        char tb[19];
        ascii_trunc(g.bt.lyric, tb, sizeof(tb), 18);
        hm_status("track", "%s", tb[0] && tb[0] != ' ' ? tb : "BT Track");
    } else if (!g.use_mask && g.title[0]) {
        char tb[19];
        ascii_trunc(g.title, tb, sizeof(tb), 18);
        hm_status("track", "%s", tb);
    } else if (g.dur_ms > 0u) {
        uint32_t ps = g.pos_ms / 1000u, ds = g.dur_ms / 1000u;
        if (ps > 5999u) ps = 5999u;
        if (ds > 5999u) ds = 5999u;
        hm_status("track", "%02u:%02u/%02u:%02u", ps / 60u, ps % 60u, ds / 60u, ds % 60u);
    } else {
        hm_status("track", "Active");
    }
}

static int open_listen_socket(void) {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    const int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    set_nonblock(fd);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(HTTP_PORT);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 8) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* The LAN web server (8099) stays open only outside pure Bluetooth, outside flight,
 * and outside DJI Neo's Wi-Fi mode (HALO_GUI mode 15, where Wi-Fi belongs to the drone). */
static int http_listen_allowed(void) {
    if (g.source_pref == SRC_BLUETOOTH) return 0;
    if (is_flight_active()) return 0;
    char mv[16];
    if (hm_gui("mode", mv, sizeof(mv)) && atoi(mv) == 15) return 0; /* DJI Neo Wi-Fi mode (HALO_GUI mode) */
    return 1;
}

int main(void) {
    g_tj_stop = &hm_stopping;
    signal(SIGPIPE, SIG_IGN);
    hm_panel p;
    if (!hm_start() || !hm_panel_open(&p, PANEL_W, PANEL_H)) return 1;

    load_web_html();

    for (int i = 0; i < MAX_CLIENTS; i++) clients[i].fd = -1;
    memset(&g, 0, sizeof(g));
    g.cover_on = 0;
    g.auto_hide = 1;
    g.anim_on = 1;
    g.clock_on = 1;
    g.source_pref = SRC_AUTO;
    g.active_mode = ACTIVE_IDLE;
    g.use_mask = 1;
    g.wifi.use_mask = 1;
    g.bt.p5622_fd = -1;
    g.bt.p5622_play = -1;
    g.bt.bt_play = -1;
    g.tap.fd = -1;
    g.drawn_clock_min = -1;
    g.drawn_clock_on = -1;
    g.bg_col = 0xFF0D1418u;
    g.fg_col = 0xFFF2F6F8u;
    g.gui_accent_col = ACCENT_DJI_GOLD;
    g.ambient_col = ACCENT_DJI_GOLD;
    g.accent_col = ACCENT_DJI_GOLD;
    g.muted_col = 0xFF9AAAB5u;

    hcf_load();
    sd_media_init();
    build_round_mask(card_mask, PANEL_W, PANEL_H, CARD_RADIUS);
    build_round_mask(cover_mask, COVER_SIZE, COVER_SIZE, COVER_RADIUS);
    refresh_wlan_ip();
    const uint64_t init_ms = mono_ms();
    g.last_activity_ms = init_ms;
    tap_open(init_ms);
    poll_music_status();
    poll_bt_status();
    bt5622_maintain(init_ms);
    sync_bt_display(init_ms);
    arbitrate_active_mode(init_ms);
    poll_settings_and_status(&p, init_ms);
    extract_cover_ambient();
    rebuild_card_bg();
    g.dirty_full = 1;

    int lfd = http_listen_allowed() ? open_listen_socket() : -1;
    uint64_t last_cfg_ms = 0u, last_ip_ms = init_ms, last_ipc_ms = 0u;
    int prev_has_track = g.has_track, prev_playing = g.playing;
    char prev_title[256] = "";
    snprintf(prev_title, sizeof(prev_title), "%s", g.title);

    while (!hm_stopping) {
        uint64_t now = mono_ms();

        char act[32];
        while (hm_action(act, sizeof(act))) {
            trigger_action(act, now);
        }

        if (g.tap.pending_dbltap) {
            if (!tap_is_desktop_allowed()) {
                g.tap.pending_dbltap = 0;
                g.tap.tap_count = 0;
            } else if (now >= g.tap.pending_fire_ms) {
                g.tap.pending_dbltap = 0;
                g.tap.tap_count = 0;
                g.tap.cooldown_until_ms = now + TAP_COOLDOWN_MS;
                trigger_action("play_pause", now);
            }
        }

        if (now - last_ip_ms >= 2000u) {
            refresh_wlan_ip();
            if (!is_flight_active()) sd_ensure_music_dir(); /* never touch the SD card in flight */
            if (g.tap.fd < 0) tap_open(now);
            last_ip_ms = now;
        }
        const uint64_t ipc_interval = (g.has_track && g.playing) ? 100u : 350u;
        if (now - last_ipc_ms >= ipc_interval) {
            if (g.has_track && g.playing && now > g.last_pos_mono_ms) {
                g.pos_ms += (uint32_t)(now - g.last_pos_mono_ms);
                if (g.dur_ms > 0u && g.pos_ms > g.dur_ms) g.pos_ms = g.dur_ms;
                g.last_pos_mono_ms = now;
            }
            poll_music_status();
            poll_bt_status();
            bt5622_maintain(now);
            sync_bt_display(now);
            arbitrate_active_mode(now);
            last_ipc_ms = now;
            if (g.has_track != prev_has_track || g.playing != prev_playing ||
                strcmp(g.title, prev_title) != 0) {
                g.last_activity_ms = now;   /* track change or play/pause shows the card again */
                prev_has_track = g.has_track;
                prev_playing = g.playing;
                snprintf(prev_title, sizeof(prev_title), "%s", g.title);
            }
        }
        if (now - last_cfg_ms >= 200u) {
            poll_settings_and_status(&p, now);
            last_cfg_ms = now;
        }

        /* 8099 is closed in pure Bluetooth, in flight, or with a DJI Neo (mode 15);
         * reopening happens here once those conditions clear. */
        if (http_listen_allowed()) {
            if (lfd < 0) lfd = open_listen_socket();
        } else {
            if (lfd >= 0) {
                close(lfd);
                lfd = -1;
            }
            for (int i = 0; i < MAX_CLIENTS; i++) {
                if (clients[i].fd >= 0) close_client(&clients[i]);
            }
        }

        /* DJI opens its anti-burn-in screensaver while there is no aircraft link and no activity.
         * HaloOS does not tell mods about that state, so drop our overlay after 15 min on the ground:
         * the screensaver wallpaper then stays clean. Any touch, menu action, playback/track change
         * or restored aircraft link shows the card again. While a link is active or media is playing
         * the timer is held, so the playback card stays visible above the scrolling screensaver. */
        if (is_flight_active() || (g.has_track && g.playing)) {
            g.last_activity_ms = now;
            if (g.idle_hidden) {
                g.idle_hidden = 0;
                g.dirty_full = 1;
            }
        } else if (!g.idle_hidden && (now - g.last_activity_ms) >= IDLE_HIDE_MS) {
            g.idle_hidden = 1;
            g.next_eq_ms = 0u;
            hm_hide(&p);
        } else if (g.idle_hidden && (now - g.last_activity_ms) < IDLE_HIDE_MS) {
            g.idle_hidden = 0;
            g.dirty_full = 1;
        }

        if (!g.hidden && !g.idle_hidden) {
            if (g.clock_on || g.flight_clock_only) {
                int hh = 0, mm = 0;
                int64_t abs_min = 0;
                get_clock_hm(now, &hh, &mm, &abs_min);
                const int want_clk_vis = g.clock_on || g.flight_clock_only;
                if (abs_min != g.drawn_clock_min || want_clk_vis != g.drawn_clock_on) {
                    if (g.flight_minimal) g.dirty_full = 1;
                    else if (g.has_track) g.dirty_clock = 1;
                    else g.dirty_full = 1;
                }
            }

            /* 250ms position interpolation + SD .lrc refresh run whenever a track plays,
             * even with Motion off or in flight Minimal; only the EQ bars need Motion. */
            if (g.has_track && g.playing) {
                if (g.next_eq_ms == 0u) g.next_eq_ms = now + 250u;
                if (now >= g.next_eq_ms) {
                    const uint32_t dt = (now > g.last_pos_mono_ms) ? (uint32_t)(now - g.last_pos_mono_ms) : 0u;
                    g.pos_ms += dt;
                    if (g.dur_ms > 0u && g.pos_ms > g.dur_ms) g.pos_ms = g.dur_ms;
                    g.last_pos_mono_ms = now;
                    if (!g.flight_minimal && g.anim_on) {
                        g.eq_phase = (uint8_t)((g.eq_phase + 1u) & 7u);
                    }
                    g.next_eq_ms = now + 250u;
                    g.dirty_bar = 1;
                    if (g.active_mode == ACTIVE_BT && strcmp(g.bt.source, "goggles") == 0 && g_sd.lrc_count > 0) {
                        sync_bt_display(now);
                        arbitrate_active_mode(now);
                    }
                }
            }

            if (g.dirty_full || g.dirty_cover || g.dirty_text || g.dirty_bar || g.dirty_clock) {
                if (g.flight_minimal) {
                    draw_flight_minimal(&p, now);
                    hm_show(&p);
                } else if (g.dirty_full) {
                    if (!g.has_track) {
                        draw_standby_card(&p, now);
                    } else {
                        restore_rect_bg(&p, 0, 0, PANEL_W, PANEL_H, 0);
                        draw_cover(&p);
                        draw_text_area(&p);
                        draw_bottom_bar(&p);
                        draw_clock_active(&p, now);
                    }
                    hm_show(&p);
                } else {
                    hm_copy(&p);
                    if (!g.has_track) {
                        draw_standby_card(&p, now);
                    } else {
                        if (g.dirty_cover && g.has_cover) {
                            restore_rect_bg(&p, COVER_X - 2, COVER_Y - 2, COVER_SIZE + 4, COVER_SIZE + 4, 0);
                            draw_cover(&p);
                        }
                        if (g.dirty_text) {
                            draw_text_area(&p);
                        }
                        if (g.dirty_bar) draw_bottom_bar(&p);
                        if (g.dirty_clock) draw_clock_active(&p, now);
                    }
                    hm_show(&p);
                }

                g.dirty_full = 0;
                g.dirty_cover = 0;
                g.dirty_text = 0;
                g.dirty_bar = 0;
                g.dirty_clock = 0;
            }
        }

        int timeout_ms = 350;
        if (g.has_track && g.playing) {
            const uint64_t next_ipc = last_ipc_ms + 100u;
            const int rem = (next_ipc > now) ? (int)(next_ipc - now) : 0;
            if (rem < timeout_ms) timeout_ms = rem;
        }
        if (g.tap.pending_dbltap) {
            const int rem = (g.tap.pending_fire_ms > now) ? (int)(g.tap.pending_fire_ms - now) : 0;
            if (rem < timeout_ms) timeout_ms = rem;
        }
        if (!g.hidden && !g.idle_hidden) {
            if (g.has_track && g.playing && g.next_eq_ms > 0u) {
                const int rem = (g.next_eq_ms > now) ? (int)(g.next_eq_ms - now) : 0;
                if (rem < timeout_ms) timeout_ms = rem;
            }
        }

        struct pollfd pfds[3 + MAX_CLIENTS];
        int pmap[3 + MAX_CLIENTS];
        nfds_t nfds = 0;
        if (lfd >= 0) {
            pfds[nfds].fd = lfd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            pmap[nfds] = -1;
            nfds++;
        }
        if (g.tap.fd >= 0) {
            pfds[nfds].fd = g.tap.fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            pmap[nfds] = -2;
            nfds++;
        }
        if (g.bt.p5622_fd >= 0) {
            pfds[nfds].fd = g.bt.p5622_fd;
            pfds[nfds].events = (g.bt.p5622_state == BT5622_CONN) ? POLLOUT : POLLIN;
            pfds[nfds].revents = 0;
            pmap[nfds] = -3;
            nfds++;
        }
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].fd < 0) continue;
            pfds[nfds].fd = clients[i].fd;
            pfds[nfds].events = (clients[i].state == 2) ? POLLOUT : POLLIN;
            pfds[nfds].revents = 0;
            pmap[nfds] = i;
            nfds++;
        }

        const int pr = poll(pfds, nfds, timeout_ms);
        const uint64_t after = mono_ms();
        if (pr > 0) {
            for (nfds_t k = 0; k < nfds; k++) {
                const short rev = pfds[k].revents;
                if (!rev) continue;
                const int ci = pmap[k];
                if (ci == -2) {
                    if (rev & (POLLERR | POLLHUP | POLLNVAL)) tap_close();
                    else if (rev & POLLIN) {
                        const uint64_t prev_sh = g.tap.swipe_hide_until_ms;
                        tap_process(after);
                        if ((prev_sh == 0u) != (g.tap.swipe_hide_until_ms == 0u)) {
                            poll_settings_and_status(&p, after);
                        }
                    }
                    continue;
                }
                if (ci == -3) {
                    bt5622_on_poll(rev);
                    sync_bt_display(after);
                    arbitrate_active_mode(after);
                    continue;
                }
                if (ci == -1) {
                    if (rev & POLLIN) {
                        for (;;) {
                            const int cfd = accept(lfd, NULL, NULL);
                            if (cfd < 0) break;
                            int slot = -1;
                            for (int i = 0; i < MAX_CLIENTS; i++) {
                                if (clients[i].fd < 0) { slot = i; break; }
                            }
                            if (slot < 0) {
                                close(cfd);
                                continue;
                            }
                            set_nonblock(cfd);
                            clients[slot].fd = cfd;
                            clients[slot].state = 1;
                            clients[slot].rx_len = 0;
                            clients[slot].hdr_end = 0;
                            clients[slot].content_len = 0;
                            clients[slot].last_ms = after;
                        }
                    }
                    continue;
                }

                client_t *c = &clients[ci];
                /* Read first, then honour HUP/ERR: a short-lived client may send its request
                 * and close at once; a reply queued by this read must still be written. */
                if (c->state == 1 && (rev & POLLIN)) {
                    const ssize_t n = recv(c->fd, c->rx + c->rx_len, RX_CAP - 1u - c->rx_len, 0);
                    if (n < 0) {
                        if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                            close_client(c);
                            continue;
                        }
                    } else if (n == 0) {
                        close_client(c);
                        continue;
                    } else {
                        c->rx_len += (size_t)n;
                        c->rx[c->rx_len] = '\0';
                        c->last_ms = after;
                    }
                    /* EINTR/EAGAIN with n <= 0 reads nothing and falls through to the HUP/ERR check. */
                    if (n > 0) {
                    if (c->hdr_end == 0u) {
                        char *eoh_crlf = strstr((char *)c->rx, "\r\n\r\n");
                        char *eoh_lf = strstr((char *)c->rx, "\n\n");
                        char *eoh = NULL;
                        size_t sep = 0u;
                        /* whichever terminator ends earlier wins */
                        if (eoh_crlf && (!eoh_lf || eoh_crlf <= eoh_lf)) {
                            eoh = eoh_crlf;
                            sep = 4u;
                        } else if (eoh_lf) {
                            eoh = eoh_lf;
                            sep = 2u;
                        }
                        if (eoh) {
                            c->hdr_end = (size_t)(eoh - (char *)c->rx) + sep;
                            c->content_len = 0u;
                            int bad_cl = 0;
                            const char *hp = (const char *)c->rx;
                            while (hp < eoh) {
                                const char *nl = strchr(hp, '\n');
                                if (!nl || nl > eoh) nl = eoh;
                                if ((size_t)(nl - hp) >= 15u && strncasecmp(hp, "Content-Length:", 15) == 0) {
                                    const char *vp = hp + 15;
                                    while (vp < nl && (*vp == ' ' || *vp == '\t')) vp++;
                                    if (vp >= nl || !isdigit((unsigned char)*vp)) {
                                        bad_cl = 1;
                                        break;
                                    }
                                    size_t cl = 0u;
                                    while (vp < nl && isdigit((unsigned char)*vp)) {
                                        if (cl > (RX_CAP - 1u)) {
                                            cl = RX_CAP;
                                            break;
                                        }
                                        cl = cl * 10u + (size_t)(*vp - '0');
                                        if (cl > RX_CAP - 1u) {
                                            cl = RX_CAP;
                                            break;
                                        }
                                        vp++;
                                    }
                                    if (cl < RX_CAP) {
                                        while (vp < nl && (*vp == ' ' || *vp == '\t' || *vp == '\r')) vp++;
                                        if (vp != nl) {
                                            bad_cl = 1;
                                            break;
                                        }
                                    }
                                    c->content_len = cl;
                                }
                                hp = nl + 1;
                            }
                            if (bad_cl) {
                                send_reply(c, 400, "Bad Request", "application/json", "{\"ok\":false,\"error\":\"bad_content_length\"}");
                                continue;
                            }
                            if (c->content_len >= RX_CAP || c->hdr_end >= RX_CAP - c->content_len) {
                                send_reply(c, 400, "Bad Request", "application/json", "{\"ok\":false,\"error\":\"payload_too_large\"}");
                                continue;
                            }
                        } else if (c->rx_len >= 4096u) {
                            send_reply(c, 400, "Bad Request", "application/json", "{\"ok\":false,\"error\":\"header_too_large\"}");
                            continue;
                        }
                    }

                    if (c->hdr_end > 0u && c->rx_len >= c->hdr_end + c->content_len) {
                        handle_http(c, after);
                    }
                    }
                    if (c->state == 2) {
                        /* Reply queued: POLLERR/POLLNVAL closes at once; POLLHUP waits so that
                         * the pending response can still be flushed on POLLOUT. */
                        if (rev & (POLLERR | POLLNVAL)) close_client(c);
                        continue;
                    }
                } else if (c->state == 2 && (rev & POLLOUT)) {
                    if (c->tx_sent < c->tx_len) {
                        const ssize_t n = send(c->fd, c->tx + c->tx_sent, c->tx_len - c->tx_sent, 0);
                        if (n > 0) { c->tx_sent += (size_t)n; c->last_ms = after; }
                        else if (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) { close_client(c); continue; }
                    } else if (c->ext_tx && c->ext_sent < c->ext_len) {
                        const ssize_t n = send(c->fd, c->ext_tx + c->ext_sent, c->ext_len - c->ext_sent, 0);
                        if (n > 0) { c->ext_sent += (size_t)n; c->last_ms = after; }
                        else if (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) { close_client(c); continue; }
                    }
                    if (c->tx_sent >= c->tx_len && (!c->ext_tx || c->ext_sent >= c->ext_len)) {
                        close_client(c);
                        continue;
                    }
                    if (rev & (POLLERR | POLLNVAL)) { close_client(c); continue; }
                    if (c->state == 2) continue;   /* still sending: retry on POLLOUT, even with HUP set */
                }
                /* state 1 with HUP/ERR/NVAL, or state 2 with HUP/ERR/NVAL but no POLLOUT to try */
                if (rev & (POLLERR | POLLHUP | POLLNVAL)) {
                    close_client(c);
                }
            }
        }

        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].fd >= 0 && after - clients[i].last_ms > CLIENT_TIMEOUTMS) {
                close_client(&clients[i]);
            }
        }
    }

    if (lfd >= 0) close(lfd);
    tap_close();
    bt5622_close();
    hcf_unload();
    for (int i = 0; i < MAX_CLIENTS; i++) close_client(&clients[i]);
    hm_panel_close(&p);
    return 0;
}
