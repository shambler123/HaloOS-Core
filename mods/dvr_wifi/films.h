/* SPDX-License-Identifier: MIT
 *
 * films.h: the recordings on the card. It only reads: names, sizes, and of each film its length and its preview picture.
 * Part of dvr_wifi.c. */
#include <dirent.h>
#include <sys/types.h>

#define MAX_FILMS 3000   /* DJI starts a new folder after 999 */

typedef struct {
    char path[88];       /* "100MEDIA/DJI_0001.MOV": the folder in DCIM and the file */
    off_t size;
    time_t changed;
    int looked, whole;   /* whole: its index is there. A film that is being written, or was cut off, has none */
    unsigned seconds;
    off_t jpg;           /* where the preview picture is, 0 = there is none */
    unsigned jpg_size;
} film;

/* Names go into a web page and come back from it. Only these signs, so none of them can mean anything in between; no dot
 * in front, so no "..", and nothing hidden. */
static int name_ok(const char *s) {
    const size_t n = strlen(s);
    return n > 0 && n < 40 && *s != '.' && strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-.") == n;
}
static int film_name(const char *s) {
    const char *dot = strrchr(s, '.');
    return name_ok(s) && dot && (!strcasecmp(dot, ".mov") || !strcasecmp(dot, ".mp4"));
}

static uint32_t be32(const unsigned char *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* The next box of a film between `at` and `end`: its name, where its content begins and where it ends. 0 = no more, or damaged */
static int box(int fd, off_t at, off_t end, char name[5], off_t *from, off_t *to) {
    unsigned char h[16];
    if (end - at < 8 || pread(fd, h, 8, at) != 8) return 0;
    uint64_t n = be32(h);
    int head = 8;
    if (n == 1) {        /* over 4 GB: the size stands behind the name */
        if (end - at < 16 || pread(fd, h + 8, 8, at + 8) != 8) return 0;
        n = (uint64_t)be32(h + 8) << 32 | be32(h + 12);
        head = 16;
    }
    if (n < (uint64_t)head || n > (uint64_t)(end - at)) return 0;   /* also 0, "up to the end": a film that is not finished */
    memcpy(name, h + 4, 4);
    name[4] = 0;
    *from = at + head;
    *to = at + (off_t)n;
    return 1;
}
/* The content of the box `want` between *from and *to. At most 64 boxes are looked at, so no file keeps us busy */
static int find_box(int fd, const char *want, off_t *from, off_t *to) {
    char name[5];
    off_t at = *from, a, b;
    for (int i = 0; i < 64 && box(fd, at, *to, name, &a, &b); i++, at = b)
        if (!strcmp(name, want)) { *from = a; *to = b; return 1; }
    return 0;
}

/* Is the film whole, how long is it, and where is the picture DJI's own list shows (moov/udta/meta/ilst/snal/data)? */
static void look_into(int fd, film *f) {
    unsigned char b[32];
    off_t from = 0, to = f->size, a, z;
    f->looked = 1;
    f->whole = f->seconds = f->jpg_size = 0;
    f->jpg = 0;
    if (!find_box(fd, "moov", &from, &to)) return;
    f->whole = 1;
    a = from; z = to;
    if (find_box(fd, "mvhd", &a, &z) && z - a >= 32 && pread(fd, b, 32, a) == 32) {
        const uint32_t scale = be32(b + (b[0] ? 20 : 12));
        const uint64_t length = b[0] ? (uint64_t)be32(b + 24) << 32 | be32(b + 28) : be32(b + 16);
        if (scale && length / scale < 360000) f->seconds = (unsigned)(length / scale);
    }
    a = from; z = to;
    if (!find_box(fd, "udta", &a, &z) || !find_box(fd, "meta", &a, &z)) return;
    if (pread(fd, b, 8, a) == 8 && memcmp(b + 4, "hdlr", 4)) a += 4;   /* MP4 has four bytes here, QuickTime has not */
    if (!find_box(fd, "ilst", &a, &z) || !find_box(fd, "snal", &a, &z) || !find_box(fd, "data", &a, &z)) return;
    if (z - a < 12 || z - a > (4 << 20) || pread(fd, b, 11, a) != 11 || memcmp(b + 8, "\xFF\xD8\xFF", 3)) return;   /* a JPEG? */
    f->jpg = a + 8;
    f->jpg_size = (unsigned)(z - a - 8);
}

/* Opens ROOT/DCIM/<path>, a plain file and nothing else. path is one of ours: two names with a slash between */
static int film_open(const char *root, const char *path) {
    char p[256];
    struct stat st;
    snprintf(p, sizeof(p), "%s/DCIM/%s", root, path);
    const int fd = open(p, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd >= 0 && (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))) { close(fd); return -1; }
    return fd;
}

static int by_path(const void *a, const void *b) { return strcmp(((const film *)a)->path, ((const film *)b)->path); }

/* Reads the names on the card into `now` (room for MAX_FILMS) and takes over from `old` (sorted) what is known of the same
 * file. Returns how many. *grown = 1 when a file is new or has another size than before: somebody is writing. */
static int films_read(const char *root, const film *old, int n_old, film *now, int *grown) {
    char p[256];
    int n = 0;
    *grown = 0;
    snprintf(p, sizeof(p), "%s/DCIM", root);
    DIR *top = opendir(p);
    if (!top) return 0;
    for (struct dirent *d; n < MAX_FILMS && (d = readdir(top));) {
        if (!name_ok(d->d_name)) continue;
        snprintf(p, sizeof(p), "%s/DCIM/%s", root, d->d_name);
        const int fd = open(p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        DIR *in = fd < 0 ? NULL : fdopendir(fd);
        if (!in) { if (fd >= 0) close(fd); continue; }
        for (struct dirent *e; n < MAX_FILMS && (e = readdir(in));) {
            struct stat st;
            if (!film_name(e->d_name) || fstatat(fd, e->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode)) continue;
            film *f = &now[n++];
            memset(f, 0, sizeof(*f));
            snprintf(f->path, sizeof(f->path), "%s/%s", d->d_name, e->d_name);
            f->size = st.st_size;
            f->changed = st.st_mtime;
        }
        closedir(in);
    }
    closedir(top);
    qsort(now, (size_t)n, sizeof(*now), by_path);
    for (int i = 0, j = 0; i < n; i++) {
        while (j < n_old && strcmp(old[j].path, now[i].path) < 0) j++;
        const film *was = j < n_old && !strcmp(old[j].path, now[i].path) ? &old[j] : NULL;
        if (!was || was->size != now[i].size) *grown = 1;
        else if (was->changed == now[i].changed) now[i] = *was;
    }
    return n;
}
