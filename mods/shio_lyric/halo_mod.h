/* SPDX-License-Identifier: MIT
 *
 * halo_mod.h: everything a HaloOS mod written in C needs (docs/MODS.md section 5). One file, no library, no part of
 * HaloOS in it: copy it next to your program. C99 with Clang or GCC, for the 64-bit ARM of the goggles.
 *
 * Copyright (c) 2026 the HaloOS team
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
 * documentation files (the "Software"), to deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit
 * persons to whom the Software is furnished to do so, subject to the following conditions: The above copyright notice and
 * this permission notice shall be included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
 * WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
 * COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * A whole program, with "panel=240,64", "switch=seconds|Show seconds|on", "info=time|This session" and
 * "action=reset|Start again|confirm" in its mod.conf:
 *
 *     #include "halo_mod.h"
 *     int main(void) {
 *         hm_panel p;
 *         char key[32], t[16];
 *         int n = 0;
 *         if (!hm_start() || !hm_panel_open(&p, 240, 64)) return 1;
 *         do {
 *             while (hm_action(key, sizeof(key))) if (!strcmp(key, "reset")) n = 0;
 *             snprintf(t, sizeof(t), hm_on("seconds") ? "%02d:%02d" : "%02d min", n / 60, n % 60);
 *             hm_status("time", "%d min", n / 60);
 *             hm_clear(&p);
 *             hm_text(&p, 8, 16, 4, hm_gui_color("accent", HM_RGB(0x7DF5D6)), t);
 *             hm_show(&p);
 *             n++;
 *         } while (hm_wait(1000));
 *         return 0;
 *     }
 *
 *     aarch64-linux-android28-clang -O2 -Wall -o my_program my_program.c
 *
 * Include it in one .c file of the program only: it keeps its state in static variables. Its functions are for one thread.
 * Functions that can fail return 1 for "done" and 0 for "not". None of them ends the program, none waits but hm_wait.
 *
 * With HM_PURE defined it has only the parts that need no system: the format of the picture file, the font, the drawing. */
#ifndef HALO_MOD_H
#define HALO_MOD_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ---- the picture file, $HALO_MOD_RUN.panel ----
 *
 * HM_HEAD bytes, then two pictures of w * h * 4 bytes, one after the other; the file has exactly that size. A pixel is
 * the bytes B G R A, on the goggles the number 0xAARRGGBB. Alpha 128 or more: shown, opaque. Less: not shown.
 *
 * The header, every number 32 bits, lowest byte first:
 *
 *     0   "HMP1"
 *     4   w        as in mod.conf's panel=W,H
 *     8   h
 *     12  0
 *     16  front    the picture to show: 0 or 1
 *     20  seq      0 = show nothing; any other: goes up by one with every picture
 *     24  0 up to byte 63
 *
 * The program draws into the picture that is not the front one, then writes front, then seq (both with release order),
 * and touches the other picture only after that. HaloOS reads the header, the front picture, and the header again: with
 * the same front and seq both times the picture is whole. It never maps the file, so a program cannot hurt it. */
#define HM_HEAD       64
#define HM_AT_W       4
#define HM_AT_H       8
#define HM_AT_FRONT   16
#define HM_AT_SEQ     20
#define HM_MIN_SIZE   16
#define HM_MAX_W      960
#define HM_MAX_H      540
#define HM_MAX_PIXELS 230400
#define HM_RGB(c)     (0xFF000000u | (uint32_t)(c))   /* HM_RGB(0x7DF5D6) */

static inline int hm_size_ok(int w, int h) {
    return w >= HM_MIN_SIZE && w <= HM_MAX_W && h >= HM_MIN_SIZE && h <= HM_MAX_H && w * h <= HM_MAX_PIXELS;
}

/* ---- the font: ASCII 32 to 126, 5 wide and 8 high (letters 7, the last line for g j p q y), one byte per column with
 * the top in the lowest bit. Drawn for HaloOS. A letter takes 6 * scale, a line about 10 * scale. ---- */
#define HM_FONT_W 5
#define HM_FONT_H 8
static inline const unsigned char *hm_glyph(char c) {   /* any other character: '?' */
    static const unsigned char F[95][HM_FONT_W] = {
        {0x00,0x00,0x00,0x00,0x00}, {0x00,0x00,0x5F,0x00,0x00}, {0x00,0x07,0x00,0x07,0x00}, {0x14,0x7F,0x14,0x7F,0x14},
        {0x24,0x2A,0x7F,0x2A,0x12}, {0x63,0x13,0x08,0x64,0x63}, {0x36,0x49,0x59,0x26,0x50}, {0x00,0x00,0x07,0x00,0x00},
        {0x00,0x1C,0x22,0x41,0x00}, {0x00,0x41,0x22,0x1C,0x00}, {0x14,0x08,0x3E,0x08,0x14}, {0x08,0x08,0x3E,0x08,0x08},
        {0x00,0x00,0xE0,0x60,0x00}, {0x08,0x08,0x08,0x08,0x08}, {0x00,0x00,0x60,0x60,0x00}, {0x60,0x10,0x08,0x04,0x03},
        {0x3E,0x51,0x49,0x45,0x3E}, {0x44,0x42,0x7F,0x40,0x40}, {0x62,0x51,0x49,0x49,0x46}, {0x21,0x41,0x45,0x4B,0x39},
        {0x18,0x14,0x12,0x7F,0x10}, {0x27,0x45,0x45,0x45,0x39}, {0x3C,0x4A,0x49,0x49,0x30}, {0x01,0x01,0x71,0x0D,0x03},
        {0x36,0x49,0x49,0x49,0x36}, {0x06,0x49,0x49,0x29,0x1E}, {0x00,0x00,0x36,0x36,0x00}, {0x00,0x00,0x76,0x36,0x00},
        {0x08,0x14,0x22,0x41,0x00}, {0x14,0x14,0x14,0x14,0x14}, {0x00,0x41,0x22,0x14,0x08}, {0x02,0x01,0x59,0x09,0x06},
        {0x3E,0x41,0x5D,0x55,0x5E}, {0x7E,0x09,0x09,0x09,0x7E}, {0x7F,0x49,0x49,0x49,0x36}, {0x3E,0x41,0x41,0x41,0x22},
        {0x7F,0x41,0x41,0x41,0x3E}, {0x7F,0x49,0x49,0x49,0x41}, {0x7F,0x09,0x09,0x09,0x01}, {0x3E,0x41,0x41,0x49,0x79},
        {0x7F,0x08,0x08,0x08,0x7F}, {0x00,0x41,0x7F,0x41,0x00}, {0x20,0x40,0x41,0x3F,0x01}, {0x7F,0x08,0x14,0x22,0x41},
        {0x7F,0x40,0x40,0x40,0x40}, {0x7F,0x02,0x0C,0x02,0x7F}, {0x7F,0x06,0x08,0x30,0x7F}, {0x3E,0x41,0x41,0x41,0x3E},
        {0x7F,0x09,0x09,0x09,0x06}, {0x3E,0x41,0x51,0x21,0x5E}, {0x7F,0x09,0x19,0x29,0x46}, {0x46,0x49,0x49,0x49,0x31},
        {0x01,0x01,0x7F,0x01,0x01}, {0x3F,0x40,0x40,0x40,0x3F}, {0x0F,0x30,0x40,0x30,0x0F}, {0x7F,0x20,0x18,0x20,0x7F},
        {0x63,0x14,0x08,0x14,0x63}, {0x03,0x04,0x78,0x04,0x03}, {0x61,0x51,0x49,0x45,0x43}, {0x00,0x00,0x7F,0x41,0x00},
        {0x03,0x04,0x08,0x10,0x60}, {0x00,0x41,0x7F,0x00,0x00}, {0x04,0x02,0x01,0x02,0x04}, {0x40,0x40,0x40,0x40,0x40},
        {0x00,0x01,0x02,0x00,0x00}, {0x20,0x54,0x54,0x54,0x78}, {0x7F,0x44,0x44,0x44,0x38}, {0x38,0x44,0x44,0x44,0x44},
        {0x38,0x44,0x44,0x44,0x7F}, {0x38,0x54,0x54,0x54,0x58}, {0x04,0x7E,0x05,0x05,0x00}, {0x18,0xA4,0xA4,0xA4,0x7C},
        {0x7F,0x04,0x04,0x04,0x78}, {0x00,0x44,0x7D,0x40,0x00}, {0x00,0x80,0x84,0x7D,0x00}, {0x7F,0x10,0x28,0x44,0x00},
        {0x00,0x41,0x7F,0x40,0x00}, {0x7C,0x04,0x78,0x04,0x78}, {0x7C,0x04,0x04,0x04,0x78}, {0x38,0x44,0x44,0x44,0x38},
        {0xFC,0x24,0x24,0x24,0x18}, {0x18,0x24,0x24,0x24,0xFC}, {0x7C,0x08,0x04,0x04,0x00}, {0x48,0x54,0x54,0x54,0x24},
        {0x04,0x3F,0x44,0x44,0x00}, {0x3C,0x40,0x40,0x40,0x7C}, {0x1C,0x20,0x40,0x20,0x1C}, {0x3C,0x40,0x38,0x40,0x3C},
        {0x44,0x28,0x10,0x28,0x44}, {0x1C,0xA0,0xA0,0xA0,0x7C}, {0x44,0x64,0x54,0x4C,0x44}, {0x00,0x08,0x36,0x41,0x00},
        {0x00,0x00,0x7F,0x00,0x00}, {0x00,0x41,0x36,0x08,0x00}, {0x08,0x04,0x08,0x10,0x08},
    };
    return F[c >= 32 && c <= 126 ? c - 32 : '?' - 32];
}
static inline int hm_text_width(const char *s, int scale) {   /* the space after the last letter does not count */
    const size_t n = strlen(s);
    return n && n < 100000 ? (int)n * 6 * scale - scale : 0;
}

/* ---- drawing into any picture of w * h pixels; what lies outside is left out ---- */
static inline void hm_fill_in(uint32_t *px, int w, int h, int x, int y, int rw, int rh, uint32_t colour) {
    long long x0 = x, y0 = y, x1 = x0 + rw, y1 = y0 + rh;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    for (long long j = y0; j < y1; j++) for (long long i = x0; i < x1; i++) px[j * w + i] = colour;
}
/* rim: every dot this many pixels larger on each side (0 = the letters as they are) */
static inline void hm_text_in(uint32_t *px, int w, int h, int x, int y, int scale, int rim, uint32_t colour, const char *s) {
    if (scale < 1 || scale > 64 || rim < 0 || rim > 64 || y > h + 64 || y < -2048) return;
    for (; *s && x < w + 64; s++, x += (HM_FONT_W + 1) * scale) {
        const unsigned char *g = hm_glyph(*s);
        if (x < -2048) continue;
        for (int cx = 0; cx < HM_FONT_W; cx++) for (int cy = 0; cy < HM_FONT_H; cy++)
            if (g[cx] >> cy & 1) hm_fill_in(px, w, h, x + cx * scale - rim, y + cy * scale - rim, scale + 2 * rim, scale + 2 * rim, colour);
    }
}

/* ---- the input of a full-screen mod, $HALO_MOD_RUN.input (screen=W,H in mod.conf). HaloOS writes it, the program reads ----
 *
 * HMI_HEAD bytes, then HMI_N events of 16 bytes. Every number has its lowest byte first.
 *
 *     head    0 "HMI1"    4 count: events written so far    8 fingers that are down, a bit each    12 keys that are down, a bit each
 *     event   0 its number k (it stands in place k % HMI_N)    4 time in ms (CLOCK_MONOTONIC)    8 type    9 finger or key
 *             12 x    14 y    (16 bits, signed; the touchpad's place on the screen of 1920x1080: the whole pad is about 0 to 1080)
 *
 * Read the head, then the events from the last one seen up to count; when more than HMI_N are new, the oldest are lost and the masks
 * say what is down. hm_input does all this, and gives every finger and key that is down its end, also when that was lost. Keys: 1 ok, 2 back, 4 up, 5 down, 6 left, 7 right; the Goggles 2 have none of them.
 * Two fingers that land within 0.2 s and stay within 70 of there for 4 s, or back held, close the mod: HaloOS does that, the program
 * just ends (hm_wait returns 0). So a game should take such a pair for something harmless, its menu for example. */
#define HMI_HEAD 64
#define HMI_N    512         /* some seconds of two fingers: a game that loads a level does not look */
enum { HMI_UP = 0, HMI_DOWN, HMI_MOVE, HMI_KEY_DOWN, HMI_KEY_UP, HMI_START };
typedef struct { uint32_t number, ms; int type, id, x, y; } hm_event;

#ifndef HM_PURE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifndef _WIN32   /* HaloOS' own test on a PC brings its own */
#include <sys/mman.h>
#endif

/* ---- start and stop ---- */
static volatile sig_atomic_t hm_stopping;   /* 1: HaloOS wants the program to end; it has 3 s */
static inline void hm_on_stop(int sig) { (void)sig; hm_stopping = 1; }

/* the name of a file in RAM: "/tmp/halo_mod.<id>" + "." + name */
static inline int hm_path(char *out, size_t cap, const char *name) {
    const char *run = getenv("HALO_MOD_RUN");
    const int n = run && *run ? snprintf(out, cap, "%s.%s", run, name) : -1;
    return n > 0 && (size_t)n < cap;
}
/* First of all. 0 = not started by HaloOS (HALO_MOD_RUN is missing) */
static inline int hm_start(void) {
    struct sigaction a;
    char path[256];
    memset(&a, 0, sizeof(a));
    a.sa_handler = hm_on_stop;   /* no SA_RESTART: a call that waits returns at once with EINTR */
    sigemptyset(&a.sa_mask);
    sigaction(SIGTERM, &a, NULL);
    sigaction(SIGINT, &a, NULL);
    setvbuf(stdout, NULL, _IOLBF, 512);   /* printf goes to the log line by line */
    if (hm_path(path, sizeof(path), "status")) return 1;
    fprintf(stderr, "HALO_MOD_RUN is not set: this program is started by HaloOS\n");
    return 0;
}
/* Waits; 1 = go on, 0 = stop now. Looks at the stop flag at least five times a second. */
static inline int hm_wait(int ms) {
    while (!hm_stopping && ms > 0) {
        const int part = ms > 200 ? 200 : ms;
        struct timespec t;
        t.tv_sec = 0;
        t.tv_nsec = part * 1000000L;
        nanosleep(&t, NULL);
        ms -= part;
    }
    return !hm_stopping;
}

/* ---- small text files ---- */
static inline int hm_read(const char *path, char *out, size_t cap) {   /* its length (cut at cap - 1), or -1 */
    const int fd = open(path, O_RDONLY);
    size_t n = 0;
    out[0] = 0;
    if (fd < 0) return -1;
    while (n + 1 < cap) {
        const long k = (long)read(fd, out + n, cap - 1 - n);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        n += (size_t)k;
    }
    close(fd);
    out[n] = 0;
    return (int)n;
}
/* Writes $HALO_MOD_RUN.<name> whole: first <name>.new, then a rename, so that HaloOS never sees half of it */
static inline int hm_write(const char *name, const char *text) {
    char path[256], tmp[264];
    size_t n = 0;
    const size_t len = strlen(text);
    if (!hm_path(path, sizeof(path), name)) return 0;
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    const int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return 0;
    while (n < len) {
        const long k = (long)write(fd, text + n, len - n);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        n += (size_t)k;
    }
    if (close(fd) != 0 || n < len || rename(tmp, path) != 0) { unlink(tmp); return 0; }
    return 1;
}
/* the value of `key` in a text of key=value lines */
static inline int hm_find(const char *text, const char *key, char *out, size_t cap) {
    const size_t kn = strlen(key);
    out[0] = 0;
    while (*text) {
        const size_t n = strcspn(text, "\n");
        if (n > kn && text[kn] == '=' && !memcmp(text, key, kn)) {
            size_t vn = n - kn - 1;
            if (vn >= cap) vn = cap - 1;
            memcpy(out, text + kn + 1, vn);
            out[vn] = 0;
            return 1;
        }
        text += n;
        if (*text) text++;
    }
    return 0;
}

/* ---- the pilot's settings, his taps, and what the goggles show ---- */
/* A switch ("on", "off") or a choice (its text). Read again at every call, so a change is there at once. */
static inline int hm_setting(const char *key, char *out, size_t cap) {
    char path[256], text[2048];
    out[0] = 0;
    return hm_path(path, sizeof(path), "settings") && hm_read(path, text, sizeof(text)) >= 0 && hm_find(text, key, out, cap);
}
static inline int hm_on(const char *key) {   /* 1 = the switch is on */
    char v[8];
    return hm_setting(key, v, sizeof(v)) && !strcmp(v, "on");
}
/* The next tap on an action row that was not handed out yet: 1, and its key. Call it until it returns 0. */
static inline int hm_action(char *key, size_t cap) {
    static unsigned long long last;
    char path[256], text[1024], *p = text;
    key[0] = 0;
    if (!hm_path(path, sizeof(path), "action") || hm_read(path, text, sizeof(text)) <= 0) return 0;
    while (*p) {
        char *end = strchr(p, '\n'), *k;
        if (!end) return 0;   /* not written to its end yet */
        *end = 0;
        const unsigned long long n = strtoull(p, &k, 10);
        if (k != p && *k == ' ' && n > last) {
            last = n;
            snprintf(key, cap, "%s", k + 1);
            return 1;
        }
        p = end + 1;
    }
    return 0;
}
/* $HALO_GUI: "menu", "mode", "link", "accent", "fg", "bg", "danger"; 0 also when its value is "-" (not known) */
static inline int hm_gui(const char *key, char *out, size_t cap) {
    char text[1024];
    const char *path = getenv("HALO_GUI");
    out[0] = 0;
    return path && hm_read(path, text, sizeof(text)) >= 0 && hm_find(text, key, out, cap) && strcmp(out, "-") != 0;
}
static inline uint32_t hm_gui_color(const char *key, uint32_t otherwise) {
    char v[16], *end;
    if (!hm_gui(key, v, sizeof(v)) || strlen(v) != 6) return otherwise;
    const unsigned long c = strtoul(v, &end, 16);
    return *end ? otherwise : HM_RGB(c);
}

/* ---- info rows and the text on the screen ---- */
/* What an info row shows: hm_status("time", "%d min", n). At most 18 characters are shown. Up to 12 keys are kept, and the
 * file is written only when something changed. */
__attribute__((format(printf, 2, 3))) static inline int hm_status(const char *key, const char *format, ...) {
    static struct { char key[25], value[19]; } s[12];
    static int n, written;
    char v[19], text[12 * (25 + 19 + 2) + 1];
    size_t at = 0;
    int i = 0;
    va_list ap;
    va_start(ap, format);
    vsnprintf(v, sizeof(v), format, ap);
    va_end(ap);
    for (char *p = v; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
    if (strlen(key) >= sizeof(s[0].key)) return 0;
    while (i < n && strcmp(s[i].key, key)) i++;
    if (i == 12) return 0;
    if (i == n) { strcpy(s[n++].key, key); written = 0; }
    if (written && !strcmp(s[i].value, v)) return 1;
    strcpy(s[i].value, v);
    for (i = 0; i < n; i++) at += (size_t)snprintf(text + at, sizeof(text) - at, "%s=%s\n", s[i].key, s[i].value);
    return written = hm_write("status", text);
}
/* With panel=text: the text on the screen, 1 to 4 lines "<fg|accent|muted|danger>|<up to 24 characters>".
 * hm_text_panel("fg|%02d:%02d\n", m, s); hm_text_panel("%s", "") shows nothing. */
__attribute__((format(printf, 1, 2))) static inline int hm_text_panel(const char *format, ...) {
    static char was[256];
    static int written;
    char t[256];
    va_list ap;
    va_start(ap, format);
    vsnprintf(t, sizeof(t), format, ap);
    va_end(ap);
    if (written && !strcmp(t, was)) return 1;
    strcpy(was, t);
    return written = hm_write("text", t);
}

/* ---- with panel=W,H: the picture on the screen ---- */
typedef struct {
    uint32_t *px;      /* draw here: w * h pixels, row by row; changes with every hm_show */
    int w, h;
    uint32_t *head;    /* the rest is hm_show's */
    uint32_t seq;
    int back;
} hm_panel;

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "halo_mod.h writes the picture file in the order of the goggles' processor: lowest byte first"
#endif

/* Makes the file; w and h as in mod.conf. Nothing is shown before the first hm_show. */
static inline int hm_panel_open(hm_panel *p, int w, int h) {
    static const char zero[4096];
    char path[256];
    memset(p, 0, sizeof(*p));
    if (!hm_size_ok(w, h) || !hm_path(path, sizeof(path), "panel")) return 0;
    const size_t size = HM_HEAD + 2 * (size_t)w * (size_t)h * 4;
    size_t n = 0;
    unlink(path);
    const int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0644);
    if (fd < 0) return 0;
    /* written out, not ftruncate: on a full /tmp this fails here, and not later with a SIGBUS in the middle of drawing */
    while (n < size) {
        const long k = (long)write(fd, zero, size - n < sizeof(zero) ? size - n : sizeof(zero));
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        n += (size_t)k;
    }
    void *m = n == size ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    close(fd);
    if (m == MAP_FAILED) { unlink(path); return 0; }
    p->head = (uint32_t *)m;
    p->w = w;
    p->h = h;
    p->back = 1;
    p->px = p->head + HM_HEAD / 4 + (size_t)w * (size_t)h;
    p->head[HM_AT_W / 4] = (uint32_t)w;
    p->head[HM_AT_H / 4] = (uint32_t)h;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    memcpy(p->head, "HMP1", 4);
    return 1;
}
/* Shows what was drawn. p->px is the other picture then, with what it had before: draw all of it again, or call hm_copy. */
static inline void hm_show(hm_panel *p) {
    if (!p->head) return;
    if (++p->seq == 0) p->seq = 1;
    __atomic_store_n(&p->head[HM_AT_FRONT / 4], (uint32_t)p->back, __ATOMIC_RELEASE);
    __atomic_store_n(&p->head[HM_AT_SEQ / 4], p->seq, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);   /* no pixel of the next picture may be seen before the new seq */
    p->back = !p->back;
    p->px = p->head + HM_HEAD / 4 + (p->back ? (size_t)p->w * (size_t)p->h : 0);
}
static inline void hm_hide(hm_panel *p) {   /* until the next hm_show */
    if (p->head) __atomic_store_n(&p->head[HM_AT_SEQ / 4], 0u, __ATOMIC_RELEASE);
}
static inline void hm_copy(hm_panel *p) {   /* the picture that is shown, to change only a part of it */
    if (!p->head) return;
    const size_t n = (size_t)p->w * (size_t)p->h;
    memcpy(p->px, p->head + HM_HEAD / 4 + (p->back ? 0 : n), n * 4);
}
static inline void hm_panel_close(hm_panel *p) {
    char path[256];
    if (!p->head) return;
    munmap(p->head, HM_HEAD + 2 * (size_t)p->w * (size_t)p->h * 4);
    memset(p, 0, sizeof(*p));
    if (hm_path(path, sizeof(path), "panel")) unlink(path);
}
/* ---- with screen=W,H: hm_panel_open(&p, W, H), hm_show and the rest work the same, the picture fills the screen ----
 * The next event: 1, or 0 when there is none. Call it until it returns 0, once for each picture. */
static inline int hm_input(hm_event *e) {
    static uint32_t seen;
    static unsigned char b[HMI_HEAD + HMI_N * 16];
    static uint32_t have, mask[2], held[2];   /* events in b; fingers and keys that are down after them, and as they were handed out */
    static int16_t at[32][2];
    char path[256];
    uint32_t n;
    int16_t xy[2];
    if (seen == have) {
        const int fd = hm_path(path, sizeof(path), "input") ? open(path, O_RDONLY) : -1;
        if (fd < 0) return 0;
        const long k = (long)read(fd, b, HMI_HEAD);
        if (k != HMI_HEAD || memcmp(b, "HMI1", 4)) { close(fd); return 0; }
        memcpy(&have, b + 4, 4);
        if (have < seen) seen = 0;      /* opened again */
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const long r = have != seen ? (long)read(fd, b + HMI_HEAD, HMI_N * 16) : HMI_N * 16;
        close(fd);
        if (r != HMI_N * 16) { have = seen; return 0; }
        memcpy(mask, b + 8, 8);
        if (have - seen > HMI_N) seen = have - HMI_N;
    }
    while (seen != have) {
        const unsigned char *p = b + HMI_HEAD + (seen % HMI_N) * 16;
        memcpy(&n, p, 4);
        if (n != seen++) continue;      /* written over while it was read: a newer one comes with the next call */
        e->number = n;
        memcpy(&e->ms, p + 4, 4);
        memcpy(xy, p + 12, 4);
        e->type = p[8]; e->id = p[9] & 31; e->x = xy[0]; e->y = xy[1];
        const uint32_t bit = 1u << e->id;
        if (e->type == HMI_MOVE && !(held[0] & bit)) e->type = HMI_DOWN;   /* its beginning was lost */
        const int twice = e->type == HMI_DOWN ? 0 : e->type == HMI_KEY_DOWN ? 1 : -1;
        if (twice >= 0 && held[twice] & bit) {   /* its end was lost and it is down again: the end first, this one with the next call */
            seen--;
            held[twice] &= ~bit;
            e->type = twice ? HMI_KEY_UP : HMI_UP;
            if (!twice) { e->x = at[e->id][0]; e->y = at[e->id][1]; }
            return 1;
        }
        if ((e->type == HMI_UP && !(held[0] & bit)) || (e->type == HMI_KEY_UP && !(held[1] & bit))) continue;
        if (e->type == HMI_DOWN) held[0] |= bit;
        if (e->type == HMI_UP) held[0] &= ~bit;
        if (e->type == HMI_KEY_DOWN) held[1] |= bit;
        if (e->type == HMI_KEY_UP) held[1] &= ~bit;
        if (e->type <= HMI_MOVE) memcpy(at[e->id], xy, 4);
        return 1;
    }
    for (int k = 0; k < 2; k++) for (int i = 0; i < 32; i++) if ((held[k] & ~mask[k]) >> i & 1) {   /* its end was lost */
        held[k] &= ~(1u << i);
        e->type = k ? HMI_KEY_UP : HMI_UP;
        e->id = i;
        e->x = k ? 0 : at[i][0];
        e->y = k ? 0 : at[i][1];
        return 1;
    }
    return 0;
}
/* The program has had input of its own (a gamepad, a mouse, the head): without a sign of life HaloOS closes a full-screen mod after 10
 * minutes. Call it as often as you like. */
static inline void hm_busy(void) {
    static struct timespec last;
    struct timespec t;
    char path[256];
    clock_gettime(CLOCK_MONOTONIC, &t);
    if (last.tv_sec && t.tv_sec - last.tv_sec < 5) return;
    last = t;
    if (hm_path(path, sizeof(path), "input")) utimensat(AT_FDCWD, path, NULL, 0);
}

/* drawing into p->px; a colour is HM_RGB(0xRRGGBB), 0 = nothing there (the video shows) */
static inline void hm_clear(hm_panel *p) { if (p->px) memset(p->px, 0, (size_t)p->w * (size_t)p->h * 4); }
static inline void hm_fill(hm_panel *p, int x, int y, int w, int h, uint32_t colour) {
    if (p->px) hm_fill_in(p->px, p->w, p->h, x, y, w, h, colour);
}
/* Text with a thin dark rim, so that it can be read over the video. scale 3 is the size of HaloOS' own small text. */
static inline void hm_text(hm_panel *p, int x, int y, int scale, uint32_t colour, const char *s) {
    if (!p->px) return;
    hm_text_in(p->px, p->w, p->h, x, y, scale, scale < 3 ? 1 : 2, HM_RGB(0x0A1014), s);
    hm_text_in(p->px, p->w, p->h, x, y, scale, 0, colour, s);
}
#endif /* HM_PURE */
#endif /* HALO_MOD_H */
