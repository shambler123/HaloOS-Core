/* SPDX-License-Identifier: MIT
 *
 * sd_media.h — Offline SD-Card Music/ cover art & synced bilingual LRC loader
 * Target: DJI Goggles 2 (HaloOS 0.9.206)
 *
 * - Isolates music in /mnt/media_rw/sdcard0/Shio-Lyric (never touches DJI DCIM videos)
 * - Parses MP3 ID3v2 (TIT2/TPE1/USLT/APIC JPEG) + fallback <song>.jpg / cover.jpg
 * - Parses <song>.lrc (or embedded USLT) with bilingual same-timestamp merging
 * - Zero heap allocations (static BSS buffers only)
 */
#ifndef SD_MEDIA_H
#define SD_MEDIA_H

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "tiny_jpg.h"

#define SD_ROOT_DIR        "/mnt/media_rw/sdcard0"
#define SD_MUSIC_DIR       "/mnt/media_rw/sdcard0/Shio-Lyric"
#define INTERNAL_MUSIC_DIR "/blackbox/halo/music"

#define SD_IO_BUF_CAP      (1024u * 1024u) /* 1 MiB static scratch for ID3/JPG */
#define SD_LRC_BUF_CAP     (64u * 1024u)   /* 64 KiB static scratch for LRC/USLT */
#define SD_LRC_MAX_LINES   640
#define SD_SCAN_MAX_ITEMS  512

typedef struct {
    uint32_t t_ms;
    char     text[128];
    char     trans[128];
} sd_lrc_line_t;

typedef struct {
    int           loaded;
    char          last_key[256];
    char          mp3_path[512];
    char          id3_title[128];
    char          id3_artist[128];
    int           has_cover;
    uint8_t       cover_rgb565[TJ_COV_SZ * TJ_COV_SZ * 2];
    int           lrc_count;
    sd_lrc_line_t lrc[SD_LRC_MAX_LINES];
} sd_media_t;

static sd_media_t g_sd;
static uint8_t    g_sd_io[SD_IO_BUF_CAP];
static char       g_sd_lrc_raw[SD_LRC_BUF_CAP];

static int sd_is_mounted(void) {
    const int fd = open("/proc/mounts", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char buf[4096];
    int mounted = 0;
    for (;;) {
        const ssize_t n = read(fd, buf, sizeof(buf) - 1u);
        if (n < 0) {
            if (errno == EINTR && !(g_tj_stop && *g_tj_stop)) continue;
            break;
        }
        if (n == 0) break;
        buf[n] = '\0';
        if (strstr(buf, " " SD_ROOT_DIR " ") != NULL) {
            mounted = 1;
            break;
        }
    }
    close(fd);
    return mounted;
}

static size_t sd_read_all(int fd, uint8_t *dst, size_t max_bytes) {
    size_t got = 0;
    while (got < max_bytes) {
        if (g_tj_stop && *g_tj_stop) break;
        const ssize_t n = read(fd, dst + got, max_bytes - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    return got;
}

static void sd_ensure_music_dir(void) {
    if (!sd_is_mounted()) return;
    struct stat mst;
    if (stat(SD_MUSIC_DIR, &mst) != 0) {
        (void)mkdir(SD_MUSIC_DIR, 0755);
    }
}

static void sd_media_init(void) {
    memset(&g_sd, 0, sizeof(g_sd));
    sd_ensure_music_dir();
}

static int sd_name_matches_title(const char *fname, const char *title) {
    const size_t flen = strlen(fname);
    if (flen < 5u || strcasecmp(fname + flen - 4u, ".mp3") != 0) return 0;
    const size_t stem_len = flen - 4u;
    const size_t tlen = strlen(title);
    if (stem_len != tlen) return 0;
    for (size_t i = 0; i < stem_len; i++) {
        unsigned char a = (unsigned char)fname[i];
        unsigned char b = (unsigned char)title[i];
        if (a == '_') a = ' ';
        if (b == '_') b = ' ';
        if (a < 128u && b < 128u) {
            if (tolower(a) != tolower(b)) return 0;
        } else if (a != b) {
            return 0;
        }
    }
    return 1;
}

static int sd_skip_dir(const char *name, int skip_music_dir) {
    if (name[0] == '.') return 1;
    if (strcasecmp(name, "DCIM") == 0) return 1;
    if (strcasecmp(name, "MISC") == 0) return 1;
    if (strcasecmp(name, "LOST.DIR") == 0) return 1;
    if (strcasecmp(name, "HALO_BROKEN") == 0) return 1;
    if (skip_music_dir && strcasecmp(name, "Shio-Lyric") == 0) return 1;
    return 0;
}

static int sd_scan_dir(const char *dir, const char *title, int depth, int skip_music_dir,
                       int *budget, char *out, size_t cap) {
    if (depth < 0 || !budget || *budget <= 0 || (g_tj_stop && *g_tj_stop)) return 0;
    DIR *dp = opendir(dir);
    if (!dp) return 0;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (*budget <= 0 || (g_tj_stop && *g_tj_stop)) break;
        (*budget)--;
        const char *nm = de->d_name;
        if (nm[0] == '.') continue;
        char full[512];
        const int n = snprintf(full, sizeof(full), "%s/%s", dir, nm);
        if (n <= 0 || (size_t)n >= sizeof(full)) continue;
        struct stat st;
        if (lstat(full, &st) != 0) continue;
        if (S_ISREG(st.st_mode)) {
            if (sd_name_matches_title(nm, title)) {
                snprintf(out, cap, "%s", full);
                closedir(dp);
                return 1;
            }
        } else if (S_ISDIR(st.st_mode) && depth > 0 && !sd_skip_dir(nm, skip_music_dir)) {
            if (sd_scan_dir(full, title, depth - 1, 0, budget, out, cap)) {
                closedir(dp);
                return 1;
            }
        }
    }
    closedir(dp);
    return 0;
}

static int sd_find_mp3(const char *title, char *out, size_t cap) {
    out[0] = '\0';
    if (!title || !title[0]) return 0;
    int budget = SD_SCAN_MAX_ITEMS;
    const int mounted = sd_is_mounted();
    /* 1. Isolated SD Music folder first */
    if (mounted && sd_scan_dir(SD_MUSIC_DIR, title, 3, 0, &budget, out, cap)) return 1;
    /* 2. Internal HaloOS music folder */
    if (sd_scan_dir(INTERNAL_MUSIC_DIR, title, 1, 0, &budget, out, cap)) return 1;
    /* 3. Fallback: other non-video SD folders (DCIM/MISC/etc skipped) */
    if (mounted && budget > 0 && sd_scan_dir(SD_ROOT_DIR, title, 4, 1, &budget, out, cap)) return 1;
    return 0;
}

static uint32_t sd_u32be(const uint8_t *b) {
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | (uint32_t)b[3];
}

static uint32_t sd_ss32(const uint8_t *b) {
    return ((uint32_t)(b[0] & 0x7Fu) << 21) | ((uint32_t)(b[1] & 0x7Fu) << 14) |
           ((uint32_t)(b[2] & 0x7Fu) << 7) | (uint32_t)(b[3] & 0x7Fu);
}

static size_t sd_deunsync_inplace(uint8_t *b, size_t len) {
    size_t w = 0;
    for (size_t i = 0; i < len; i++) {
        b[w++] = b[i];
        if (b[i] == 0xFFu && i + 1u < len && b[i + 1u] == 0x00u) i++;
    }
    return w;
}

static size_t sd_put_utf8(uint32_t cp, char *out, size_t pos, size_t cap) {
    if (cp < 0x80u) {
        if (pos + 1u < cap) out[pos++] = (char)cp;
    } else if (cp < 0x800u) {
        if (pos + 2u < cap) {
            out[pos++] = (char)(0xC0u | (cp >> 6));
            out[pos++] = (char)(0x80u | (cp & 0x3Fu));
        }
    } else if (cp < 0x10000u) {
        if (pos + 3u < cap) {
            out[pos++] = (char)(0xE0u | (cp >> 12));
            out[pos++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            out[pos++] = (char)(0x80u | (cp & 0x3Fu));
        }
    } else if (cp <= 0x10FFFFu) {
        if (pos + 4u < cap) {
            out[pos++] = (char)(0xF0u | (cp >> 18));
            out[pos++] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
            out[pos++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            out[pos++] = (char)(0x80u | (cp & 0x3Fu));
        }
    }
    return pos;
}

static void sd_decode_id3_str(const uint8_t *src, size_t len, uint8_t enc, char *out, size_t cap) {
    if (!cap) return;
    out[0] = '\0';
    if (!src || !len) return;
    size_t pos = 0;
    if (enc == 3u) { /* UTF-8 */
        size_t i = 0;
        if (len >= 3u && src[0] == 0xEFu && src[1] == 0xBBu && src[2] == 0xBFu) i = 3u;
        for (; i < len && src[i] != 0u && pos + 1u < cap; i++) out[pos++] = (char)src[i];
    } else if (enc == 0u) { /* ISO-8859-1 */
        for (size_t i = 0; i < len && src[i] != 0u; i++) {
            pos = sd_put_utf8((uint32_t)src[i], out, pos, cap);
        }
    } else if (enc == 1u || enc == 2u) { /* UTF-16 */
        int be = (enc == 2u);
        size_t i = 0;
        if (enc == 1u && len >= 2u) {
            if (src[0] == 0xFEu && src[1] == 0xFFu) { be = 1; i = 2u; }
            else if (src[0] == 0xFFu && src[1] == 0xFEu) { be = 0; i = 2u; }
        }
        for (; i + 1u < len; i += 2u) {
            const uint32_t u = be ? (((uint32_t)src[i] << 8) | src[i + 1u])
                                  : (((uint32_t)src[i + 1u] << 8) | src[i]);
            if (u == 0u) break;
            if (u >= 0xD800u && u <= 0xDBFFu && i + 3u < len) {
                const uint32_t lo = be ? (((uint32_t)src[i + 2u] << 8) | src[i + 3u])
                                       : (((uint32_t)src[i + 3u] << 8) | src[i + 2u]);
                if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                    const uint32_t cp = 0x10000u + (((u - 0xD800u) << 10) | (lo - 0xDC00u));
                    pos = sd_put_utf8(cp, out, pos, cap);
                    i += 2u;
                    continue;
                }
            }
            pos = sd_put_utf8(u, out, pos, cap);
        }
    }
    out[pos] = '\0';
    while (pos > 0u && (out[pos - 1u] == ' ' || out[pos - 1u] == '\r' || out[pos - 1u] == '\n')) {
        out[--pos] = '\0';
    }
}

static size_t sd_skip_id3_zstr(const uint8_t *b, size_t p, size_t end, uint8_t enc) {
    if (enc == 1u || enc == 2u) {
        while (p + 1u < end) {
            if (b[p] == 0u && b[p + 1u] == 0u) return p + 2u;
            p += 2u;
        }
        return end;
    }
    while (p < end) {
        if (b[p] == 0u) return p + 1u;
        p++;
    }
    return end;
}

static void sd_parse_lrc_text(const char *txt) {
    g_sd.lrc_count = 0;
    if (!txt || !txt[0]) return;
    if ((uint8_t)txt[0] == 0xEFu && (uint8_t)txt[1] == 0xBBu && (uint8_t)txt[2] == 0xBFu) txt += 3;

    int32_t offset_ms = 0;
    const char *p = txt;
    while (*p && g_sd.lrc_count < SD_LRC_MAX_LINES) {
        const char *nl = strchr(p, '\n');
        size_t llen = nl ? (size_t)(nl - p) : strlen(p);
        while (llen > 0u && (p[llen - 1u] == '\r' || p[llen - 1u] == ' ')) llen--;
        const char *s = p;
        while (llen > 0u && *s == ' ') { s++; llen--; }

        if (llen > 8u && strncasecmp(s, "[offset:", 8) == 0) {
            long ov = strtol(s + 8, NULL, 10);
            if (ov < -600000L) ov = -600000L;
            else if (ov > 600000L) ov = 600000L;
            offset_ms = (int32_t)ov;
        } else if (llen > 4u && s[0] == '[') {
            uint32_t ts[8];
            int nts = 0;
            const char *q = s, *end = s + llen;
            while (q < end && *q == '[' && nts < 8) {
                const char *r = q + 1;
                if (r >= end || !isdigit((unsigned char)*r)) break;
                char *ep = NULL;
                long mm = strtol(r, &ep, 10);
                if (!ep || ep >= end || *ep != ':') break;
                r = ep + 1;
                if (r >= end || !isdigit((unsigned char)*r)) break;
                long ss = strtol(r, &ep, 10);
                long ms = 0;
                if (ep && ep < end && (*ep == '.' || *ep == ':')) {
                    const char *fp = ep + 1;
                    int digits = 0;
                    while (fp < end && isdigit((unsigned char)*fp)) {
                        if (digits < 3) { ms = ms * 10 + (*fp - '0'); digits++; }
                        fp++;
                    }
                    while (digits < 3) { ms *= 10; digits++; }
                    ep = (char *)fp;
                }
                if (!ep || ep >= end || *ep != ']') break;
                if (mm < 0 || mm > 1440L) mm = (mm < 0) ? 0L : 1440L;
                if (ss < 0 || ss > 3600L) ss = (ss < 0) ? 0L : 3600L;
                int64_t total = (int64_t)mm * 60000 + (int64_t)ss * 1000 + (int64_t)ms + (int64_t)offset_ms;
                if (total < 0) total = 0;
                ts[nts++] = (uint32_t)total;
                q = ep + 1;
            }
            if (nts > 0) {
                while (q < end && *q == ' ') q++;
                size_t tlen = (size_t)(end - q);
                char line_txt[128];
                if (tlen >= sizeof(line_txt)) tlen = sizeof(line_txt) - 1u;
                memcpy(line_txt, q, tlen);
                line_txt[tlen] = '\0';
                for (int i = 0; i < nts && g_sd.lrc_count < SD_LRC_MAX_LINES; i++) {
                    sd_lrc_line_t *dst = &g_sd.lrc[g_sd.lrc_count++];
                    dst->t_ms = ts[i];
                    snprintf(dst->text, sizeof(dst->text), "%s", line_txt);
                    dst->trans[0] = '\0';
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }

    /* Stable insertion sort by timestamp */
    for (int i = 1; i < g_sd.lrc_count; i++) {
        sd_lrc_line_t key = g_sd.lrc[i];
        int j = i - 1;
        while (j >= 0 && g_sd.lrc[j].t_ms > key.t_ms) {
            g_sd.lrc[j + 1] = g_sd.lrc[j];
            j--;
        }
        g_sd.lrc[j + 1] = key;
    }

    /* Merge same-timestamp bilingual lines (<= 50 ms delta) */
    int out_n = 0;
    for (int i = 0; i < g_sd.lrc_count; i++) {
        if (out_n > 0) {
            sd_lrc_line_t *prev = &g_sd.lrc[out_n - 1];
            const uint32_t diff = g_sd.lrc[i].t_ms - prev->t_ms;
            if (diff <= 50u) {
                if (!prev->text[0] && g_sd.lrc[i].text[0]) {
                    snprintf(prev->text, sizeof(prev->text), "%s", g_sd.lrc[i].text);
                } else if (prev->text[0] && g_sd.lrc[i].text[0] && !prev->trans[0]) {
                    snprintf(prev->trans, sizeof(prev->trans), "%s", g_sd.lrc[i].text);
                }
                continue;
            }
        }
        if (out_n != i) g_sd.lrc[out_n] = g_sd.lrc[i];
        out_n++;
    }
    g_sd.lrc_count = out_n;
}

static int sd_try_load_jpg_file(const char *path) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 32 || (size_t)st.st_size > SD_IO_BUF_CAP) {
        close(fd);
        return 0;
    }
    const size_t want = (size_t)st.st_size;
    const size_t got = sd_read_all(fd, g_sd_io, want);
    close(fd);
    if (got != want) return 0;
    return tj_decode_to_rgb565_104(g_sd_io, got, g_sd.cover_rgb565);
}

static int sd_try_load_lrc_file(const char *path) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    const size_t got = sd_read_all(fd, (uint8_t *)g_sd_lrc_raw, sizeof(g_sd_lrc_raw) - 1u);
    close(fd);
    if (got == 0u) return 0;
    g_sd_lrc_raw[got] = '\0';
    sd_parse_lrc_text(g_sd_lrc_raw);
    return g_sd.lrc_count > 0;
}

static void sd_parse_mp3_id3(const char *mp3_path, int want_uslt) {
    if (want_uslt) g_sd_lrc_raw[0] = '\0';
    const int fd = open(mp3_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    uint8_t hd[10];
    if (sd_read_all(fd, hd, 10u) != 10u || hd[0] != 'I' || hd[1] != 'D' || hd[2] != '3') {
        close(fd);
        return;
    }
    const uint8_t ver = hd[3];
    const uint8_t fl  = hd[5];
    size_t tag_sz = (size_t)sd_ss32(hd + 6);
    if (tag_sz == 0u || tag_sz > SD_IO_BUF_CAP) tag_sz = (tag_sz > SD_IO_BUF_CAP) ? SD_IO_BUF_CAP : 0u;
    size_t got = sd_read_all(fd, g_sd_io, tag_sz);
    close(fd);
    if (got < 10u) return;

    if ((fl & 0x80u) && ver < 4u) got = sd_deunsync_inplace(g_sd_io, got);
    size_t p = 0;
    if (ver == 4u && (fl & 0x40u) && p + 4u <= got) p += (size_t)sd_ss32(g_sd_io + p);
    else if (ver == 3u && (fl & 0x40u) && p + 4u <= got) p += 4u + (size_t)sd_u32be(g_sd_io + p);

    const size_t fhdr = (ver == 2u) ? 6u : 10u;
    while (p + fhdr <= got) {
        if (g_sd_io[p] == 0u) break;
        char id[5] = {0};
        size_t fsz = 0;
        uint8_t ff2 = 0;
        if (ver == 2u) {
            memcpy(id, g_sd_io + p, 3);
            fsz = ((size_t)g_sd_io[p + 3u] << 16) | ((size_t)g_sd_io[p + 4u] << 8) | g_sd_io[p + 5u];
            p += 6u;
        } else {
            memcpy(id, g_sd_io + p, 4);
            fsz = (ver == 4u) ? (size_t)sd_ss32(g_sd_io + p + 4u) : (size_t)sd_u32be(g_sd_io + p + 4u);
            ff2 = g_sd_io[p + 9u];
            p += 10u;
        }
        if (fsz == 0u || p + fsz > got) break;
        uint8_t *fr = g_sd_io + p;
        size_t flen = fsz;
        p += fsz;

        if (ver == 4u && (ff2 & 0x02u)) flen = sd_deunsync_inplace(fr, flen);
        if (ver == 4u && (ff2 & 0x01u) && flen >= 4u) { fr += 4u; flen -= 4u; }

        if ((strcmp(id, "TIT2") == 0 || strcmp(id, "TT2") == 0) && flen > 1u && !g_sd.id3_title[0]) {
            sd_decode_id3_str(fr + 1u, flen - 1u, fr[0], g_sd.id3_title, sizeof(g_sd.id3_title));
        } else if ((strcmp(id, "TPE1") == 0 || strcmp(id, "TP1") == 0) && flen > 1u && !g_sd.id3_artist[0]) {
            sd_decode_id3_str(fr + 1u, flen - 1u, fr[0], g_sd.id3_artist, sizeof(g_sd.id3_artist));
        } else if (want_uslt && (strcmp(id, "USLT") == 0 || strcmp(id, "ULT") == 0) && flen > 4u && !g_sd_lrc_raw[0]) {
            const uint8_t enc = fr[0];
            const size_t q = sd_skip_id3_zstr(fr, 4u, flen, enc);
            if (q < flen) sd_decode_id3_str(fr + q, flen - q, enc, g_sd_lrc_raw, sizeof(g_sd_lrc_raw));
        } else if ((strcmp(id, "APIC") == 0 || strcmp(id, "PIC") == 0) && flen > 16u && !g_sd.has_cover) {
            const uint8_t enc = fr[0];
            size_t q = (strcmp(id, "PIC") == 0) ? 4u : sd_skip_id3_zstr(fr, 1u, flen, 0u);
            if (q < flen) q++; /* picture type byte */
            q = sd_skip_id3_zstr(fr, q, flen, enc);
            if (q + 32u < flen && fr[q] == 0xFFu && fr[q + 1u] == 0xD8u) {
                if (tj_decode_to_rgb565_104(fr + q, flen - q, g_sd.cover_rgb565)) {
                    g_sd.has_cover = 1;
                }
            }
        }
    }
}

static int sd_media_load_track(const char *ms_raw_title) {
    if (!ms_raw_title || !ms_raw_title[0]) {
        if (g_sd.loaded) { memset(&g_sd, 0, sizeof(g_sd)); return 1; }
        return 0;
    }
    if (g_sd.loaded && strcmp(g_sd.last_key, ms_raw_title) == 0) return 0;

    memset(&g_sd, 0, sizeof(g_sd));
    g_sd.loaded = 1;
    snprintf(g_sd.last_key, sizeof(g_sd.last_key), "%s", ms_raw_title);

    if (!sd_find_mp3(ms_raw_title, g_sd.mp3_path, sizeof(g_sd.mp3_path))) return 1;

    /* Stem path (without .mp3) & directory path */
    char stem[512], dir[512];
    snprintf(stem, sizeof(stem), "%s", g_sd.mp3_path);
    const size_t sl = strlen(stem);
    if (sl >= 4u) stem[sl - 4u] = '\0';
    snprintf(dir, sizeof(dir), "%s", g_sd.mp3_path);
    char *slash = strrchr(dir, '/');
    if (slash) *slash = '\0'; else dir[0] = '\0';

    /* External .lrc takes priority; parse it BEFORE ID3 USLT so invalid .lrc never clobbers USLT */
    char cand[544];
    int lrc_ok = 0;
    snprintf(cand, sizeof(cand), "%s.lrc", stem);
    lrc_ok = sd_try_load_lrc_file(cand);
    if (!lrc_ok) {
        snprintf(cand, sizeof(cand), "%s.LRC", stem);
        lrc_ok = sd_try_load_lrc_file(cand);
    }

    sd_parse_mp3_id3(g_sd.mp3_path, !lrc_ok);
    if (!lrc_ok && g_sd_lrc_raw[0]) {
        sd_parse_lrc_text(g_sd_lrc_raw);
    }

    /* Fallback folder JPEG cover if MP3 had no embedded JPEG */
    if (!g_sd.has_cover) {
        snprintf(cand, sizeof(cand), "%s.jpg", stem);
        if (sd_try_load_jpg_file(cand)) g_sd.has_cover = 1;
    }
    if (!g_sd.has_cover) {
        snprintf(cand, sizeof(cand), "%s.jpeg", stem);
        if (sd_try_load_jpg_file(cand)) g_sd.has_cover = 1;
    }
    if (!g_sd.has_cover && dir[0]) {
        snprintf(cand, sizeof(cand), "%s/cover.jpg", dir);
        if (sd_try_load_jpg_file(cand)) g_sd.has_cover = 1;
    }
    if (!g_sd.has_cover && dir[0]) {
        snprintf(cand, sizeof(cand), "%s/folder.jpg", dir);
        if (sd_try_load_jpg_file(cand)) g_sd.has_cover = 1;
    }
    return 1;
}

static int sd_media_pick_lyric(uint32_t pos_ms, const char **out_cur, const char **out_next) {
    if (g_sd.lrc_count <= 0) return 0;
    int lo = 0, hi = g_sd.lrc_count - 1, idx = -1;
    while (lo <= hi) {
        const int mid = (lo + hi) >> 1;
        if (g_sd.lrc[mid].t_ms <= pos_ms) { idx = mid; lo = mid + 1; }
        else hi = mid - 1;
    }
    const int base = (idx >= 0) ? idx : 0;
    const sd_lrc_line_t *cur = &g_sd.lrc[base];
    *out_cur = cur->text[0] ? cur->text : "♪";
    if (cur->trans[0]) *out_next = cur->trans;
    else if (base + 1 < g_sd.lrc_count) *out_next = g_sd.lrc[base + 1].text;
    else *out_next = "";
    return 1;
}

#endif /* SD_MEDIA_H */
