/* SPDX-License-Identifier: MIT
 *
 * Panel clock: a small clock as a picture on the screen, and the example to copy for a mod written in C. halo_mod.h
 * has everything it uses; docs/MODS.md, section 5, explains the rest. README.txt has the line that compiles it.
 *
 * It draws only when the picture changes: once a second, or once a minute without seconds. */
#include "halo_mod.h"

#define SIZE 160   /* panel=160,160 in mod.conf: both have to be the same */
#define MID  (SIZE / 2)
#define DARK HM_RGB(0x0A1014)   /* a dark rim around everything, so that it can be read over any video */

/* sine of n * 6 degrees, times 1000: 60 steps are a full turn, 0 is up, 15 is to the right */
static int sine(int n) {
    static const int quarter[16] = { 0, 105, 208, 309, 407, 500, 588, 669, 743, 809, 866, 914, 951, 978, 995, 1000 };
    n = (n % 60 + 60) % 60;
    if (n >= 30) return -sine(n - 30);
    return quarter[n > 15 ? 30 - n : n];
}
/* a line in the direction `step`, from `from` to `to` pixels away from the middle */
static void ray(hm_panel *p, int step, int from, int to, int thick, uint32_t colour) {
    for (int r = from; r <= to; r++)
        hm_fill(p, MID + sine(step) * r / 1000 - thick / 2, MID - sine(step + 15) * r / 1000 - thick / 2, thick, thick, colour);
}
static void hand(hm_panel *p, int step, int to, int thick, uint32_t colour) {
    ray(p, step, 0, to, thick + 4, DARK);
    ray(p, step, 0, to, thick, colour);
}

static void draw_hands(hm_panel *p, const struct tm *t, int seconds, uint32_t fg, uint32_t accent) {
    for (int i = 0; i < 60; i += 5) {
        ray(p, i, i % 15 ? 68 : 62, 74, 7, DARK);
        ray(p, i, i % 15 ? 68 : 62, 74, 3, fg);
    }
    hand(p, t->tm_hour % 12 * 5 + t->tm_min / 12, 38, 6, fg);
    hand(p, t->tm_min, 56, 4, fg);
    if (seconds) hand(p, t->tm_sec, 60, 2, accent);
}
static void centred(hm_panel *p, int y, int scale, uint32_t colour, const char *text) {
    hm_text(p, (SIZE - hm_text_width(text, scale)) / 2, y, scale, colour, text);
}

int main(void) {
    hm_panel p;
    char was[64] = "", now[64], face[24], text[16];
    if (!hm_start()) return 1;
    if (!hm_panel_open(&p, SIZE, SIZE)) { fprintf(stderr, "no room for the picture in /tmp\n"); return 1; }
    int left;   /* ms to the next full second, a little more so that it has really begun */
    do {
        struct timespec at;
        struct tm t;
        clock_gettime(CLOCK_REALTIME, &at);
        const time_t sec = at.tv_sec;
        localtime_r(&sec, &t);
        /* after power-on the goggles' clock starts in 1970 until something sets it */
        const int known = t.tm_year + 1900 >= 2024, seconds = hm_on("seconds");
        const int digits = hm_setting("face", face, sizeof(face)) && !strcmp(face, "Digits");
        const uint32_t fg = hm_gui_color("fg", HM_RGB(0xE5F2EE)), accent = hm_gui_color("accent", HM_RGB(0x7DF5D6));

        if (known) hm_status("date", "%04d-%02d-%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
        else hm_status("date", "clock is not set");

        snprintf(now, sizeof(now), "%d %d %02d:%02d:%02d %08x %08x", known, digits, t.tm_hour, t.tm_min, seconds ? t.tm_sec : 0,
                 (unsigned)fg, (unsigned)accent);
        if (!known) snprintf(now, sizeof(now), "? %08x", (unsigned)fg);
        if (strcmp(now, was)) {
            strcpy(was, now);
            hm_clear(&p);
            if (!known) centred(&p, 60, 5, fg, "--:--");
            else if (!digits) draw_hands(&p, &t, seconds, fg, accent);
            else {
                snprintf(text, sizeof(text), "%02d:%02d", t.tm_hour, t.tm_min);
                centred(&p, 50, 5, fg, text);
                snprintf(text, sizeof(text), "%02d", t.tm_sec);
                if (seconds) centred(&p, 100, 3, accent, text);
            }
            hm_show(&p);
        }
        left = 1020 - (int)(at.tv_nsec / 1000000);
    } while (hm_wait(left));
    hm_panel_close(&p);
    return 0;
}
