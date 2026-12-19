/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * The album index (albums.h): every album on the SD card and on the music servers, with a 480 px
 * cover for each kept on the card, for browsing by cover.
 *
 * One pass, at start-up, once a day, and when asked:
 *   1. the SD card's folders, then each music server's folders, are read;
 *   2. a folder whose tracks mostly share one album tag is an album (a small folder of untagged
 *      tracks too, named after the folder); its key is artist + album, so the same album found
 *      again (on a server as well as the card, or in a second CD folder) is listed once;
 *   3. albums that have gone are dropped (only from places that were read in full);
 *   4. the list is sorted by artist (ignoring "The "), then album, and saved: /sdcard/.albums/index.tsv;
 *   5. albums without a cover get one: the track's own picture, the folder's picture, or the
 *      server's, shrunk to fit 480 px and saved as /sdcard/.albums/<key>.jpg.
 *
 * The core is plain C; the ESP-IDF side (tags, the network, decoding, the task) is at the end, and
 * a PC test supplies its own (ALBUMS_HOST).
 */
#include "albums.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include "upnp_xml.h"

#ifndef ALB_ROOT
#define ALB_ROOT       "/sdcard"
#endif
#define ALB_DIR        ALB_ROOT "/.albums"
#define ALB_INDEX      ALB_DIR "/index.tsv"
#define ALB_INDEX_TMP  ALB_DIR "/index.tmp"

#define SD_DEPTH       6            /* folder levels read below the card's top */
#define SD_SAMPLE      20           /* tracks whose tags are read in each folder */
#define SRV_DEPTH      8
#define SRV_BROWSES    3000         /* folders read per server per pass */
#define SRV_ITEMS      1000         /* entries read from one server folder (~1.2 MB, during a pass) */
#define UNTAGGED_MAX   40           /* an untagged folder of more tracks than this isn't an album */
#define MISS_PASSES    7            /* an album whose server hasn't been seen for this many passes goes */
#define COVER_IN_MAX   (8u << 20)   /* the largest picture in a file a cover is made from */
#define COVER_NET_MAX  (2u << 20)   /* ... and from a server (UMS gives 480 px JPEGs of ~50 KB) */
#define CSRC_LEN       400
#define UPNP_MAX_SRV_ALB 8          /* servers read */

typedef struct {
    album_t a;
    uint32_t kh;                    /* the key as a number */
    char csrc[CSRC_LEN];            /* where the cover comes from: a file, or a URL */
    uint32_t coff, clen;            /* a file: the picture's bytes in it */
    uint8_t ckind;                  /* 0 none, 1 file slice, 2 URL */
    uint8_t miss;                   /* passes its source wasn't read */
    bool seen;                      /* found in this pass */
    bool cnew;                      /* ... with a picture found in this pass (else the last one's is kept) */
    bool cfail;                     /* the cover couldn't be made in this pass */
} rec_t;

typedef struct { char artist[96], albumartist[96], album[128]; bool pic; uint32_t pic_off, pic_len; } alb_tags_t;

/* ---- what the platform provides (the ESP-IDF versions are at the end) */
static bool env_sd_ok(void);
static bool env_is_audio(const char *name);
static bool env_tags(const char *path, alb_tags_t *t);
static int env_servers(upnp_server_t *out, int cap);          /* -1: no network */
static bool env_browse(const upnp_server_t *s, const char *id, upnp_item_t *items, int cap, int *got);
static size_t env_fetch(const char *url, uint8_t *buf, size_t cap);
static const char *env_make_cover(const uint8_t *img, size_t n, const char *path);   /* NULL = done */
/* the Cover Art Archive (step 44c): the cover's bytes (0: none); state: 0 not asked, 1 kept, 2 has none */
static size_t env_archive(const char *artist, const char *album, uint8_t *buf, size_t cap);
static int env_archive_state(const char *artist, const char *album);
static void env_pause(int ms);
static void env_lock(void);
static void env_unlock(void);
static int64_t env_now_us(void);
static void *env_big(size_t n);
static void *env_realloc(void *p, size_t n);
#define ALOG(...)  alog(__VA_ARGS__)
static void alog(const char *fmt, ...);

/* ---- the index */
static rec_t *s_rec;                /* the albums (PSRAM), grown in steps */
static int s_n, s_cap;
static int *s_order;                /* shelf order: indexes into s_rec, s_norder of them */
static int s_norder;
static uint32_t s_ver;              /* the newest cover's version */
static volatile bool s_remake;      /* make every cover again in the next pass (albums_remake_covers) */
static albums_status_t s_st;

static void status_doing(const char *fmt, const char *a, const char *b)
{
    env_lock();
    snprintf(s_st.doing, sizeof(s_st.doing), fmt, a ? a : "", b ? b : "");
    env_unlock();
}

/* Letters and digits only, lower case: "Jean-Michel Jarre" and "Jean Michel Jarre" are one name.
 * Bytes of accented letters (UTF-8) are kept as they are. */
static void fold_into(uint32_t *h, const char *s, size_t n)
{
    for (size_t i = 0; i < n && s[i]; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80 && !isalnum(c)) continue;
        *h ^= (uint8_t)(c < 0x80 ? tolower(c) : c);
        *h *= 16777619u;
    }
}

/* "Bangles, The" and "The Bangles" are one artist. */
static void artist_into(uint32_t *h, const char *a)
{
    size_t n = strlen(a);
    if (n > 5 && !strcasecmp(a + n - 5, ", the")) n -= 5;
    else if (!strncasecmp(a, "the ", 4) && a[4]) { a += 4; n -= 4; }
    fold_into(h, a, n);
}

/* Does this note name an edition rather than a different album? ("2009 Remaster", "Bonus Track") */
static bool edition_note(const char *s, size_t n)
{
    static const char *const words[] = { "remaster", "bonus", "deluxe", "edition", "expanded", "anniversary",
                                         "reissue", "mono", "stereo", "explicit" };
    for (size_t i = 0; i < n; i++)
        for (int w = 0; w < (int)(sizeof(words) / sizeof(words[0])); w++) {
            size_t l = strlen(words[w]);
            if (i + l <= n && !strncasecmp(s + i, words[w], l)) return true;
        }
    return false;
}

/* The length of an album's name without edition notes at its end (step 44d): "Equinoxe (Digital Remaster
 * 2014)", "Still Life [Bonus Track]", "Soup - 2010 Remaster" are "Equinoxe", "Still Life", "Soup", so the
 * card's copy and a server's are one album. Other notes ("Greatest Hits (Vol. 2)") stay. */
static size_t without_edition(const char *s, size_t n)
{
    for (;;) {
        size_t e = n;
        while (e && s[e - 1] == ' ') e--;
        size_t cut = e;
        if (e && (s[e - 1] == ')' || s[e - 1] == ']')) {                  /* "... (2009 Remaster)" */
            char open = s[e - 1] == ')' ? '(' : '[';
            size_t b = e - 1;
            while (b && s[b - 1] != open) b--;
            if (b && edition_note(s + b, e - 1 - b)) cut = b - 1;
        } else {                                                            /* "... - 2009 Remaster" */
            for (size_t d = e; d >= 3; d--)
                if (s[d - 3] == ' ' && s[d - 2] == '-' && s[d - 1] == ' ') {
                    if (e - d < 40 && edition_note(s + d, e - d)) cut = d - 3;
                    break;
                }
        }
        while (cut && s[cut - 1] == ' ') cut--;
        if (cut == e || cut == 0) return n;                                 /* nothing more, or nothing left */
        n = cut;
    }
}

static uint32_t album_key(const char *artist, const char *album)
{
    uint32_t h = 2166136261u;                        /* FNV-1a */
    artist_into(&h, artist);
    h ^= 0x1f; h *= 16777619u;
    fold_into(&h, album, without_edition(album, strlen(album)));
    return h;
}

/* One disc of several: "Gold - CD1", "Chris (CD1)", "If You Wait (CD 1)", "Kid A, Disc 2" -> the album's
 * own name. A title that is nothing but "CD1" stays. */
static void strip_disc(char *s)
{
    size_t e = strlen(s);
    while (e && s[e - 1] == ' ') e--;
    bool bracket = e && (s[e - 1] == ')' || s[e - 1] == ']');
    if (bracket) e--;
    size_t d = e;
    while (d && isdigit((unsigned char)s[d - 1])) d--;
    if (d == e || e - d > 2) return;
    size_t w = d;
    while (w && s[w - 1] == ' ') w--;
    static const char *const words[] = { "cd", "disc", "disk" };
    size_t wl = 0;
    for (int i = 0; i < 3 && !wl; i++) {
        size_t l = strlen(words[i]);
        if (w >= l && !strncasecmp(s + w - l, words[i], l)) wl = l;
    }
    if (!wl) return;
    size_t b = w - wl;
    if (b && isalnum((unsigned char)s[b - 1])) return;       /* part of a longer word */
    if (bracket) {
        while (b && s[b - 1] == ' ') b--;
        if (!b || (s[b - 1] != '(' && s[b - 1] != '[')) return;
        b--;
    }
    for (;;) {                                               /* the separator before it */
        if (b && strchr(" -,:;/", s[b - 1])) b--;
        else if (b >= 3 && !memcmp(s + b - 3, "\xE2\x80\x93", 3)) b -= 3;   /* an en dash */
        else break;
    }
    if (b) s[b] = 0;
}

static uint32_t text_key(const char *k)               /* the same FNV-1a as the web page's server keys */
{
    uint32_t h = 2166136261u;
    for (; *k; k++) { h ^= (uint8_t)*k; h *= 16777619u; }
    return h;
}

static uint32_t server_key(const upnp_server_t *s) { return text_key(s->udn[0] ? s->udn : s->location); }

/* Tabs and line ends would break the index file. */
static void clean(char *s)
{
    for (; *s; s++) if (*s == '\t' || *s == '\n' || *s == '\r') *s = ' ';
}

static bool s_put_new;              /* the last rec_put added an album the index didn't have */
static int s_new;                   /* albums added in this pass (the first few are logged) */
static bool s_sd_err;               /* a folder or tag couldn't be read in this pass: nothing is dropped */
#define NEW_LOGGED 20

static bool log_new(void)
{
    if (!s_put_new) return false;
    return ++s_new <= NEW_LOGGED;
}

static int find_rec(uint32_t kh)
{
    for (int i = 0; i < s_n; i++) if (s_rec[i].kh == kh) return i;
    return -1;
}

static bool grow(void)
{
    if (s_n < s_cap) return true;
    if (s_cap >= ALBUMS_MAX) return false;
    int nc = s_cap ? s_cap * 2 : 256;
    if (nc > ALBUMS_MAX) nc = ALBUMS_MAX;
    rec_t *r = env_big(sizeof(rec_t) * (size_t)nc);
    int *o = env_big(sizeof(int) * (size_t)nc);
    if (!r || !o) { free(r); free(o); return false; }
    env_lock();
    if (s_n) memcpy(r, s_rec, sizeof(rec_t) * (size_t)s_n);
    if (s_norder) memcpy(o, s_order, sizeof(int) * (size_t)s_norder);
    rec_t *old_r = s_rec;
    int *old_o = s_order;
    s_rec = r; s_order = o; s_cap = nc;
    env_unlock();
    free(old_r);
    free(old_o);
    return true;
}

/* Where the cover comes from, as found in this pass; a different picture means a new cover. */
static void set_source(rec_t *r, uint8_t ckind, const char *csrc, uint32_t coff, uint32_t clen)
{
    env_lock();
    if (r->ckind != ckind || r->coff != coff || r->clen != clen || strcmp(r->csrc, csrc)) {
        r->ckind = ckind;
        strlcpy(r->csrc, csrc, sizeof(r->csrc));
        clean(r->csrc);
        r->coff = coff;
        r->clen = clen;
        r->a.cover = false;
    }
    r->cnew = true;
    env_unlock();
}

/* An album found in this pass. *dup: it had already been found in this pass (the first sighting
 * stands). Returns its index, -1 if the index is full. */
static int rec_put(const char *artist, const char *album, const char *uri, uint32_t src,
                   uint8_t ckind, const char *csrc, uint32_t coff, uint32_t clen, bool *dup)
{
    *dup = false;
    s_put_new = false;
    char name[128];
    strlcpy(name, album, sizeof(name));
    strip_disc(name);
    album = name;
    uint32_t kh = album_key(artist, album);
    int i = find_rec(kh);
    if (i >= 0 && s_rec[i].seen) {
        *dup = true;
        rec_t *r = &s_rec[i];
        if (!r->cnew && ckind) set_source(r, ckind, csrc, coff, clen);   /* the first sighting had no picture */
        return i;
    }
    if (i < 0) {
        if (!grow()) return -1;
        i = s_n;
        s_put_new = true;
        env_lock();
        memset(&s_rec[i], 0, sizeof(rec_t));
        s_n++;
        env_unlock();
    }
    rec_t *r = &s_rec[i];
    env_lock();
    r->kh = kh;
    snprintf(r->a.key, sizeof(r->a.key), "%08lx", (unsigned long)kh);
    strlcpy(r->a.artist, artist, sizeof(r->a.artist)); clean(r->a.artist);
    strlcpy(r->a.album, album, sizeof(r->a.album));    clean(r->a.album);
    strlcpy(r->a.uri, uri, sizeof(r->a.uri));          clean(r->a.uri);
    r->a.src = src;
    r->cnew = false;
    r->seen = true; r->miss = 0; r->cfail = false;
    env_unlock();
    if (ckind) set_source(r, ckind, csrc, coff, clen);    /* none found: the last pass's picture stays */
    return i;
}

/* ------------------------------------------------------------ deciding what a folder is */
/* The most common non-empty value (case ignored) and how many have it. */
static int majority(const char *const *v, int n, const char **best)
{
    int top = 0;
    *best = NULL;
    for (int i = 0; i < n; i++) {
        if (!v[i] || !v[i][0]) continue;
        if (*best && !strcasecmp(v[i], *best)) continue;
        int c = 0;
        for (int j = i; j < n; j++) if (v[j] && !strcasecmp(v[j], v[i])) c++;
        if (c > top) { top = c; *best = v[i]; }
    }
    return top;
}

static int count_set(const char *const *v, int n)
{
    int c = 0;
    for (int i = 0; i < n; i++) if (v[i] && v[i][0]) c++;
    return c;
}

/* From n tracks' tags (and the folder's name for untagged ones), the album and its artist.
 * False: a folder of odds and ends, not an album. n_all: tracks in the folder (n may be a sample). */
static bool decide(const char *const *albums, const char *const *aartists, const char *const *artists,
                   int n, int n_all, const char *folder, const char *parent,
                   char *artist_out, size_t acap, char *album_out, size_t bcap)
{
    if (n <= 0) return false;
    const char *alb;
    int c = majority(albums, n, &alb);
    if (c * 2 >= n) strlcpy(album_out, alb, bcap);
    else if (count_set(albums, n) * 2 < n && n_all <= UNTAGGED_MAX && folder && folder[0]) strlcpy(album_out, folder, bcap);
    else return false;

    const char *who;
    int with = count_set(aartists, n);
    if (with * 2 >= n && majority(aartists, n, &who) * 2 >= with) { strlcpy(artist_out, who, acap); return true; }
    with = count_set(artists, n);
    if (with && majority(artists, n, &who) * 10 >= n * 6) { strlcpy(artist_out, who, acap); return true; }
    if (with) { strlcpy(artist_out, "Various Artists", acap); return true; }
    strlcpy(artist_out, parent && parent[0] ? parent : "Unknown artist", acap);
    return true;
}

/* ------------------------------------------------------------ the SD card */
/* An album in parts (CD1, CD2...): every folder below that held an album held the same one. */
typedef struct { int rec, n; bool mixed; } parts_t;
static void parts_add(parts_t *p, int rec)
{
    if (rec < 0) return;
    if (p->n && rec != p->rec) p->mixed = true;
    p->rec = rec;
    p->n++;
}
static int parts_one(const parts_t *p) { return p->n >= 2 && !p->mixed ? p->rec : -1; }

typedef struct { char *names; int *off; uint8_t *dir; int n, cap, used, room; } list_t;

static void list_free(list_t *l) { free(l->names); free(l->off); free(l->dir); memset(l, 0, sizeof(*l)); }

static bool list_add(list_t *l, const char *nm, bool dir)
{
    size_t len = strlen(nm) + 1;
    if (l->n == l->cap) {
        int nc = l->cap ? l->cap * 2 : 64;
        int *o = env_realloc(l->off, sizeof(int) * (size_t)nc);
        if (!o) return false;
        l->off = o;
        uint8_t *d = env_realloc(l->dir, (size_t)nc);
        if (!d) return false;
        l->dir = d;
        l->cap = nc;
    }
    if (l->used + (int)len > l->room) {
        int nr = l->room ? l->room * 2 : 2048;
        while (nr < l->used + (int)len) nr *= 2;
        char *nn = env_realloc(l->names, (size_t)nr);
        if (!nn) return false;
        l->names = nn;
        l->room = nr;
    }
    memcpy(l->names + l->used, nm, len);
    l->off[l->n] = l->used;
    l->dir[l->n] = dir;
    l->used += (int)len;
    l->n++;
    return true;
}

static list_t *s_sort_list;
static int cmp_name(const void *a, const void *b)
{
    return strcasecmp(s_sort_list->names + s_sort_list->off[*(const int *)a],
                      s_sort_list->names + s_sort_list->off[*(const int *)b]);
}

static bool is_image(const char *nm, const char **dot)
{
    *dot = strrchr(nm, '.');
    return *dot && (!strcasecmp(*dot, ".jpg") || !strcasecmp(*dot, ".jpeg") || !strcasecmp(*dot, ".png"));
}

/* The folder's picture, as the now-playing screen picks it: folder / cover / front / albumart /
 * album, else any picture (the largest). */
static bool folder_image(const char *dir, const list_t *l, char *out, size_t cap, uint32_t *len)
{
    static const char *const stems[] = { "folder", "cover", "front", "albumart", "album" };
    const int ns = (int)(sizeof(stems) / sizeof(stems[0]));
    int best = 100;
    long best_size = -1;
    char cand[CSRC_LEN];
    struct stat st;
    for (int i = 0; i < l->n; i++) {
        const char *nm = l->names + l->off[i], *dot;
        if (l->dir[i] || nm[0] == '.' || !is_image(nm, &dot)) continue;
        int rank = ns;
        size_t sl = (size_t)(dot - nm);
        for (int k = 0; k < ns; k++) if (sl == strlen(stems[k]) && !strncasecmp(nm, stems[k], sl)) { rank = k; break; }
        if (rank > best) continue;
        if ((size_t)snprintf(cand, sizeof(cand), "%s/%s", dir, nm) >= sizeof(cand)) continue;
        if (stat(cand, &st) != 0 || st.st_size <= 0) continue;
        if (rank == best && (long)st.st_size <= best_size) continue;
        best = rank;
        best_size = (long)st.st_size;
        strlcpy(out, cand, cap);
    }
    if (best == 100) return false;
    *len = (uint32_t)best_size;
    return true;
}

static bool read_list(const char *dir, list_t *l)
{
    DIR *d = opendir(dir);
    if (!d) { s_sd_err = true; return false; }
    struct dirent *de;
    char p[CSRC_LEN];
    for (;;) {
        errno = 0;
        if ((de = readdir(d)) == NULL) {
            if (errno) s_sd_err = true;                     /* a read error, not the end of the folder */
            break;
        }
        const char *nm = de->d_name;
        if (nm[0] == '.') continue;
        bool isdir;
#ifdef DT_DIR
        if (de->d_type == DT_DIR) isdir = true;
        else if (de->d_type == DT_REG) isdir = false;
        else
#endif
        {
            struct stat st;
            if ((size_t)snprintf(p, sizeof(p), "%s/%s", dir, nm) >= sizeof(p) || stat(p, &st) != 0) continue;
            isdir = S_ISDIR(st.st_mode);
        }
        if (!list_add(l, nm, isdir)) break;
    }
    closedir(d);
    return true;
}

static bool skip_sd_folder(const char *nm, int depth)
{
    if (!strcasecmp(nm, "System Volume Information") || !strcasecmp(nm, "LOST.DIR")) return true;
    return depth == 0 && !strcasecmp(nm, "playlists");
}

static const char *base_name(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

static alb_tags_t *s_tags;          /* SD_SAMPLE of them, for one folder at a time */

/* The album in a folder's own tracks (idx: the audio files, sorted). Returns its record, -1 if none. */
static int sd_album(const char *dir, const list_t *l, const int *idx, int na, const char *parent)
{
    int n = na < SD_SAMPLE ? na : SD_SAMPLE;
    const char *albums[SD_SAMPLE], *aart[SD_SAMPLE], *art[SD_SAMPLE];
    char p[CSRC_LEN];
    int pic = -1;
    for (int i = 0; i < n; i++) {
        alb_tags_t *t = &s_tags[i];
        memset(t, 0, sizeof(*t));
        if ((size_t)snprintf(p, sizeof(p), "%s/%s", dir, l->names + l->off[idx[i]]) < sizeof(p)) {
            errno = 0;
            if (!env_tags(p, t) && errno == EIO) s_sd_err = true;   /* the card failed, not the file */
        }
        albums[i] = t->album; aart[i] = t->albumartist; art[i] = t->artist;
        if (pic < 0 && t->pic && t->pic_len) pic = i;
    }
    char artist[96], album[128];
    if (!decide(albums, aart, art, n, na, base_name(dir), parent, artist, sizeof(artist), album, sizeof(album)))
        return -1;

    char csrc[CSRC_LEN] = "";
    uint32_t coff = 0, clen = 0;
    uint8_t ck = 0;
    if (pic >= 0) {
        snprintf(csrc, sizeof(csrc), "%s/%s", dir, l->names + l->off[idx[pic]]);
        coff = s_tags[pic].pic_off; clen = s_tags[pic].pic_len; ck = 1;
    } else if (folder_image(dir, l, csrc, sizeof(csrc), &clen)) ck = 1;
    bool dup;
    int r = rec_put(artist, album, dir, 0, ck, csrc, coff, clen, &dup);
    if (log_new()) ALOG("new album: %s - %s (%s)", artist, album, dir);
    return r;
}

/* A folder and those below it. Returns the record of the album it holds (-1: none): its own, or,
 * for a folder holding only CD1/CD2 folders of one album, that album (which then plays from here). */
static int scan_sd(const char *dir, int depth, const char *parent_name)
{
    list_t l = { 0 };
    if (!read_list(dir, &l)) return -1;
    int *idx = env_big(sizeof(int) * (size_t)(l.n ? l.n : 1));
    if (!idx) { list_free(&l); return -1; }
    int na = 0, nd = 0;
    for (int i = 0; i < l.n; i++) if (!l.dir[i] && env_is_audio(l.names + l.off[i])) idx[na++] = i;
    for (int i = 0; i < l.n; i++) if (l.dir[i] && !skip_sd_folder(l.names + l.off[i], depth)) idx[na + nd++] = i;
    s_sort_list = &l;
    qsort(idx, (size_t)na, sizeof(int), cmp_name);
    qsort(idx + na, (size_t)nd, sizeof(int), cmp_name);

    int mine = -1;
    if (na && depth > 0) {                                  /* loose tracks at the top aren't an album */
        status_doing("Reading the SD card: %s%s", dir + strlen(ALB_ROOT), "");
        mine = sd_album(dir, &l, idx, na, parent_name);
        env_pause(10);
    }
    parts_t pt = { -1, 0, false };
    char sub[CSRC_LEN];
    for (int j = 0; j < nd && depth < SD_DEPTH; j++) {
        if ((size_t)snprintf(sub, sizeof(sub), "%s/%s", dir, l.names + l.off[idx[na + j]]) >= sizeof(sub)) continue;
        parts_add(&pt, scan_sd(sub, depth + 1, base_name(dir)));
    }
    int same = parts_one(&pt);
    if (!na && same >= 0 && s_rec[same].a.src == 0 && depth > 0) {     /* discs of one album */
        rec_t *r = &s_rec[same];
        char csrc[CSRC_LEN];
        uint32_t clen;
        env_lock();
        strlcpy(r->a.uri, dir, sizeof(r->a.uri));
        env_unlock();
        if (!r->cnew && folder_image(dir, &l, csrc, sizeof(csrc), &clen)) set_source(r, 1, csrc, 0, clen);
        ALOG("album: %s - %s is in parts: plays from %s", r->a.artist, r->a.album, dir);
        mine = same;
    }
    free(idx);
    list_free(&l);
    return mine;
}

/* ------------------------------------------------------------ music servers */
/* Views of the same music that would only repeat it, or aren't music. Near the top only. */
static bool folders_title(const char *t)
{
    return !strcasecmp(t, "Browse Folders") || !strcasecmp(t, "Folders") || !strcasecmp(t, "By Folder") ||
           !strcasecmp(t, "Folder");
}

/* tree: inside a server's view of the real folders, where every folder name is the owner's */
static bool skip_view(const char *t, int depth, bool tree)
{
    static const char *const views[] = {
        "Media Library", "Video", "Videos", "Photo", "Photos", "Pictures", "Images", "All Music",
        "Genre", "Genres", "Artist", "Artists", "Album Artist", "Album Artists", "Album", "Albums",
        "Composer", "Composers", "Contributing Artists", "Date", "Year", "Years", "Rating",
        "Recently Added", "Recently Played", "Most Played", "Playlists", "Podcasts", "Audiobooks",
    };
    if (!strncmp(t, "#--", 3)) return true;                  /* Universal Media Server's #--TRANSCODE--# */
    if (depth > 2 || tree) return false;
    for (size_t i = 0; i < sizeof(views) / sizeof(views[0]); i++) if (!strcasecmp(t, views[i])) return true;
    return false;
}

typedef struct { char id[UPNP_ID_LEN]; char title[128]; char art[256]; } kid_t;

typedef struct {
    const upnp_server_t *sv;
    uint32_t key;
    int browses;
    bool partial;                   /* something wasn't read: don't drop albums not seen */
    upnp_item_t *items;             /* SRV_ITEMS of them, for one folder at a time */
} srv_walk_t;

static void net_uri(char *out, size_t cap, uint32_t key, const char *id)
{
    int o = snprintf(out, cap, "upnp/%08lx/", (unsigned long)key);
    for (; *id && o + 4 < (int)cap; id++) {
        if (*id == '%' || *id == '/') o += snprintf(out + o, cap - (size_t)o, "%%%02X", (unsigned)(uint8_t)*id);
        else out[o++] = *id;
    }
    out[o] = 0;
}

static int scan_srv(srv_walk_t *w, const char *id, const char *title, const char *art, const char *parent, int depth,
                    bool tree)
{
    if (depth > 0 && folders_title(title)) tree = true;
    if (w->browses >= SRV_BROWSES) { w->partial = true; return -1; }
    w->browses++;
    int got = 0;
    if (!env_browse(w->sv, id, w->items, SRV_ITEMS, &got)) { w->partial = true; return -1; }
    if (got >= SRV_ITEMS) w->partial = true;                 /* more than could be read */

    int mine = -1, nt = 0, nkid = 0;
    for (int i = 0; i < got; i++) {
        upnp_item_t *it = &w->items[i];
        if (!it->container) { if (it->playable) nt++; }
        else if (!skip_view(it->title, depth + 1, tree)) nkid++;
    }
    if (nt) {
        status_doing("Reading %s: %s", w->sv->name, title);
        const char **albums = env_big(sizeof(char *) * (size_t)nt * 3);
        if (albums) {
            const char **aart = albums + nt, **artists = albums + 2 * nt;
            int k = 0;
            const char *cover = NULL;
            for (int i = 0; i < got; i++) {
                upnp_item_t *it = &w->items[i];
                if (it->container || !it->playable) continue;
                albums[k] = it->album; aart[k] = ""; artists[k] = it->artist; k++;
                if (!cover && it->art[0]) cover = it->art;
            }
            if (!cover && art && art[0]) cover = art;
            char artist[96], album[128], uri[400];
            if (decide(albums, aart, artists, nt, nt, title, parent, artist, sizeof(artist), album, sizeof(album))) {
                net_uri(uri, sizeof(uri), w->key, id);
                bool dup;
                mine = rec_put(artist, album, uri, w->key, cover ? 2 : 0, cover ? cover : "", 0, 0, &dup);
                if (log_new()) ALOG("new album: %s - %s (%s: %s)", artist, album, w->sv->name, title);
            }
            free(albums);
        }
    }
    if (!nkid || depth >= SRV_DEPTH) return mine;

    kid_t *kids = env_big(sizeof(kid_t) * (size_t)nkid);     /* the item list is reused below */
    if (!kids) { w->partial = true; return mine; }
    bool folders_view = false;                              /* MiniDLNA: "Browse Folders" holds it all */
    for (int i = 0; depth == 0 && i < got; i++)
        if (w->items[i].container && !strcasecmp(w->items[i].title, "Browse Folders")) folders_view = true;
    int n = 0;
    for (int i = 0; i < got && n < nkid; i++) {
        upnp_item_t *it = &w->items[i];
        if (!it->container || skip_view(it->title, depth + 1, tree)) continue;
        if (folders_view && strcasecmp(it->title, "Browse Folders")) continue;
        strlcpy(kids[n].id, it->id, sizeof(kids[n].id));
        strlcpy(kids[n].title, it->title, sizeof(kids[n].title));
        strlcpy(kids[n].art, it->art, sizeof(kids[n].art));
        n++;
    }
    parts_t pt = { -1, 0, false };
    for (int j = 0; j < n; j++) parts_add(&pt, scan_srv(w, kids[j].id, kids[j].title, kids[j].art, title, depth + 1, tree));
    int same = parts_one(&pt);
    if (!nt && same >= 0 && s_rec[same].a.src == w->key && depth > 0) {
        rec_t *r = &s_rec[same];
        env_lock();
        net_uri(r->a.uri, sizeof(r->a.uri), w->key, id);
        env_unlock();
        if (!r->cnew && art && art[0]) set_source(r, 2, art, 0, 0);
        ALOG("album: %s - %s is in parts: plays from %s", r->a.artist, r->a.album, title);
        mine = same;
    }
    free(kids);
    return mine;
}

/* ------------------------------------------------------------ order, saving, loading */
static const char *sort_artist(const char *a)
{
    return !strncasecmp(a, "The ", 4) && a[4] ? a + 4 : a;
}

static int cmp_shelf(const void *x, const void *y)
{
    const album_t *a = &s_rec[*(const int *)x].a, *b = &s_rec[*(const int *)y].a;
    int c = strcasecmp(sort_artist(a->artist), sort_artist(b->artist));
    if (!c) c = strcasecmp(a->album, b->album);
    return c ? c : strcmp(a->key, b->key);
}

static void sort_shelf(void)
{
    env_lock();
    for (int i = 0; i < s_n; i++) s_order[i] = i;
    qsort(s_order, (size_t)s_n, sizeof(int), cmp_shelf);
    s_norder = s_n;
    int c = 0;
    for (int i = 0; i < s_n; i++) if (s_rec[i].a.cover) c++;
    s_st.count = s_n;
    s_st.covers = c;
    env_unlock();
}

static void cover_file(const char *key, char *out, size_t cap)
{
    snprintf(out, cap, "%s/%s.jpg", ALB_DIR, key);
}

static bool save_index(void)
{
    mkdir(ALB_DIR, 0775);
    FILE *f = fopen(ALB_INDEX_TMP, "w");
    if (!f) { ALOG("can't write %s", ALB_INDEX_TMP); return false; }
    fprintf(f, "# Music Only album index 1\n");
    bool ok = true;
    for (int j = 0; j < s_norder && ok; j++) {
        const rec_t *r = &s_rec[s_order[j]];
        ok = fprintf(f, "%s\t%s\t%s\t%s\t%08lx\t%d\t%lu\t%u\t%u\t%lu\t%lu\t%s\n", r->a.key, r->a.artist, r->a.album,
                     r->a.uri, (unsigned long)r->a.src, r->a.cover ? 1 : 0, (unsigned long)r->a.ver, r->miss,
                     r->ckind, (unsigned long)r->coff, (unsigned long)r->clen, r->csrc) > 0;
    }
    if (fclose(f) != 0) ok = false;
    if (!ok) { unlink(ALB_INDEX_TMP); return false; }
    unlink(ALB_INDEX);                                       /* FAT can't rename over a file */
    return rename(ALB_INDEX_TMP, ALB_INDEX) == 0;
}

static void load_index(void)
{
    FILE *f = fopen(ALB_INDEX, "r");
    if (!f) f = fopen(ALB_INDEX_TMP, "r");                   /* power lost between the two steps */
    if (!f) return;
    char *line = env_big(2048);
    char old_cover[CSRC_LEN];
    int n = 0, renamed = 0;
    while (line && fgets(line, 2048, f)) {
        if (line[0] == '#') continue;
        line[strcspn(line, "\r\n")] = 0;
        char *fld[12];
        int nf = 0;
        for (char *p = line; nf < 12;) {
            fld[nf++] = p;
            char *t = strchr(p, '\t');
            if (!t) break;
            *t = 0;
            p = t + 1;
        }
        if (nf < 12 || strlen(fld[0]) != 8 || !grow()) continue;
        rec_t *r = &s_rec[s_n];
        memset(r, 0, sizeof(*r));
        strlcpy(r->a.artist, fld[1], sizeof(r->a.artist));
        strlcpy(r->a.album, fld[2], sizeof(r->a.album));
        strip_disc(r->a.album);
        r->kh = album_key(r->a.artist, r->a.album);         /* keys made by an older version are moved on */
        snprintf(r->a.key, sizeof(r->a.key), "%08lx", (unsigned long)r->kh);
        bool moved = strcmp(r->a.key, fld[0]) != 0;
        int same = find_rec(r->kh);
        if (same >= 0) {                                     /* now the same as one already loaded */
            rec_t *k = &s_rec[same];
            if (fld[5][0] == '1' && !k->a.cover) {           /* it has no cover and this has: keep this one's */
                char new_cover[CSRC_LEN];
                cover_file(fld[0], old_cover, sizeof(old_cover));
                cover_file(k->a.key, new_cover, sizeof(new_cover));
                unlink(new_cover);
                if (rename(old_cover, new_cover) == 0) {
                    k->a.cover = true;
                    k->a.ver = (uint32_t)strtoul(fld[6], NULL, 10);
                    if (k->a.ver > s_ver) s_ver = k->a.ver;
                    k->ckind = (uint8_t)atoi(fld[8]);
                    k->coff = (uint32_t)strtoul(fld[9], NULL, 10);
                    k->clen = (uint32_t)strtoul(fld[10], NULL, 10);
                    strlcpy(k->csrc, fld[11], sizeof(k->csrc));
                }
            } else if (moved && fld[5][0] == '1') { cover_file(fld[0], old_cover, sizeof(old_cover)); unlink(old_cover); }
            renamed++;
            continue;
        }
        if (moved && fld[5][0] == '1') {
            char new_cover[CSRC_LEN];
            cover_file(fld[0], old_cover, sizeof(old_cover));
            cover_file(r->a.key, new_cover, sizeof(new_cover));
            unlink(new_cover);
            if (rename(old_cover, new_cover) != 0) fld[5] = "0";
        }
        if (moved) renamed++;
        strlcpy(r->a.uri, fld[3], sizeof(r->a.uri));
        r->a.src = (uint32_t)strtoul(fld[4], NULL, 16);
        r->a.cover = fld[5][0] == '1';
        r->a.ver = (uint32_t)strtoul(fld[6], NULL, 10);
        r->miss = (uint8_t)atoi(fld[7]);
        r->ckind = (uint8_t)atoi(fld[8]);
        r->coff = (uint32_t)strtoul(fld[9], NULL, 10);
        r->clen = (uint32_t)strtoul(fld[10], NULL, 10);
        strlcpy(r->csrc, fld[11], sizeof(r->csrc));
        if (r->a.ver > s_ver) s_ver = r->a.ver;
        env_lock();
        s_n++;
        env_unlock();
        n++;
    }
    free(line);
    fclose(f);
    sort_shelf();
    ALOG("%d albums in the index, %d with covers", s_st.count, s_st.covers);
    if (renamed) { ALOG("%d album(s) renamed or merged by the newer name rules", renamed); save_index(); }
}

/* ------------------------------------------------------------ covers */
static void make_covers(void)
{
    int todo = 0;
    for (int i = 0; i < s_n; i++) if (!s_rec[i].a.cover && s_rec[i].ckind && !s_rec[i].cfail) todo++;
    env_lock();
    s_st.todo = todo;
    s_st.done = 0;
    env_unlock();
    if (!todo) return;
    uint8_t *net = NULL;                                    /* for downloads, made when first needed */
    ALOG("making %d cover(s)", todo);
    int made = 0, failed = 0;
    char path[CSRC_LEN], tmp[CSRC_LEN];
    for (int i = 0; i < s_n; i++) {
        rec_t *r = &s_rec[i];
        if (r->a.cover || !r->ckind || r->cfail) continue;
        status_doing("Covers: %s - %s", r->a.artist, r->a.album);
        size_t n = 0;
        uint8_t *buf = NULL, *own = NULL;                   /* a file's picture: just its size, freed after */
        const char *why = "couldn't read the picture";
        if (r->ckind == 1) {
            uint32_t len = r->clen;
            FILE *f = len && len <= COVER_IN_MAX ? fopen(r->csrc, "rb") : NULL;
            if (f && (own = buf = env_big(len)) == NULL) why = "not enough memory";
            if (f && buf && fseek(f, (long)r->coff, SEEK_SET) == 0) n = fread(buf, 1, len, f);
            if (f) fclose(f);
            if (n != len) n = 0;
        } else {
            if (!net) net = env_big(COVER_NET_MAX);
            if ((buf = net) != NULL) n = env_fetch(r->csrc, buf, COVER_NET_MAX);
            else why = "not enough memory";
        }
        if (n) {
            cover_file(r->a.key, path, sizeof(path));
            snprintf(tmp, sizeof(tmp), "%s/%s.tmp", ALB_DIR, r->a.key);
            why = env_make_cover(buf, n, tmp);
            if (!why) {
                unlink(path);
                if (rename(tmp, path) != 0) { why = "couldn't save it"; unlink(tmp); }
            }
        }
        env_lock();
        if (!why) { r->a.cover = true; r->a.ver = ++s_ver; s_st.covers++; made++; }
        else { r->cfail = true; failed++; }
        s_st.done++;
        env_unlock();
        if (why && failed <= 10) ALOG("no cover for %s - %s: %s (%s)", r->a.artist, r->a.album, why, r->csrc);
        free(own);
        env_pause(5);
    }
    free(net);
    ALOG("covers: %d made, %d couldn't be", made, failed);
}

/* Step 44c: albums on the card with no picture of their own, from the Cover Art Archive, as Now playing
 * finds them (the same copies on the card, /sdcard/.covers, so each album is asked about once). */
static void archive_covers(void)
{
    int todo = 0;
    for (int i = 0; i < s_n; i++) {
        rec_t *r = &s_rec[i];
        if (!r->a.cover && !r->ckind && r->a.src == 0 && env_archive_state(r->a.artist, r->a.album) != 2) todo++;
    }
    if (!todo) return;
    ALOG("looking up %d cover(s) in the Cover Art Archive", todo);
    env_lock();
    s_st.todo += todo;
    env_unlock();
    uint8_t *buf = env_big(COVER_NET_MAX);
    if (!buf) { ALOG("not enough memory to look up covers"); return; }
    int made = 0, none = 0;
    char path[CSRC_LEN], tmp[CSRC_LEN];
    for (int i = 0; i < s_n; i++) {
        rec_t *r = &s_rec[i];
        if (r->a.cover || r->ckind || r->a.src != 0 || env_archive_state(r->a.artist, r->a.album) == 2) continue;
        status_doing("Covers online: %s - %s", r->a.artist, r->a.album);
        size_t n = env_archive(r->a.artist, r->a.album, buf, COVER_NET_MAX);
        const char *why = n ? NULL : "none found";
        if (n) {
            cover_file(r->a.key, path, sizeof(path));
            snprintf(tmp, sizeof(tmp), "%s/%s.tmp", ALB_DIR, r->a.key);
            why = env_make_cover(buf, n, tmp);
            if (!why) {
                unlink(path);
                if (rename(tmp, path) != 0) { why = "couldn't save it"; unlink(tmp); }
            }
        }
        env_lock();
        if (!why) { r->a.cover = true; r->a.ver = ++s_ver; s_st.covers++; made++; }
        else none++;
        s_st.done++;
        env_unlock();
        if (!why) ALOG("cover from the archive: %s - %s", r->a.artist, r->a.album);
        env_pause(5);
    }
    free(buf);
    ALOG("archive covers: %d found, %d not (yet)", made, none);
}

/* ------------------------------------------------------------ one pass */
static void set_state(alb_state_t s)
{
    env_lock();
    s_st.state = s;
    env_unlock();
}

static void drop(int i)
{
    char path[CSRC_LEN];
    if (s_rec[i].a.cover) { cover_file(s_rec[i].a.key, path, sizeof(path)); unlink(path); }
    ALOG("gone: %s - %s", s_rec[i].a.artist, s_rec[i].a.album);
    env_lock();
    s_rec[i] = s_rec[s_n - 1];
    s_n--;
    s_norder = 0;                                           /* sorted again straight after */
    env_unlock();
}

static void pass(void)
{
    int64_t t0 = env_now_us();
    if (!env_sd_ok()) { status_doing("No SD card: covers are kept on it%s%s", "", ""); return; }
    mkdir(ALB_DIR, 0775);
    s_new = 0;
    for (int i = 0; i < s_n; i++) { s_rec[i].seen = false; s_rec[i].cfail = false; }

    set_state(ALB_SD);
    bool sd_read = false;
    s_tags = env_big(sizeof(alb_tags_t) * SD_SAMPLE);
    if (s_tags) {
        DIR *d = opendir(ALB_ROOT);
        s_sd_err = false;
        if (d) { closedir(d); scan_sd(ALB_ROOT, 0, ""); sd_read = env_sd_ok() && !s_sd_err; }
        if (s_sd_err) ALOG("the SD card couldn't all be read: no albums dropped this time%s", "");
        free(s_tags);
        s_tags = NULL;
    }

    set_state(ALB_SERVERS);
    uint32_t read_ok[UPNP_MAX_SRV_ALB];
    int nread = 0;
    upnp_server_t *sv = env_big(sizeof(upnp_server_t) * UPNP_MAX_SRV_ALB);
    srv_walk_t w = { 0 };
    w.items = env_big(sizeof(upnp_item_t) * SRV_ITEMS);
    int nsv = (sv && w.items) ? env_servers(sv, UPNP_MAX_SRV_ALB) : -1;
    for (int s = 0; s < nsv; s++) {
        w.sv = &sv[s];
        w.key = server_key(&sv[s]);
        w.browses = 0;
        w.partial = false;
        int before = 0;
        for (int i = 0; i < s_n; i++) if (s_rec[i].seen && s_rec[i].a.src == w.key) before++;
        status_doing("Reading %s%s", sv[s].name, "");
        scan_srv(&w, "0", sv[s].name, "", "", 0, false);
        int after = 0;
        for (int i = 0; i < s_n; i++) if (s_rec[i].seen && s_rec[i].a.src == w.key) after++;
        ALOG("%s: %d albums from %d folders%s", sv[s].name, after - before, w.browses,
             w.partial ? " (not all of it could be read)" : "");
        if (!w.partial) read_ok[nread++] = w.key;
    }
    free(w.items);
    free(sv);

    for (int i = s_n - 1; i >= 0; i--) {
        rec_t *r = &s_rec[i];
        if (r->seen) continue;
        bool read = r->a.src == 0 ? sd_read : false;
        for (int k = 0; k < nread && !read; k++) if (read_ok[k] == r->a.src) read = true;
        if (read || ++r->miss >= MISS_PASSES) drop(i);
    }
    if (s_new > NEW_LOGGED) ALOG("... and %d more new albums", s_new - NEW_LOGGED);
    sort_shelf();
    save_index();

    set_state(ALB_COVERS);
    if (s_remake) {                                         /* asked for: every cover from its source again */
        s_remake = false;
        int n = 0;
        env_lock();
        for (int i = 0; i < s_n; i++) {
            rec_t *r = &s_rec[i];
            if (!r->ckind && r->a.src != 0) continue;       /* no picture to make one from: left as it is */
            if (r->a.cover) { r->a.cover = false; s_st.covers--; n++; }
            r->cfail = false;
        }
        env_unlock();
        ALOG("making %d cover(s) again, as asked", n);
    }
    make_covers();
    archive_covers();                                       /* step 44c: the rest, from the Cover Art Archive */
    sort_shelf();
    save_index();
    env_lock();
    s_st.state = ALB_IDLE;
    s_st.last_us = env_now_us();
    snprintf(s_st.doing, sizeof(s_st.doing), "%d albums, %d with covers", s_st.count, s_st.covers);
    env_unlock();
    ALOG("album index: %d albums, %d with covers (%d s)", s_st.count, s_st.covers,
         (int)((env_now_us() - t0) / 1000000));
}

/* ------------------------------------------------------------ for anyone */
void albums_get_status(albums_status_t *out)
{
    env_lock();
    *out = s_st;
    out->ver = s_ver;
    env_unlock();
}

int albums_count(void)
{
    env_lock();
    int n = s_norder;
    env_unlock();
    return n;
}

bool albums_get(int i, album_t *out)
{
    env_lock();
    bool ok = i >= 0 && i < s_norder;
    if (ok) *out = s_rec[s_order[i]].a;
    env_unlock();
    return ok;
}

void albums_key_for(const char *artist, const char *album, char out[9])
{
    char name[128];
    strlcpy(name, album ? album : "", sizeof(name));
    strip_disc(name);
    snprintf(out, 9, "%08lx", (unsigned long)album_key(artist ? artist : "", name));
}

bool albums_cover_path(const char *key, char *out, size_t cap)
{
    if (!key || strlen(key) != 8) return false;
    for (int i = 0; i < 8; i++) if (!isxdigit((unsigned char)key[i])) return false;
    char k[9];
    for (int i = 0; i < 9; i++) k[i] = (char)tolower((unsigned char)key[i]);
    cover_file(k, out, cap);
    struct stat st;
    return stat(out, &st) == 0 && st.st_size > 0;
}

#ifndef ALBUMS_HOST
/* ============================================================ ESP-IDF */
#include <stdarg.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "storage.h"
#include "meta.h"
#include "dec.h"
#include "upnp.h"
#include "net.h"
#include "art_jpeg.h"
#include "art_png.h"
#include "art.h"                   /* the Cover Art Archive, shared with Now playing (step 44c) */
#include "art_jenc.h"

static const char *TAG = "albums";
static SemaphoreHandle_t s_mx, s_kick;
EXT_RAM_BSS_ATTR static flac_meta_t s_m;                     /* the album task's */

static void alog(const char *fmt, ...)
{
    char b[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    ESP_LOGI(TAG, "%s", b);
}

static void env_lock(void) { if (s_mx) xSemaphoreTake(s_mx, portMAX_DELAY); }
static void env_unlock(void) { if (s_mx) xSemaphoreGive(s_mx); }
static int64_t env_now_us(void) { return esp_timer_get_time(); }
static void *env_big(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }
static void *env_realloc(void *p, size_t n) { return heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM); }
static void env_pause(int ms) { vTaskDelay(pdMS_TO_TICKS(ms)); }
static bool env_sd_ok(void) { return storage_mounted(SRC_SD); }
static bool env_is_audio(const char *name) { return fmt_from_name(name) != FMT_UNKNOWN; }

static bool env_tags(const char *path, alb_tags_t *t)
{
    const char *why = NULL;
    if (!meta_read(path, &s_m, &why)) return false;
    strlcpy(t->artist, s_m.artist, sizeof(t->artist));
    strlcpy(t->albumartist, s_m.albumartist, sizeof(t->albumartist));
    strlcpy(t->album, s_m.album, sizeof(t->album));
    t->pic = s_m.has_picture && (strstr(s_m.picture_mime, "jpeg") || strstr(s_m.picture_mime, "jpg") ||
                                 strstr(s_m.picture_mime, "png"));
    t->pic_off = s_m.picture_offset;
    t->pic_len = s_m.picture_bytes;
    return true;
}

static int env_servers(upnp_server_t *out, int cap)
{
    if (!net_is_up()) return -1;
    return upnp_discover(out, cap);
}

static bool env_browse(const upnp_server_t *s, const char *id, upnp_item_t *items, int cap, int *got)
{
    uint32_t total = 0;
    const char *why = NULL;
    bool ok = upnp_browse(s, id, items, cap, got, &total, &why);
    vTaskDelay(pdMS_TO_TICKS(20));                           /* leave the server and the network some room */
    return ok;
}

typedef struct { uint8_t *buf; size_t len, cap; bool over; } dl_t;

static esp_err_t dl_event(esp_http_client_event_t *e)
{
    dl_t *d = e->user_data;
    if (e->event_id == HTTP_EVENT_ON_DATA && d && esp_http_client_get_status_code(e->client) == 200) {
        if (d->len + (size_t)e->data_len > d->cap) { d->over = true; return ESP_OK; }
        memcpy(d->buf + d->len, e->data, e->data_len);
        d->len += e->data_len;
    }
    return ESP_OK;
}

static size_t env_fetch(const char *url, uint8_t *buf, size_t cap)
{
    dl_t d = { buf, 0, cap, false };
    bool tls = !strncasecmp(url, "https:", 6);
    esp_http_client_config_t cfg = {
        .url = url, .event_handler = dl_event, .user_data = &d, .timeout_ms = 10000,
        .buffer_size = 2048, .buffer_size_tx = 1024,
        .crt_bundle_attach = tls ? esp_crt_bundle_attach : NULL,
    };
    if (tls) net_https_begin();
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    int code = -1;
    if (c) {
        if (esp_http_client_perform(c) == ESP_OK) code = esp_http_client_get_status_code(c);
        esp_http_client_cleanup(c);
    }
    if (tls) net_https_end();
    if (code != 200 || d.over) return 0;
    return d.len;
}

static size_t env_archive(const char *artist, const char *album, uint8_t *buf, size_t cap)
{
    return art_archive_cover(artist, album, buf, cap);
}

static int env_archive_state(const char *artist, const char *album)
{
    return art_archive_state(artist, album);
}

static const char *env_make_cover(const uint8_t *img, size_t n, const char *path)
{
    uint16_t *pix = NULL;
    int w = 0, h = 0;
    const char *why;
    if (n >= 8 && !memcmp(img, "\x89PNG", 4)) {
        unsigned sw, sh;
        why = png_decode_fit(img, n, ALBUM_COVER, &pix, &w, &h, &sw, &sh);
    } else if (n >= 3 && img[0] == 0xFF && img[1] == 0xD8) {
        int sw, sh;
        why = jpeg_sw_decode_fit(img, n, ALBUM_COVER, &pix, &w, &h, &sw, &sh);
    } else why = "not a JPEG or PNG";
    if (why) return why;
    size_t len = 0;
    uint8_t *jpg = jpeg_encode_rgb565(pix, w, h, 85, &len, env_big);
    heap_caps_free(pix);
    if (!jpg) return "out of memory";
    FILE *f = fopen(path, "wb");
    bool ok = f && fwrite(jpg, 1, len, f) == len;
    if (f && fclose(f) != 0) ok = false;
    free(jpg);
    if (!ok) { unlink(path); return "couldn't save it"; }
    return NULL;
}

static void albums_task(void *arg)
{
    while (!storage_mounted(SRC_SD)) vTaskDelay(pdMS_TO_TICKS(1000));
    load_index();
    xSemaphoreTake(s_kick, pdMS_TO_TICKS(15000));            /* let start-up settle (or go now if asked) */
    for (;;) {
        pass();
        /* a day, an hour at a time: pdMS_TO_TICKS(24 h) overflows 32 bits at 1000 ticks a second
         * (it came out as 8.3 minutes, so the whole card and server were read again every 8 minutes) */
        for (int h = 0; h < 24; h++) if (xSemaphoreTake(s_kick, pdMS_TO_TICKS(3600 * 1000)) == pdTRUE) break;
        while (!storage_mounted(SRC_SD)) vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

void albums_start(void)
{
    if (s_mx) return;
    s_mx = xSemaphoreCreateMutex();
    s_kick = xSemaphoreCreateBinary();
    snprintf(s_st.doing, sizeof(s_st.doing), "Waiting for the SD card");
    if (xTaskCreateWithCaps(albums_task, "albums", 16384, NULL, 1, NULL, MALLOC_CAP_SPIRAM) != pdPASS)
        ESP_LOGE(TAG, "couldn't start");
}

void albums_refresh(void)
{
    if (s_kick) xSemaphoreGive(s_kick);
}

void albums_remake_covers(void)
{
    s_remake = true;
    albums_refresh();
}
#endif
