/* SPDX-License-Identifier: MIT
 *
 * AirDVR: the recordings on the goggles' SD card in a browser on the same network. README.txt says what it is for
 * and has the line that compiles it; films.h reads the card; page.html is what the browser shows.
 *
 * What it keeps to:
 * - It listens only after a tap on "Start / stop sharing", and only on the Wi-Fi's own address. It never begins by itself, and it
 *   stops when a drone links, the Wi-Fi or the card goes, nobody uses it for a while, or somebody guesses at the code.
 * - It only reads, and only films in the card's folder DCIM. There is no request that changes or deletes anything.
 * - Everything but the empty page needs the code from the goggles' screen, a new one each time.
 * - It has a file of the card open only while it is being sent. HaloOS takes the card out and puts it back (in software) after
 *   a recording, and an open file would be in its way. So while something is written to the card, all transfers stop.
 * - It holds itself to 40 % of one processor core; HaloOS switches a mod off at 60 %.
 *
 * One thread, one loop: every connection is one request, its answer, and the end. */
#define _GNU_SOURCE
#include "halo_mod.h"
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include "films.h"

#ifdef DVR_TEST          /* the test (plugins/halo_os/tests/mods/dvr_wifi_test.py) runs it on another machine */
#define PLACE(name, normal) (getenv(name) ? getenv(name) : (normal))
#else
#define PLACE(name, normal) (normal)
#endif
#define ROOT       PLACE("DVR_ROOT", "/mnt/media_rw/sdcard0")
#define MOUNTS     PLACE("DVR_MOUNTS", "/proc/mounts")
#define WIFI       PLACE("DVR_IF", "wlan0")
#define FIRST_PORT atoi(PLACE("DVR_PORT", "8080"))  /* not 80: the goggles refuse a HaloOS program every port below 1024 */
#define QUIET_S    atoi(PLACE("DVR_QUIET", "20"))   /* so long after the last change on the card it counts as at rest */
#define STALL_S    atoi(PLACE("DVR_STALL", "30"))   /* a connection on which nothing moves is closed */
#define CPU_PERCENT atoi(PLACE("DVR_CPU", "40"))
#define LOCK_S     atoi(PLACE("DVR_LOCK", "30"))    /* after five wrong codes none is taken for so long */

#define MAX_CONN    12
#define CHUNK       (128 << 10)
#define NEO_MODE    15       /* HALO_GUI's mode with a DJI Neo: the Wi-Fi is the drone's then */

typedef struct {
    int fd, file;            /* file: the film that is being sent, -1 = none */
    int got, sending;
    char in[4096];
    char *out;               /* the head of the answer, with a short body behind it */
    size_t out_n, out_at;
    off_t at, end;           /* what is still to come from the file */
    double moved;            /* when something last went over it */
} conn;

static conn g_conn[MAX_CONN];
static int g_listen = -1, g_port, g_wrong;
static struct in_addr g_addr;
static char g_code[8], g_key[33];             /* the code on the screen; what a browser that knew it gets as its cookie */
static film *g_films, *g_spare;
static int g_n;
static double g_used, g_written, g_wait_code;  /* last used; last change on the card; no codes are taken before this */
static char g_page[32768];
static int g_page_n;

static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* ---- the goggles' side ---- */

static int wifi_address(struct in_addr *a) {
    struct ifreq r;
    memset(&r, 0, sizeof(r));
    snprintf(r.ifr_name, sizeof(r.ifr_name), "%s", WIFI);
    r.ifr_addr.sa_family = AF_INET;
    const int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return 0;
    const int ok = ioctl(s, SIOCGIFADDR, &r) == 0;
    close(s);
    if (!ok) return 0;
    *a = ((struct sockaddr_in *)&r.ifr_addr)->sin_addr;
    return a->s_addr != 0 && a->s_addr != inet_addr("192.168.2.1");   /* that one the driver sets, without a network */
}
static int card_there(void) {
    char line[1024], want[128];
    int there = 0;
    snprintf(want, sizeof(want), " %s ", ROOT);
    FILE *f = fopen(MOUNTS, "re");
    if (!f) return 0;
    while (!there && fgets(line, sizeof(line), f)) there = strstr(line, want) != NULL;
    fclose(f);
    return there;
}
/* why nothing can be shared now, NULL = it can */
static const char *hindrance(struct in_addr *a) {
    char v[8];
    if (hm_gui("mode", v, sizeof(v)) && atoi(v) == NEO_MODE) return "Not with the Neo";
    if (hm_gui("link", v, sizeof(v)) && !strcmp(v, "1")) return "Off: drone linked";
    if (!wifi_address(a)) return "Off: no Wi-Fi";
    if (!card_there()) return "Off: no SD card";
    return NULL;
}
static double idle_limit(void) {
    char v[16];
    hm_setting("idle", v, sizeof(v));
#ifdef DVR_TEST
    if (getenv("DVR_IDLE")) return atoi(getenv("DVR_IDLE"));
#endif
    return !strcmp(v, "10 min") ? 600 : !strcmp(v, "1 hour") ? 3600 : 1800;
}

/* ---- connections ---- */

static void conn_end(conn *c) {
    if (c->fd >= 0) close(c->fd);
    if (c->file >= 0) close(c->file);
    free(c->out);
    memset(c, 0, sizeof(*c));
    c->fd = c->file = -1;
}
/* the answer: a head, and `n` bytes of `body` (NULL: they come from the file, or there are none) */
static void answer(conn *c, const char *status, const char *type, const char *more, const char *body, off_t n) {
    char head[1024];
    const int only_head = !strncmp(c->in, "HEAD ", 5);
    const int h = snprintf(head, sizeof(head),
        "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %lld\r\nConnection: close\r\n"
        "X-Content-Type-Options: nosniff\r\nReferrer-Policy: no-referrer\r\n%s\r\n", status, type, (long long)n, more);
    const size_t b = body && !only_head ? (size_t)n : 0;
    c->sending = 1;
    if (h < 0 || h >= (int)sizeof(head) || !(c->out = malloc((size_t)h + b))) { c->out_n = 0; c->at = c->end = 0; return; }
    memcpy(c->out, head, (size_t)h);
    if (b) memcpy(c->out + h, body, b);
    c->out_n = (size_t)h + b;
    if (only_head) c->end = c->at;
}
static void say(conn *c, const char *status, const char *text) {
    answer(c, status, "text/plain; charset=utf-8", "Cache-Control: no-store\r\n", text, (off_t)strlen(text));
}

/* The value of a header line, "" = not there */
static void header(const char *req, const char *name, char *out, size_t cap) {
    const size_t n = strlen(name);
    out[0] = 0;
    for (const char *p = strstr(req, "\r\n"); p && strncmp(p, "\r\n\r\n", 4); p = strstr(p + 2, "\r\n")) {
        const char *l = p + 2;
        if (strncasecmp(l, name, n) || l[n] != ':') continue;
        l += n + 1;
        l += strspn(l, " \t");
        size_t k = strcspn(l, "\r\n");
        if (k >= cap) return;           /* longer than anything we would ask for: as if it was not there */
        memcpy(out, l, k);
        out[k] = 0;
        return;
    }
}
/* Two texts of the same length, compared in the same time wherever they differ */
static int same(const char *a, const char *b, size_t n) {
    unsigned char d = 0;
    if (strlen(a) != n || strlen(b) != n) return 0;
    for (size_t i = 0; i < n; i++) d |= (unsigned char)(a[i] ^ b[i]);
    return !d;
}
static int knows_code(const char *req) {
    char v[1024];
    header(req, "Cookie", v, sizeof(v));
    for (char *save, *p = strtok_r(v, "; ", &save); p; p = strtok_r(NULL, "; ", &save))
        if (!strncmp(p, "dvr=", 4) && same(p + 4, g_key, 32)) return 1;
    return 0;
}

static void login(conn *c, const char *body) {
    char more[128];
    if (now_s() < g_wait_code) { say(c, "429 Too Many Requests", "Too many wrong codes. Wait half a minute."); return; }
    if (!same(body, g_code, 6)) {
        g_wrong++;                      /* 25 tries for a million codes, then the loop stops sharing */
        if (g_wrong % 5 == 0) g_wait_code = now_s() + LOCK_S;
        say(c, "403 Forbidden", "That is not the code on the goggles.");
        return;
    }
    snprintf(more, sizeof(more), "Set-Cookie: dvr=%s; Path=/; HttpOnly; SameSite=Strict\r\nCache-Control: no-store\r\n", g_key);
    g_used = now_s();                   /* and every byte of a film; an open page that only asks for the list is not use */
    answer(c, "200 OK", "text/plain", more, "ok", 2);
}

/* The films as JSON, the newest first. The names have only signs that need no care (films.h). Looking into films takes a moment
 * each: after 0.2 s the rest waits for the next question ("more"), so that nothing else stands still */
static void list(conn *c, int resting) {
    const size_t cap = (size_t)g_n * 200 + 100;
    char *t = malloc(cap);
    const double start = now_s();
    int more = 0;
    size_t at;
    if (!t) { say(c, "500 Internal Server Error", "Not enough memory."); return; }
    at = (size_t)snprintf(t, cap, "{\"resting\":%s,\"films\":[", resting ? "true" : "false");
    for (int i = g_n - 1; i >= 0; i--) {
        film *f = &g_films[i];
        char when[24] = "";
        struct tm d;
        if (!f->looked && now_s() - start > 0.2) more = 1;
        else if (!f->looked && resting) {
            const int fd = film_open(ROOT, f->path);
            if (fd >= 0) { look_into(fd, f); close(fd); }
        }
        /* the goggles' clock starts in the past until something sets it: no day is better than a wrong one */
        if (localtime_r(&f->changed, &d) && d.tm_year + 1900 >= 2024) strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &d);
        at += (size_t)snprintf(t + at, cap - at, "%s{\"p\":\"%s\",\"s\":%lld,\"d\":%u,\"t\":\"%s\",\"w\":%d,\"j\":%d}", i < g_n - 1 ? "," : "",
                               f->path, (long long)f->size, f->seconds, when, f->looked ? f->whole : -1, f->jpg != 0);
    }
    at += (size_t)snprintf(t + at, cap - at, "],\"more\":%s}", more ? "true" : "false");
    answer(c, "200 OK", "application/json", "Cache-Control: no-store\r\n", t, (off_t)at);
    free(t);
}

/* "bytes=A-B", "bytes=A-" or "bytes=-N": 1 = a part (*a to *z, z not included), 0 = no such line or one we may pass over,
 * -1 = a part the file has not */
static int range(const char *v, off_t size, off_t *a, off_t *z) {
    char *e;
    if (strncmp(v, "bytes=", 6) || strchr(v, ',')) return 0;
    v += 6;
    if (*v == '-') {
        if (v[1] < '0' || v[1] > '9') return 0;
        const long long n = strtoll(v + 1, &e, 10);
        if (*e) return 0;
        if (n == 0 || size == 0) return -1;
        *a = n < size ? size - n : 0;
        *z = size;
        return 1;
    }
    if (*v < '0' || *v > '9') return 0;
    const long long from = strtoll(v, &e, 10);
    if (*e++ != '-') return 0;
    long long to = size - 1;
    if (*e) {
        if (*e < '0' || *e > '9') return 0;
        to = strtoll(e, &e, 10);
        if (*e || to < from) return 0;
    }
    if (from >= size) return -1;
    *a = from;
    *z = to < size - 1 ? to + 1 : size;
    return 1;
}

/* kind: 'f' to keep, 'v' to watch, 't' its preview picture */
static void send_film(conn *c, char kind, const char *path) {
    char more[400], v[64];
    const film *f = NULL;
    film key;
    if (strlen(path) < sizeof(key.path)) {      /* only what is in our own list: the name is never put together from the request */
        strcpy(key.path, path);
        f = bsearch(&key, g_films, (size_t)g_n, sizeof(*f), by_path);
    }
    if (!f || (kind == 't' && !f->jpg)) { say(c, "404 Not Found", "This film is not on the card any more."); return; }
    if (kind != 't' && f->looked && !f->whole) { say(c, "409 Conflict", "This film was never finished."); return; }
    c->file = film_open(ROOT, f->path);
    if (c->file < 0) { say(c, "404 Not Found", "This film cannot be read."); return; }
    const off_t start = kind == 't' ? f->jpg : 0, size = kind == 't' ? (off_t)f->jpg_size : f->size;
    off_t a = 0, z = size;
    header(c->in, "Range", v, sizeof(v));
    const int part = range(v, size, &a, &z);
    if (part < 0) {
        close(c->file);
        c->file = -1;
        snprintf(more, sizeof(more), "Content-Range: bytes */%lld\r\n", (long long)size);
        answer(c, "416 Range Not Satisfiable", "text/plain", more, "", 0);
        return;
    }
    int n = snprintf(more, sizeof(more), "Accept-Ranges: bytes\r\nCache-Control: private, max-age=%d\r\n", kind == 't' ? 86400 : 0);
    if (part) n += snprintf(more + n, sizeof(more) - (size_t)n, "Content-Range: bytes %lld-%lld/%lld\r\n", (long long)a, (long long)z - 1, (long long)size);
    if (kind == 'f') snprintf(more + n, sizeof(more) - (size_t)n, "Content-Disposition: attachment; filename=\"%s\"\r\n", strchr(f->path, '/') + 1);
    c->at = start + a;
    c->end = start + z;
    answer(c, part ? "206 Partial Content" : "200 OK", kind == 't' ? "image/jpeg" : kind == 'v' ? "video/mp4" : "video/quicktime", more, NULL, z - a);
}

/* A whole request is there */
static void request(conn *c, const char *body, int resting) {
    char host[64], own[32], own_port[40], path[128];
    const int post = !strncmp(c->in, "POST ", 5);
    if (!post && strncmp(c->in, "GET ", 4) && strncmp(c->in, "HEAD ", 5)) { say(c, "405 Method Not Allowed", "Not here."); return; }
    /* The address has to be the one on the goggles: a web page elsewhere cannot get in under a name of its own */
    header(c->in, "Host", host, sizeof(host));
    snprintf(own, sizeof(own), "%s", inet_ntoa(g_addr));
    snprintf(own_port, sizeof(own_port), "%s:%d", own, g_port);
    if (strcmp(host, own_port) && (g_port != 80 || strcmp(host, own))) { say(c, "403 Forbidden", "Open the address shown on the goggles."); return; }

    const char *p = strchr(c->in, ' ') + 1;
    const size_t n = strcspn(p, " ?\r\n");       /* what stands behind a ? is only there for the browser's own memory */
    if (n >= sizeof(path)) { say(c, "404 Not Found", "Nothing here."); return; }
    memcpy(path, p, n);
    path[n] = 0;

    if (post) {
        if (strcmp(path, "/login")) say(c, "405 Method Not Allowed", "Not here.");
        else login(c, body);
    } else if (!strcmp(path, "/")) {
        answer(c, "200 OK", "text/html; charset=utf-8", "Cache-Control: no-store\r\nContent-Security-Policy: default-src 'none'; "
               "style-src 'unsafe-inline'; script-src 'unsafe-inline'; img-src 'self' data:; media-src 'self'; connect-src 'self'; "
               "base-uri 'none'; form-action 'none'; frame-ancestors 'none'\r\n", g_page, g_page_n);
    } else if (strcmp(path, "/list") && strncmp(path, "/f/", 3) && strncmp(path, "/v/", 3) && strncmp(path, "/t/", 3)) {
        say(c, "404 Not Found", "Nothing here.");
    } else if (!knows_code(c->in)) {
        say(c, "401 Unauthorized", "The code on the goggles is needed.");
    } else {
        if (!strcmp(path, "/list")) list(c, resting);
        else if (!resting) say(c, "503 Service Unavailable", "The goggles are writing to the card. Try again in a moment.");
        else send_film(c, path[1], path + 3);
    }
}

/* Something came in. 0 = the connection is over */
static int conn_read(conn *c, int resting) {
    char v[16];
    const ssize_t k = recv(c->fd, c->in + c->got, sizeof(c->in) - 1 - (size_t)c->got, 0);
    if (k <= 0) return k < 0 && (errno == EAGAIN || errno == EINTR);
    c->got += (int)k;
    c->in[c->got] = 0;
    char *end = strstr(c->in, "\r\n\r\n");
    if (!end) {
        if (c->got == (int)sizeof(c->in) - 1 || strlen(c->in) != (size_t)c->got) say(c, "400 Bad Request", "Not understood.");
        return 1;
    }
    char *body = end + 4;
    header(c->in, "Content-Length", v, sizeof(v));
    const int want = atoi(v);
    if (want < 0 || want > 64) { say(c, "413 Content Too Large", "Too long."); return 1; }
    if (c->got - (int)(body - c->in) < want) return 1;                /* the rest of it is still to come */
    body[want] = 0;
    request(c, body, resting);
    return 1;
}
/* There is room for more. 0 = all is sent, or it broke off */
static int conn_write(conn *c) {
    static char buf[CHUNK];
    ssize_t k;
    if (c->out_at < c->out_n) {
        k = send(c->fd, c->out + c->out_at, c->out_n - c->out_at, MSG_NOSIGNAL);
        if (k > 0) c->out_at += (size_t)k;
    } else {
        if (c->at >= c->end || c->file < 0) return 0;
        const size_t n = c->end - c->at < CHUNK ? (size_t)(c->end - c->at) : CHUNK;
        const ssize_t r = pread(c->file, buf, n, c->at);
        if (r <= 0) return 0;                                         /* the card is gone: the browser sees that it is not whole */
        k = send(c->fd, buf, (size_t)r, MSG_NOSIGNAL);
        if (k > 0) { c->at += k; g_used = now_s(); }
    }
    if (k < 0) return errno == EAGAIN || errno == EINTR;
    c->moved = now_s();
    return 1;
}
static void conn_new(void) {
    const int fd = accept4(g_listen, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) return;
    for (int i = 0; i < MAX_CONN; i++) if (g_conn[i].fd < 0) {
        g_conn[i].fd = fd;
        g_conn[i].moved = now_s();
        return;
    }
    close(fd);
}

/* ---- sharing ---- */

static int share_start(void) {
    unsigned char r[20];
    struct sockaddr_in a;
    const int one = 1;
    if (getrandom(r, sizeof(r), 0) != sizeof(r)) return 0;
    snprintf(g_code, sizeof(g_code), "%06u", (unsigned)(be32(r + 16) % 1000000));
    for (int i = 0; i < 16; i++) snprintf(g_key + 2 * i, 3, "%02x", r[i]);
    g_listen = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (g_listen < 0) return 0;
    setsockopt(g_listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr = g_addr;
    for (g_port = FIRST_PORT; ; g_port++) {      /* the next ones if it is taken */
        a.sin_port = htons((uint16_t)g_port);
        if (bind(g_listen, (struct sockaddr *)&a, sizeof(a)) == 0) break;
        if (g_port - FIRST_PORT >= 9) { printf("no port: %s\n", strerror(errno)); close(g_listen); g_listen = -1; return 0; }
    }
    if (listen(g_listen, 16) != 0) { close(g_listen); g_listen = -1; return 0; }
    g_wrong = 0;
    g_wait_code = 0;
    g_used = now_s();
    g_n = 0;
    return 1;
}
static void share_stop(const char *why) {
    if (g_listen < 0) return;
    printf("sharing stopped: %s\n", why);
    for (int i = 0; i < MAX_CONN; i++) conn_end(&g_conn[i]);
    close(g_listen);
    g_listen = -1;
    g_n = 0;
    memset(g_code, 0, sizeof(g_code));
    memset(g_key, 0, sizeof(g_key));
}
/* what the menu's rows and the lines on the screen say */
static void show(const char *state) {
    static char was[128];
    char at[32] = "-", text[128] = "";
    if (g_listen >= 0) {
        if (g_port == 80) snprintf(at, sizeof(at), "%s", inet_ntoa(g_addr));
        else snprintf(at, sizeof(at), "%s:%d", inet_ntoa(g_addr), g_port);
        snprintf(text, sizeof(text), "fg|%s\naccent|Code %.3s %.3s\nmuted|%s\n", at, g_code, g_code + 3, state);
    }
    hm_status("state", "%s", state);
    hm_status("address", "%s", at);
    if (g_listen >= 0) hm_status("code", "%.3s %.3s", g_code, g_code + 3);
    else hm_status("code", "-");
    if (strcmp(text, was) && hm_write("text", text)) strcpy(was, text);
}

/* No more than CPU_PERCENT of a core, second by second: what is over it is slept off */
static void hold_back(void) {
    static double from, cpu_from;
    struct timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    const double cpu = (double)t.tv_sec + (double)t.tv_nsec / 1e9, now = now_s();
    const double over = (cpu - cpu_from) * 100 / CPU_PERCENT - (now - from);
    if (over > 0.01) hm_wait(over > 1 ? 1000 : (int)(over * 1000));
    if (now - from >= 1) { from = now; cpu_from = cpu; }
}

int main(void) {
    char path[512], key[32], state[32] = "Off";
    double look_card = 0, look_state = 0;
    if (!hm_start()) return 1;
    snprintf(path, sizeof(path), "%s/page.html", getenv("HALO_MOD_DIR") ? getenv("HALO_MOD_DIR") : ".");
    g_page_n = hm_read(path, g_page, sizeof(g_page));
    g_films = calloc(MAX_FILMS, sizeof(*g_films));
    g_spare = calloc(MAX_FILMS, sizeof(*g_spare));
    if (g_page_n <= 0 || g_page_n >= (int)sizeof(g_page) - 1 || !g_films || !g_spare) { fprintf(stderr, "page.html or memory is missing\n"); return 1; }
    for (int i = 0; i < MAX_CONN; i++) g_conn[i].fd = g_conn[i].file = -1;
    show(state);

    while (!hm_stopping) {
        double now = now_s();
        if (now >= look_state) {                 /* twice a second: taps, and whether sharing may go on */
            struct in_addr a;
            look_state = now + 0.5;
            while (hm_action(key, sizeof(key))) {
                if (strcmp(key, "share")) continue;
                if (g_listen >= 0) { share_stop("by the pilot"); strcpy(state, "Off"); continue; }
                const char *no = hindrance(&g_addr);
                if (no) { snprintf(state, sizeof(state), "%s", no); continue; }
                if (!share_start()) { strcpy(state, "Did not start"); continue; }
                printf("sharing\n");
                g_written = now - QUIET_S + 4;   /* two looks at the card first: is something being written? */
                look_card = 0;
            }
            if (g_listen >= 0) {
                const char *no = hindrance(&a);
                if (!no && a.s_addr != g_addr.s_addr) no = "Off: Wi-Fi changed";
                if (!no && g_wrong >= 25) no = "Off: wrong codes";
                if (!no && now - g_used > idle_limit()) no = "Off: not used";
                if (no) { share_stop(no); snprintf(state, sizeof(state), "%s", no); }
            }
        }
        if (g_listen < 0) {
            show(state);
            hm_wait(500);
            continue;
        }
        if (now >= look_card) {
            int grown;
            const int first = look_card == 0;
            const int n = films_read(ROOT, g_films, g_n, g_spare, &grown);
            film *f = g_films;
            g_films = g_spare;
            g_spare = f;
            g_n = n;
            if (first) {                         /* a film from just now: HaloOS may be about to take the card out for a moment */
                const time_t t = time(NULL);
                for (int i = grown = 0; i < n; i++) if (g_films[i].changed <= t && t - g_films[i].changed < QUIET_S) grown = 1;
            }
            if (grown) g_written = now;
            look_card = now + 2;
        }
        const int resting = now - g_written >= QUIET_S;
        int busy = 0;
        struct pollfd p[MAX_CONN + 1];
        int who[MAX_CONN + 1], np = 0, open_conns = 0;
        for (int i = 0; i < MAX_CONN; i++) {
            conn *c = &g_conn[i];
            if (c->fd < 0) continue;
            /* what comes from the card stops at once when something is written there; the browser can go on later (Range) */
            if ((c->file >= 0 && !resting) || now - c->moved > STALL_S) { conn_end(c); continue; }
            open_conns++;
            busy += c->file >= 0;
            p[np] = (struct pollfd){ c->fd, c->sending ? POLLOUT : POLLIN, 0 };
            who[np++] = i;
        }
        if (open_conns < MAX_CONN) { p[np] = (struct pollfd){ g_listen, POLLIN, 0 }; who[np++] = -1; }
        if (!resting) strcpy(state, "Card is busy");
        else if (busy) snprintf(state, sizeof(state), "Sending %d", busy);
        else strcpy(state, "On");
        show(state);
        if (poll(p, (nfds_t)np, 500) <= 0) continue;
        for (int i = 0; i < np; i++) {
            if (!p[i].revents) continue;
            if (who[i] < 0) { conn_new(); continue; }
            conn *c = &g_conn[who[i]];
            if (!(c->sending ? conn_write(c) : conn_read(c, resting))) conn_end(c);
        }
        hold_back();
    }
    share_stop("the mod ends");
    strcpy(state, "Off");
    show(state);
    return 0;
}
