/* Navidrome jukebox plugin for Harmony-NG.
 *
 * Navidrome plays music itself in jukebox mode (ND_JUKEBOX_ENABLED=true): out of the audio
 * output of the machine it runs on, through mpv. This plugin drives that jukebox over the
 * Subsonic API (/rest/jukeboxControl, token authentication: md5(password + salt)):
 * play, pause, next, previous, shuffle, a queue of random songs, favourites, a playlist or an
 * album. The volume goes to a Yamaha MusicCast receiver when one is set (Yamaha Extended
 * Control, plain HTTP), else to the jukebox's own gain.
 *
 * The Hub's remotes cannot show what a plugin reports, so the plugin serves a now-playing page
 * itself (album art, title, artist, progress, transport keys and a volume slider) on
 * http://<hub>:<web_port>/, for a phone or a tablet next to the remote.
 *
 * The Hub sends a device's settings with each command only: the last settings are kept in
 * HARMONY_PLUGIN_DATA/config.json (written when they change) so that the page works after a
 * restart of the plugin before the first key press.
 *
 * Rules of the Hub (docs/PLUGINS.md in harmony-ng): stay in the foreground, one poll() loop,
 * bounded network timeouts. */
#include <stdarg.h>
#include <sys/socket.h> /* first: on Linux MSG_NOSIGNAL is an enum value defined here */
#ifndef MSG_NOSIGNAL    /* host builds on macOS, which has none */
#define MSG_NOSIGNAL 0
#endif
#include "plugin.h"
#include "tls.h"
#include "navidrome_page.h"

#define ID "navidrome"
#ifndef HTTP_MS
#define HTTP_MS 3000
#endif
#define JSON_MAX (768 * 1024) /* a jukebox queue of a few thousand songs */
#define COVER_MAX (1024 * 1024)
#define CACHE_MS 900          /* the page polls every 2 s: one Navidrome request per poll */
#define DEFAULT_WEB_PORT 8790
#ifndef YAMAHA_PORT
#define YAMAHA_PORT 80 /* tests: a fake receiver on another port */
#endif

typedef struct {
    int https;
    char host[128];
    int port;
    char base[160]; /* path prefix of Navidrome behind a reverse proxy, "" when none */
} target_t;

typedef struct {
    char url[256], user[128], pass[128];
    char yhost[64], yzone[16], yinput[32];
    int ystep, random_count, web_port, tls_any;
} cfg_t;

typedef struct {
    char *buf; /* body, NUL-terminated */
    size_t len;
    int code;
    char ctype[64];
} resp_t;

typedef struct {
    int valid, playing, index, count, position, duration;
    int gain; /* percent */
    char title[192], artist[160], album[160], cover[96];
    uint64_t at;
} jb_t;

typedef struct {
    int valid, on, volume, max, muted;
    uint64_t at;
} ystate_t;

static const char *g_data;
static cfg_t g_cfg;
static int g_have;      /* g_cfg holds a usable URL and user */
static target_t g_nd;   /* Navidrome, from g_cfg.url */
static jb_t g_jb;
static ystate_t g_y;
static int g_ymax;      /* the Yamaha zone's highest volume step, 0 until read */
static int g_saved_gain = 50;
static char g_err[200], g_yerr[200];
static int g_lfd = -1, g_lport;

/* ---------------------------------------------------------------- small helpers */

static void set_err(char *dst, const char *fmt, ...) {
    char e[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e, sizeof(e), fmt, ap);
    va_end(ap);
    if (strcmp(e, dst) != 0) printf("[-] " ID ": %s\n", e); /* once, not at each page poll */
    snprintf(dst, 200, "%s", e);
}

static void urlenc(const char *in, char *out, size_t sz) {
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 4 < sz; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '-' ||
            *p == '_' || *p == '.' || *p == '~') {
            out[o++] = (char)*p;
        } else {
            out[o++] = '%';
            out[o++] = hex[*p >> 4];
            out[o++] = hex[*p & 15];
        }
    }
    out[o] = '\0';
}

static void urldec(const char *in, size_t n, char *out, size_t sz) {
    size_t o = 0;
    for (size_t i = 0; i < n && in[i] && o + 1 < sz; i++) {
        if (in[i] == '%' && i + 2 < n && plg_hex_nibble(in[i + 1]) >= 0 && plg_hex_nibble(in[i + 2]) >= 0) {
            out[o++] = (char)(plg_hex_nibble(in[i + 1]) * 16 + plg_hex_nibble(in[i + 2]));
            i += 2;
        } else {
            out[o++] = in[i] == '+' ? ' ' : in[i];
        }
    }
    out[o] = '\0';
}

/* Value of name in a query string ("a=1&b=2"), URL-decoded; "" when missing */
static void query_param(const char *q, const char *name, char *out, size_t sz) {
    size_t nl = strlen(name);
    out[0] = '\0';
    for (const char *p = q; p && *p;) {
        const char *amp = strchr(p, '&');
        size_t len = amp ? (size_t)(amp - p) : strlen(p);
        if (len > nl && strncmp(p, name, nl) == 0 && p[nl] == '=') {
            urldec(p + nl + 1, len - nl - 1, out, sz);
            return;
        }
        p = amp ? amp + 1 : NULL;
    }
}

/* Only letters, digits, '_' and '-' kept: the value goes into a URL path or query */
static void keep_word(char *s) {
    char *o = s;
    for (char *p = s; *p; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '-') {
            *o++ = *p;
        }
    }
    *o = '\0';
}

/* ---------------------------------------------------------------- JSON walking */
/* Navidrome's answers are larger than the flat key search of plugin.h handles (the queue is an
 * array of songs, each with its own "title"): a small walker over values instead. */

static const char *jws(const char *p) {
    while (p && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) p++;
    return p;
}

static const char *jskip_str(const char *p) {
    p++;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) p++;
        p++;
    }
    return *p ? p + 1 : p;
}

/* Past the value at p */
static const char *jskip(const char *p) {
    p = jws(p);
    if (*p == '"') return jskip_str(p);
    if (*p == '{' || *p == '[') {
        int depth = 0;
        while (*p) {
            if (*p == '"') {
                p = jskip_str(p);
                continue;
            }
            if (*p == '{' || *p == '[') depth++;
            else if ((*p == '}' || *p == ']') && --depth == 0) return p + 1;
            p++;
        }
        return p;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']') p++;
    return p;
}

/* The value of key in the object at obj, NULL when obj is no object or has no such key */
static const char *jget(const char *obj, const char *key) {
    if (!obj) return NULL;
    const char *p = jws(obj);
    if (*p != '{') return NULL;
    size_t kl = strlen(key);
    p++;
    for (;;) {
        p = jws(p);
        if (*p != '"') return NULL;
        const char *k = p + 1, *ke = jskip_str(p);
        p = jws(ke);
        if (*p != ':') return NULL;
        p = jws(p + 1);
        if ((size_t)(ke - 1 - k) == kl && strncmp(k, key, kl) == 0) return p;
        p = jws(jskip(p));
        if (*p != ',') return NULL;
        p++;
    }
}

/* Element n of the array at arr, NULL past its end */
static const char *jidx(const char *arr, int n) {
    if (!arr || n < 0) return NULL;
    const char *p = jws(arr);
    if (*p != '[') return NULL;
    p = jws(p + 1);
    if (*p == ']') return NULL;
    for (int i = 0; i < n; i++) {
        p = jws(jskip(p));
        if (*p != ',') return NULL;
        p = jws(p + 1);
    }
    return p;
}

static int jlen(const char *arr) {
    if (!arr || *jws(arr) != '[') return 0;
    int n = 0;
    while (jidx(arr, n)) n++;
    return n;
}

/* A string value with its escapes undone, or a bare token as text */
static void jstr(const char *v, char *out, size_t sz) {
    out[0] = '\0';
    if (!v) return;
    v = jws(v);
    if (*v != '"') {
        size_t i = 0;
        while (*v && *v != ',' && *v != '}' && *v != ']' && *v != ' ' && i + 1 < sz) out[i++] = *v++;
        out[i] = '\0';
        return;
    }
    /* plugin.h decodes escapes after "key": give it a key of its own */
    size_t n = (size_t)(jskip_str(v) - v);
    char *tmp = malloc(n + 8);
    if (!tmp) return;
    memcpy(tmp, "\"v\":", 4);
    memcpy(tmp + 4, v, n);
    tmp[4 + n] = '\0';
    plg_json_str(tmp, "v", out, sz);
    free(tmp);
}

/* No floating point anywhere: the stock uClibc of Harmony-NG 3 Hubs may lack it */
static long jint(const char *v, long dflt) {
    if (!v) return dflt;
    v = jws(v);
    char *end;
    long n = strtol(v, &end, 10); /* a fraction ("12.7") stops at the '.' */
    return end == v ? dflt : n;
}

/* A number from 0 to 1 ("0.75", "1", ".5") as a percentage, rounded */
static int jpct(const char *v, int dflt) {
    if (!v) return dflt;
    v = jws(v);
    if (!((*v >= '0' && *v <= '9') || *v == '.')) return dflt;
    long whole = 0, frac = 0, scale = 1;
    while (*v >= '0' && *v <= '9') whole = whole * 10 + (*v++ - '0');
    if (*v == '.') {
        v++;
        for (; *v >= '0' && *v <= '9' && scale < 1000; v++, scale *= 10) frac = frac * 10 + (*v - '0');
    }
    long pct = whole * 100 + (frac * 100 + scale / 2) / scale;
    return pct > 100 ? 100 : (int)pct;
}

static int jbool(const char *v) {
    return v && strncmp(jws(v), "true", 4) == 0;
}

/* ---------------------------------------------------------------- HTTP client */

static int io_read(int fd, tls_conn_t *t, unsigned char *b, size_t n) {
    if (t) return br_sslio_read(&t->ioc, b, n);
    for (;;) {
        ssize_t r = recv(fd, b, n, 0);
        if (r < 0 && errno == EINTR) continue;
        return r <= 0 ? -1 : (int)r;
    }
}

/* The header value of name (case ignored) in a header block, copied to out */
static int header(const char *hdrs, const char *name, char *out, size_t sz) {
    size_t nl = strlen(name);
    out[0] = '\0';
    for (const char *p = strstr(hdrs, "\r\n"); p; p = strstr(p + 2, "\r\n")) {
        if (strncasecmp(p + 2, name, nl) == 0 && p[2 + nl] == ':') {
            const char *v = p + 3 + nl;
            while (*v == ' ') v++;
            size_t i = 0;
            while (v[i] && v[i] != '\r' && i + 1 < sz) {
                out[i] = v[i];
                i++;
            }
            out[i] = '\0';
            return 1;
        }
    }
    return 0;
}

/* Chunked body decoded in place; its new length */
static size_t dechunk(char *b, size_t n) {
    size_t in = 0, out = 0;
    while (in < n) {
        unsigned long sz = strtoul(b + in, NULL, 16);
        char *nl = memchr(b + in, '\n', n - in);
        if (!nl) break;
        in = (size_t)(nl - b) + 1;
        if (sz == 0) break;
        if (sz > n - in) sz = n - in;
        memmove(b + out, b + in, sz);
        out += sz;
        in += sz;
        if (in < n && b[in] == '\r') in++;
        if (in < n && b[in] == '\n') in++;
    }
    return out;
}

/* GET path from tg (HTTP/1.0: no chunked answer from most servers, chunks decoded anyway).
 * The body goes to r (to free with resp_free), at most max bytes. The status code, -1 when
 * there was no answer. pin: an HTTPS server's key is pinned on first use. */
static int http_get(const target_t *tg, const char *path, int pin, resp_t *r, size_t max) {
    memset(r, 0, sizeof(*r));
    r->code = -1;
    int fd = plg_tcp_connect(tg->host, tg->port, HTTP_MS);
    if (fd < 0) return -1;
    tls_conn_t *t = NULL;
    if (tg->https) {
        t = malloc(sizeof(*t));
        if (!t) {
            close(fd);
            return -1;
        }
        char pin_path[320];
        snprintf(pin_path, sizeof(pin_path), "%s/pin_%s_%d", g_data, tg->host, tg->port);
        if (tls_open(t, fd, pin ? pin_path : NULL) != 0) { /* closes fd */
            free(t);
            return -1;
        }
    }
    char port[16] = "";
    if (tg->port != (tg->https ? 443 : 80)) snprintf(port, sizeof(port), ":%d", tg->port);
    size_t qsz = strlen(path) + strlen(tg->host) + 200;
    char *req = malloc(qsz);
    char *b = NULL;
    if (!req) goto done;
    int n = snprintf(req, qsz,
                     "GET %s HTTP/1.0\r\nHost: %s%s\r\nUser-Agent: Harmony-NG-Navidrome\r\nAccept-Encoding: identity\r\n"
                     "Connection: close\r\n\r\n",
                     path, tg->host, port);
    int sent = t ? tls_write(t, req, (size_t)n) == 0 : plg_send_all(fd, req, (size_t)n) == 0;
    free(req);
    if (!sent) goto done;

    size_t cap = 8192, got = 0, limit = max + 16384; /* room for the headers */
    b = malloc(cap + 1);
    if (!b) goto done;
    for (;;) {
        if (got == cap) {
            if (cap >= limit) break;
            size_t nc = cap * 2 > limit ? limit : cap * 2;
            char *nb = realloc(b, nc + 1);
            if (!nb) break;
            b = nb;
            cap = nc;
        }
        int k = io_read(fd, t, (unsigned char *)b + got, cap - got);
        if (k <= 0) break;
        got += (size_t)k;
    }
    b[got] = '\0';
    char *hend = got > 12 && strncmp(b, "HTTP/", 5) == 0 ? strstr(b, "\r\n\r\n") : NULL;
    if (!hend) goto done;
    hend[2] = '\0'; /* headers: up to and with the last header's CRLF */
    r->code = atoi(strchr(b, ' ') ? strchr(b, ' ') + 1 : "0");
    char te[32];
    int chunked = header(b, "Transfer-Encoding", te, sizeof(te)) && strstr(te, "hunked");
    header(b, "Content-Type", r->ctype, sizeof(r->ctype));
    size_t off = (size_t)(hend + 4 - b), blen = got - off;
    memmove(b, b + off, blen);
    b[blen] = '\0';
    if (chunked) blen = dechunk(b, blen);
    if (blen > max) blen = max;
    b[blen] = '\0';
    r->buf = b;
    r->len = blen;
    b = NULL;
done:
    free(b);
    if (t) {
        tls_close(t);
        free(t);
    } else {
        close(fd);
    }
    return r->code;
}

static void resp_free(resp_t *r) {
    free(r->buf);
    memset(r, 0, sizeof(*r));
}

/* ---------------------------------------------------------------- Subsonic API */

/* /rest/<method>?<auth>&<extra>, to free */
static char *sub_path(const char *method, const char *extra) {
    unsigned char rnd[6], h[16];
    char salt[13], tok[33], user[400];
    if (plg_random(rnd, sizeof(rnd)) != 0) {
        uint64_t t = plg_mono_ms() ^ (uint64_t)getpid() << 20;
        memcpy(rnd, &t, sizeof(rnd));
    }
    for (int i = 0; i < 6; i++) snprintf(salt + 2 * i, 3, "%02x", rnd[i]);
    br_md5_context m;
    br_md5_init(&m);
    br_md5_update(&m, g_cfg.pass, strlen(g_cfg.pass));
    br_md5_update(&m, salt, 12);
    br_md5_out(&m, h);
    for (int i = 0; i < 16; i++) snprintf(tok + 2 * i, 3, "%02x", h[i]);
    urlenc(g_cfg.user, user, sizeof(user));
    size_t sz = strlen(g_nd.base) + strlen(method) + strlen(user) + (extra ? strlen(extra) : 0) + 160;
    char *p = malloc(sz);
    if (p) {
        snprintf(p, sz, "%s/rest/%s?u=%s&t=%s&s=%s&v=1.16.1&c=harmony-ng&f=json%s%s", g_nd.base, method, user, tok, salt,
                 extra && extra[0] ? "&" : "", extra ? extra : "");
    }
    return p;
}

/* A Subsonic call whose answer has "status": "ok". 0 with the answer in r (resp_free it). */
static int sub_call(const char *method, const char *extra, resp_t *r) {
    memset(r, 0, sizeof(*r));
    char *path = sub_path(method, extra);
    if (!path) return -1;
    int code = http_get(&g_nd, path, !g_cfg.tls_any, r, JSON_MAX);
    free(path);
    if (code != 200 || !r->buf) {
        if (code < 0) set_err(g_err, "no answer from Navidrome at %s:%d", g_nd.host, g_nd.port);
        else set_err(g_err, "Navidrome answered HTTP %d to %s (check the URL)", code, method);
        resp_free(r);
        return -1;
    }
    const char *root = jget(r->buf, "subsonic-response");
    char st[16];
    jstr(jget(root, "status"), st, sizeof(st));
    if (strcmp(st, "ok") != 0) {
        const char *e = jget(root, "error");
        char msg[160];
        jstr(jget(e, "message"), msg, sizeof(msg));
        long ec = jint(jget(e, "code"), -1);
        const char *hint = ec == 40 ? " (wrong username or password)"
                         : ec == 50 ? " (the user may not use the jukebox: make it admin, or set ND_JUKEBOX_ADMINONLY=false)"
                         : strstr(msg, "ukebox") ? " (set ND_JUKEBOX_ENABLED=true in Navidrome)" : "";
        set_err(g_err, "Navidrome %s: %s%s", method, msg[0] ? msg : "unexpected answer", hint);
        resp_free(r);
        return -1;
    }
    g_err[0] = '\0';
    return 0;
}

static const char *sub_root(const resp_t *r) {
    return jget(r->buf, "subsonic-response");
}

/* jukeboxControl with these parameters, answer dropped */
static int jb(const char *params) {
    resp_t r;
    int rc = sub_call("jukeboxControl", params, &r);
    if (rc == 0) resp_free(&r);
    g_jb.valid = 0;
    return rc;
}

/* The jukebox queue and the song playing, cached for CACHE_MS unless forced */
static int jb_fetch(int force) {
    if (!force && g_jb.valid && plg_mono_ms() - g_jb.at < CACHE_MS) return 0;
    resp_t r;
    if (sub_call("jukeboxControl", "action=get", &r) != 0) {
        g_jb.valid = 0;
        return -1;
    }
    jb_t s;
    memset(&s, 0, sizeof(s));
    s.index = -1;
    s.gain = 50;
    const char *pl = jget(sub_root(&r), "jukeboxPlaylist");
    if (!pl) pl = jget(sub_root(&r), "jukeboxStatus");
    if (pl) {
        s.playing = jbool(jget(pl, "playing"));
        s.index = (int)jint(jget(pl, "currentIndex"), -1);
        s.position = (int)jint(jget(pl, "position"), 0);
        s.gain = jpct(jget(pl, "gain"), 50);
        const char *entries = jget(pl, "entry");
        s.count = jlen(entries);
        const char *cur = jidx(entries, s.index);
        if (cur) {
            jstr(jget(cur, "title"), s.title, sizeof(s.title));
            jstr(jget(cur, "artist"), s.artist, sizeof(s.artist));
            jstr(jget(cur, "album"), s.album, sizeof(s.album));
            jstr(jget(cur, "coverArt"), s.cover, sizeof(s.cover));
            if (!s.cover[0]) jstr(jget(cur, "id"), s.cover, sizeof(s.cover));
            s.duration = (int)jint(jget(cur, "duration"), 0);
        }
    }
    s.valid = 1;
    s.at = plg_mono_ms();
    g_jb = s;
    resp_free(&r);
    return 0;
}

/* The songs of an array of song objects become the queue, and play from the first */
static int jb_play_songs(const char *songs, const char *what) {
    int n = jlen(songs);
    if (n <= 0) {
        set_err(g_err, "%s: no songs found", what);
        return -1;
    }
    if (n > 500) n = 500;
    size_t cap = 16 + (size_t)n * 110, len;
    char *q = malloc(cap);
    if (!q) return -1;
    strcpy(q, "action=set");
    len = strlen(q);
    for (int i = 0; i < n; i++) {
        char id[96], enc[300];
        jstr(jget(jidx(songs, i), "id"), id, sizeof(id));
        if (!id[0]) continue;
        urlenc(id, enc, sizeof(enc));
        if (len + strlen(enc) + 5 >= cap) break;
        len += (size_t)snprintf(q + len, cap - len, "&id=%s", enc);
    }
    int rc = jb(q);
    free(q);
    if (rc == 0) rc = jb("action=start");
    if (rc == 0) printf("[*] " ID ": playing %d songs (%s)\n", n, what);
    return rc;
}

/* method's answer: root key, then the array key in it, played as the queue */
static int play_list(const char *method, const char *params, const char *key, const char *arr, const char *what) {
    resp_t r;
    if (sub_call(method, params, &r) != 0) return -1;
    int rc = jb_play_songs(jget(jget(sub_root(&r), key), arr), what);
    resp_free(&r);
    return rc;
}

static int play_random(void) {
    char q[32];
    snprintf(q, sizeof(q), "size=%d", g_cfg.random_count);
    return play_list("getRandomSongs", q, "randomSongs", "song", "random");
}

/* A playlist by id, else by name (case ignored) */
static int play_playlist(const char *which) {
    char enc[300], q[320];
    urlenc(which, enc, sizeof(enc));
    snprintf(q, sizeof(q), "id=%s", enc);
    if (play_list("getPlaylist", q, "playlist", "entry", which) == 0) return 0;
    resp_t r;
    if (sub_call("getPlaylists", "", &r) != 0) return -1;
    const char *lists = jget(jget(sub_root(&r), "playlists"), "playlist");
    char id[96] = "";
    for (int i = 0; jidx(lists, i); i++) {
        char name[200];
        jstr(jget(jidx(lists, i), "name"), name, sizeof(name));
        if (plg_streq(name, which)) {
            jstr(jget(jidx(lists, i), "id"), id, sizeof(id));
            break;
        }
    }
    resp_free(&r);
    if (!id[0]) {
        set_err(g_err, "no playlist named \"%s\"", which);
        return -1;
    }
    urlenc(id, enc, sizeof(enc));
    snprintf(q, sizeof(q), "id=%s", enc);
    return play_list("getPlaylist", q, "playlist", "entry", which);
}

static int play_album(const char *id) {
    char enc[300], q[320];
    urlenc(id, enc, sizeof(enc));
    snprintf(q, sizeof(q), "id=%s", enc);
    return play_list("getAlbum", q, "album", "song", "album");
}

static void jb_skip(int index) {
    char q[64];
    snprintf(q, sizeof(q), "action=skip&index=%d&offset=0", index);
    jb(q);
}

static void jb_gain(int pct) {
    char q[48];
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    if (pct == 100) snprintf(q, sizeof(q), "action=setGain&gain=1.0");
    else snprintf(q, sizeof(q), "action=setGain&gain=0.%02d", pct);
    jb(q);
}

/* ---------------------------------------------------------------- Yamaha MusicCast */

static int y_get(const char *fmt, resp_t *r, ...) {
    char rest[200], path[300];
    va_list ap;
    va_start(ap, r);
    vsnprintf(rest, sizeof(rest), fmt, ap);
    va_end(ap);
    snprintf(path, sizeof(path), "/YamahaExtendedControl/v1/%s", rest);
    target_t t;
    memset(&t, 0, sizeof(t));
    snprintf(t.host, sizeof(t.host), "%s", g_cfg.yhost);
    t.port = YAMAHA_PORT;
    int code = http_get(&t, path, 0, r, 64 * 1024);
    long rc = code == 200 && r->buf ? jint(jget(r->buf, "response_code"), -1) : -1;
    if (rc != 0) {
        if (code < 0) set_err(g_yerr, "no answer from the Yamaha at %s", g_cfg.yhost);
        else set_err(g_yerr, "Yamaha refused %s (HTTP %d, response_code %ld)", rest, code, rc);
        resp_free(r);
        return -1;
    }
    g_yerr[0] = '\0';
    return 0;
}

/* A Yamaha command on the configured zone ("setVolume?volume=up"), answer dropped */
static int y_zone(const char *fmt, ...) {
    char rest[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(rest, sizeof(rest), fmt, ap);
    va_end(ap);
    resp_t r;
    int rc = y_get("%s/%s", &r, g_cfg.yzone, rest);
    if (rc == 0) resp_free(&r);
    g_y.valid = 0;
    return rc;
}

/* The zone's highest volume step, from getFeatures (older models have no max_volume in getStatus) */
static int y_max(void) {
    if (g_ymax > 0) return g_ymax;
    resp_t r;
    if (y_get("system/getFeatures", &r) != 0) return 100;
    const char *zones = jget(r.buf, "zone");
    for (int i = 0; jidx(zones, i) && !g_ymax; i++) {
        char id[24];
        jstr(jget(jidx(zones, i), "id"), id, sizeof(id));
        if (strcmp(id, g_cfg.yzone) != 0) continue;
        const char *steps = jget(jidx(zones, i), "range_step");
        for (int k = 0; jidx(steps, k); k++) {
            jstr(jget(jidx(steps, k), "id"), id, sizeof(id));
            if (strcmp(id, "volume") == 0) g_ymax = (int)jint(jget(jidx(steps, k), "max"), 0);
        }
    }
    resp_free(&r);
    if (g_ymax <= 0) g_ymax = 100;
    return g_ymax;
}

static int y_status(int force) {
    if (!force && g_y.valid && plg_mono_ms() - g_y.at < CACHE_MS) return 0;
    resp_t r;
    if (y_get("%s/getStatus", &r, g_cfg.yzone) != 0) {
        g_y.valid = 0;
        return -1;
    }
    char power[16];
    jstr(jget(r.buf, "power"), power, sizeof(power));
    g_y.on = strcmp(power, "on") == 0;
    g_y.volume = (int)jint(jget(r.buf, "volume"), 0);
    g_y.muted = jbool(jget(r.buf, "mute"));
    long mx = jint(jget(r.buf, "max_volume"), 0);
    resp_free(&r);
    g_y.max = mx > 0 ? (int)mx : y_max();
    g_y.valid = 1;
    g_y.at = plg_mono_ms();
    return 0;
}

/* ---------------------------------------------------------------- commands */

static int has_yamaha(void) {
    return g_cfg.yhost[0] != '\0';
}

static void vol_step(int dir) {
    if (has_yamaha()) {
        y_zone("setVolume?volume=%s&step=%d", dir > 0 ? "up" : "down", g_cfg.ystep);
    } else if (jb_fetch(0) == 0) {
        jb_gain(g_jb.gain + dir * g_cfg.ystep);
    }
}

static void vol_set(long pct) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    if (has_yamaha()) {
        int max = y_status(1) == 0 ? g_y.max : y_max();
        y_zone("setVolume?volume=%ld", (pct * max + 50) / 100);
    } else {
        jb_gain((int)pct);
    }
}

static void mute_toggle(void) {
    if (has_yamaha()) {
        if (y_status(1) == 0) y_zone("setMute?enable=%s", g_y.muted ? "false" : "true");
    } else if (jb_fetch(1) == 0) {
        if (g_jb.gain > 0) {
            g_saved_gain = g_jb.gain;
            jb_gain(0);
        } else {
            jb_gain(g_saved_gain > 0 ? g_saved_gain : 50);
        }
    }
}

static int repeats(const char *cmd) {
    return plg_streq(cmd, "VolumeUp") || plg_streq(cmd, "VolumeDown");
}

/* One command, from the Hub or from the page. 0 when it was known. */
static int run_command(const char *cmd, long value) {
    if (plg_streq(cmd, "Play")) {
        if (jb_fetch(1) == 0) {
            if (g_jb.count == 0) play_random();
            else jb("action=start");
        }
    } else if (plg_streq(cmd, "Pause") || plg_streq(cmd, "Stop")) {
        jb("action=stop"); /* Subsonic's jukebox stop keeps the position: a pause */
    } else if (plg_streq(cmd, "PlayPause") || plg_streq(cmd, "Play/Pause") || plg_streq(cmd, "PlayToggle")) {
        if (jb_fetch(1) == 0) {
            if (g_jb.playing) jb("action=stop");
            else if (g_jb.count == 0) play_random();
            else jb("action=start");
        }
    } else if (plg_streq(cmd, "SkipForward") || plg_streq(cmd, "Next") || plg_streq(cmd, "NextTrack")) {
        if (jb_fetch(1) == 0 && g_jb.index + 1 < g_jb.count) jb_skip(g_jb.index + 1);
    } else if (plg_streq(cmd, "SkipBackward") || plg_streq(cmd, "Previous") || plg_streq(cmd, "Prev") ||
               plg_streq(cmd, "PrevTrack")) {
        if (jb_fetch(1) == 0 && g_jb.count > 0) {
            int i = g_jb.index < 0 ? 0 : g_jb.index;
            if (g_jb.position <= 3 && i > 0) i--; /* else: back to the start of this song */
            jb_skip(i);
        }
    } else if (plg_streq(cmd, "Shuffle")) {
        jb("action=shuffle");
    } else if (plg_streq(cmd, "PlayRandom") || plg_streq(cmd, "Random")) {
        play_random();
    } else if (plg_streq(cmd, "PlayFavorites") || plg_streq(cmd, "Favorites") || plg_streq(cmd, "PlayStarred")) {
        play_list("getStarred2", "", "starred2", "song", "favourites");
    } else if (plg_prefix(cmd, "playlist:") && cmd[9]) {
        play_playlist(cmd + 9);
    } else if (plg_prefix(cmd, "album:") && cmd[6]) {
        play_album(cmd + 6);
    } else if (plg_streq(cmd, "ClearQueue") || plg_streq(cmd, "Clear")) {
        jb("action=clear");
    } else if (plg_streq(cmd, "VolumeUp")) {
        vol_step(1);
    } else if (plg_streq(cmd, "VolumeDown")) {
        vol_step(-1);
    } else if (plg_streq(cmd, "Mute") || plg_streq(cmd, "VolumeMute") || plg_streq(cmd, "MuteToggle")) {
        mute_toggle();
    } else if (plg_streq(cmd, "Volume")) {
        vol_set(value);
    } else if (plg_streq(cmd, "PowerOn")) {
        if (has_yamaha() && y_zone("setPower?power=on") == 0 && g_cfg.yinput[0]) {
            y_zone("setInput?input=%s", g_cfg.yinput);
        }
    } else if (plg_streq(cmd, "PowerOff")) {
        jb("action=stop");
        if (has_yamaha()) y_zone("setPower?power=standby");
    } else if (plg_streq(cmd, "PowerToggle")) {
        if (has_yamaha()) y_zone("setPower?power=toggle");
    } else {
        printf("[-] " ID ": unknown command %s\n", cmd);
        return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------- settings */

static void parse_cfg(const char *buf, cfg_t *c) {
    char b[16];
    memset(c, 0, sizeof(*c));
    plg_json_str(buf, "url", c->url, sizeof(c->url));
    plg_json_str(buf, "username", c->user, sizeof(c->user));
    plg_json_str(buf, "password", c->pass, sizeof(c->pass));
    plg_json_str(buf, "yamaha_host", c->yhost, sizeof(c->yhost));
    if (!plg_host_name_ok(c->yhost)) c->yhost[0] = '\0';
    plg_json_str(buf, "yamaha_zone", c->yzone, sizeof(c->yzone));
    keep_word(c->yzone);
    if (!c->yzone[0]) strcpy(c->yzone, "main");
    plg_json_str(buf, "yamaha_input", c->yinput, sizeof(c->yinput));
    keep_word(c->yinput);
    c->ystep = (int)plg_json_int(buf, "volume_step", 2);
    if (c->ystep < 1) c->ystep = 1;
    if (c->ystep > 20) c->ystep = 20;
    c->random_count = (int)plg_json_int(buf, "random_count", 50);
    if (c->random_count < 1) c->random_count = 1;
    if (c->random_count > 500) c->random_count = 500;
    c->web_port = (int)plg_json_int(buf, "web_port", DEFAULT_WEB_PORT);
    if (c->web_port < 0 || c->web_port > 65535) c->web_port = DEFAULT_WEB_PORT;
    plg_json_str(buf, "tls_any", b, sizeof(b));
    c->tls_any = plg_streq(b, "true") || strcmp(b, "1") == 0;
}

/* "https://music.home:4533/navidrome/" -> https, host, port, base path */
static int parse_url(const char *url, target_t *t) {
    memset(t, 0, sizeof(*t));
    const char *p = url;
    t->port = 80;
    if (strncasecmp(p, "https://", 8) == 0) {
        t->https = 1;
        t->port = 443;
        p += 8;
    } else if (strncasecmp(p, "http://", 7) == 0) {
        p += 7;
    }
    const char *e = p + strcspn(p, "/?#");
    const char *colon = memchr(p, ':', (size_t)(e - p));
    size_t hl = (size_t)((colon ? colon : e) - p);
    if (!hl || hl >= sizeof(t->host)) return -1;
    memcpy(t->host, p, hl);
    if (!plg_host_name_ok(t->host)) return -1;
    if (colon) {
        t->port = atoi(colon + 1);
        if (t->port <= 0 || t->port > 65535) return -1;
    }
    size_t bl = strcspn(e, "?#");
    if (bl >= sizeof(t->base)) return -1;
    memcpy(t->base, e, bl);
    for (char *c = t->base; *c; c++) {
        if ((unsigned char)*c <= ' ' || *c == '"' || *c == '\\') return -1;
    }
    size_t n = strlen(t->base);
    while (n && t->base[n - 1] == '/') t->base[--n] = '\0';
    /* the web UI's address pasted as is ("/app", "/app/#/album"): the API is next to it */
    if (n >= 4 && strcmp(t->base + n - 4, "/app") == 0) t->base[n - 4] = '\0';
    n = strlen(t->base);
    if (n >= 5 && strcmp(t->base + n - 5, "/rest") == 0) t->base[n - 5] = '\0';
    return 0;
}

static void save_cfg(void) {
    char u[600], us[300], pw[300], yh[150], yz[40], yi[70], text[2048], path[256];
    plg_json_escape(g_cfg.url, u, sizeof(u));
    plg_json_escape(g_cfg.user, us, sizeof(us));
    plg_json_escape(g_cfg.pass, pw, sizeof(pw));
    plg_json_escape(g_cfg.yhost, yh, sizeof(yh));
    plg_json_escape(g_cfg.yzone, yz, sizeof(yz));
    plg_json_escape(g_cfg.yinput, yi, sizeof(yi));
    snprintf(text, sizeof(text),
             "{\"url\": \"%s\", \"username\": \"%s\", \"password\": \"%s\", \"yamaha_host\": \"%s\", "
             "\"yamaha_zone\": \"%s\", \"yamaha_input\": \"%s\", \"volume_step\": %d, \"random_count\": %d, "
             "\"web_port\": %d, \"tls_any\": %s}\n",
             u, us, pw, yh, yz, yi, g_cfg.ystep, g_cfg.random_count, g_cfg.web_port, g_cfg.tls_any ? "true" : "false");
    snprintf(path, sizeof(path), "%s/config.json", g_data);
    if (plg_write_file(path, text, 0600) != 0) printf("[-] " ID ": cannot write %s\n", path);
}

/* The now-playing page's listening socket follows the settings' port */
static void web_update(void) {
    int want = g_have ? g_cfg.web_port : 0;
    if (want == g_lport) return;
    if (g_lfd >= 0) close(g_lfd);
    g_lfd = -1;
    g_lport = want;
    if (!want) return;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)want);
    sin.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 || listen(fd, 8) != 0) {
        printf("[-] " ID ": now-playing page: port %d is taken (%s)\n", want, strerror(errno));
        close(fd);
        return;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    g_lfd = fd;
    printf("[*] " ID ": now-playing page on http://<hub>:%d/\n", want);
}

static void apply_cfg(const cfg_t *c, int save) {
    target_t t;
    int ok = parse_url(c->url, &t) == 0 && c->user[0];
    if (!ok) set_err(g_err, "the Navidrome URL \"%s\" or the username is not valid", c->url);
    if (strcmp(c->yhost, g_cfg.yhost) != 0 || strcmp(c->yzone, g_cfg.yzone) != 0) g_ymax = 0;
    g_cfg = *c;
    g_nd = t;
    g_have = ok;
    g_jb.valid = g_y.valid = 0;
    g_err[0] = g_yerr[0] = '\0';
    if (ok) {
        printf("[*] " ID ": Navidrome %s://%s:%d%s as %s, volume on %s\n", t.https ? "https" : "http", t.host, t.port,
               t.base, c->user, c->yhost[0] ? c->yhost : "the jukebox");
        if (save) save_cfg();
    }
    web_update();
}

/* ---------------------------------------------------------------- now-playing page */

static void web_send(int c, int code, const char *ctype, const void *body, size_t len, const char *extra) {
    char h[400];
    const char *reason = code == 200 ? "OK" : code == 404 ? "Not Found" : code == 405 ? "Method Not Allowed" : "Bad Gateway";
    int n = snprintf(h, sizeof(h),
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %u\r\n%sConnection: close\r\n\r\n", code,
                     reason, ctype, (unsigned)len, extra ? extra : "");
    if (plg_send_all(c, h, (size_t)n) == 0 && len) plg_send_all(c, body, len);
}

static void web_status(int c) {
    char out[2400], t[600], a[500], al[500], cv[300], err[900], e[420];
    if (!g_have) {
        const char *msg = "{\"configured\": false, \"error\": \"Press a Navidrome key on the remote once: the Hub sends "
                          "the settings with it\"}";
        web_send(c, 200, "application/json", msg, strlen(msg), "Cache-Control: no-store\r\n");
        return;
    }
    int ok = jb_fetch(0) == 0;
    int vol = -1, muted = 0;
    if (has_yamaha()) {
        if (y_status(0) == 0 && g_y.max > 0) {
            vol = (g_y.volume * 100 + g_y.max / 2) / g_y.max;
            muted = g_y.muted;
        }
    } else if (ok) {
        vol = g_jb.gain;
        muted = g_jb.gain == 0;
    }
    snprintf(e, sizeof(e), "%s%s%s", g_err, g_err[0] && g_yerr[0] ? " / " : "", g_yerr);
    plg_json_escape(ok ? g_jb.title : "", t, sizeof(t));
    plg_json_escape(ok ? g_jb.artist : "", a, sizeof(a));
    plg_json_escape(ok ? g_jb.album : "", al, sizeof(al));
    plg_json_escape(ok ? g_jb.cover : "", cv, sizeof(cv));
    plg_json_escape(e, err, sizeof(err));
    char volume[16] = "null";
    if (vol >= 0) snprintf(volume, sizeof(volume), "%d", vol);
    int n = snprintf(out, sizeof(out),
                     "{\"configured\": true, \"ok\": %s, \"playing\": %s, \"index\": %d, \"count\": %d, \"position\": %d, "
                     "\"duration\": %d, \"title\": \"%s\", \"artist\": \"%s\", \"album\": \"%s\", \"cover\": \"%s\", "
                     "\"volume\": %s, \"muted\": %s, \"volume_on\": \"%s\", \"error\": \"%s\"}",
                     ok ? "true" : "false", ok && g_jb.playing ? "true" : "false", ok ? g_jb.index : -1,
                     ok ? g_jb.count : 0, ok ? g_jb.position : 0, ok ? g_jb.duration : 0, t, a, al, cv, volume,
                     muted ? "true" : "false", has_yamaha() ? "yamaha" : "jukebox", err);
    if (n < 0 || (size_t)n >= sizeof(out)) n = (int)strlen(out);
    web_send(c, 200, "application/json", out, (size_t)n, "Cache-Control: no-store\r\n");
}

static void web_cover(int c, const char *query) {
    char id[96], enc[300], q[340];
    query_param(query, "id", id, sizeof(id));
    if (!g_have || !id[0]) {
        web_send(c, 404, "text/plain", "no cover", 8, NULL);
        return;
    }
    urlenc(id, enc, sizeof(enc));
    snprintf(q, sizeof(q), "id=%s&size=500", enc);
    char *path = sub_path("getCoverArt", q);
    resp_t r;
    memset(&r, 0, sizeof(r));
    int code = path ? http_get(&g_nd, path, !g_cfg.tls_any, &r, COVER_MAX) : -1;
    free(path);
    if (code == 200 && r.buf && strncmp(r.ctype, "image/", 6) == 0) {
        web_send(c, 200, r.ctype, r.buf, r.len, "Cache-Control: max-age=86400\r\n");
    } else {
        web_send(c, 404, "text/plain", "no cover", 8, NULL);
    }
    resp_free(&r);
}

static void web_client(int c) {
    fcntl(c, F_SETFL, fcntl(c, F_GETFL, 0) & ~O_NONBLOCK); /* BSD accept() keeps O_NONBLOCK */
    struct timeval tv = { 1, 500000 };
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    char req[2048];
    size_t got = 0;
    while (got < sizeof(req) - 1) {
        ssize_t k = recv(c, req + got, sizeof(req) - 1 - got, 0);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        got += (size_t)k;
        req[got] = '\0';
        if (strstr(req, "\r\n\r\n")) break;
    }
    req[got] = '\0';
    char method[8] = "", target[1024] = "";
    if (sscanf(req, "%7s %1023s", method, target) != 2) return;
    char *query = strchr(target, '?');
    if (query) *query++ = '\0';
    else query = "";

    if (strcmp(target, "/") == 0 || strcmp(target, "/index.html") == 0) {
        web_send(c, 200, "text/html; charset=utf-8", PAGE_HTML, sizeof(PAGE_HTML) - 1, "Cache-Control: no-cache\r\n");
    } else if (strcmp(target, "/api/status") == 0) {
        web_status(c);
    } else if (strcmp(target, "/cover") == 0) {
        web_cover(c, query);
    } else if (strcmp(target, "/api/cmd") == 0) {
        if (strcmp(method, "POST") != 0) {
            web_send(c, 405, "text/plain", "POST only", 9, NULL);
            return;
        }
        char cmd[300], v[16];
        query_param(query, "c", cmd, sizeof(cmd));
        query_param(query, "v", v, sizeof(v));
        int rc = g_have && cmd[0] ? run_command(cmd, strtol(v, NULL, 10)) : -1;
        const char *body = rc == 0 && !g_err[0] && !g_yerr[0] ? "{\"ok\": true}" : "{\"ok\": false}";
        web_send(c, 200, "application/json", body, strlen(body), "Cache-Control: no-store\r\n");
    } else {
        web_send(c, 404, "text/plain", "not found", 9, NULL);
    }
}

/* ---------------------------------------------------------------- main loop */

static void handle(const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (plg_streq(m.action, "start_pair") || plg_streq(m.action, "finish_pair")) return; /* no pairing */
    if (m.stale || !m.command[0]) return;
    cfg_t c;
    parse_cfg(buf, &c);
    if (c.url[0] && memcmp(&c, &g_cfg, sizeof(c)) != 0) apply_cfg(&c, 1);
    if (!g_have) {
        printf("[-] " ID ": %s: set the Navidrome URL and username in the device's settings\n", m.command);
        return;
    }
    if (m.is_release || (m.is_repeat && !repeats(m.command))) return;
    run_command(m.command, m.value);
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;
    g_data = plg_data_dir(ID);

    char buf[4096], cfg_path[256];
    snprintf(cfg_path, sizeof(cfg_path), "%s/config.json", g_data);
    if (plg_read_file(cfg_path, buf, sizeof(buf)) > 0) {
        cfg_t c;
        parse_cfg(buf, &c);
        if (c.url[0]) apply_cfg(&c, 0);
    }

    while (plg_running) {
        struct pollfd p[2] = { { .fd = fd, .events = POLLIN }, { .fd = g_lfd, .events = POLLIN } };
        int n = g_lfd >= 0 ? 2 : 1;
        int pr = poll(p, (nfds_t)n, 1000);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (p[0].revents & POLLIN) {
            ssize_t k = recv(fd, buf, sizeof(buf) - 1, 0);
            if (k > 0) {
                buf[k] = '\0';
                handle(buf);
            }
        }
        if (n == 2 && (p[1].revents & POLLIN)) {
            int c = accept(g_lfd, NULL, NULL);
            if (c >= 0) {
                web_client(c);
                close(c);
            }
        }
    }
    if (g_lfd >= 0) close(g_lfd);
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
