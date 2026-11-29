/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/* Which board a firmware image is for (see board.h): every image carries a mark,
 * "\x01MSBOARD=<board>\x01", and a web update looks for it in the file as it arrives.
 * The search key is put together at run time (not stored as text), so the only copy of
 * the key in an image is its own mark. */
#include "board.h"
#include <string.h>
#include <stdint.h>

#define MARK_LEN 9                                /* "\x01MSBOARD=" */

const char k_board_mark[] __attribute__((used)) = "\x01" "MSBOARD=" BOARD_ID "\x01";
/* board_id() reads the mark through this. A plain read gets worked out by the compiler (at -O2 / -Og
 * it knows the bytes), which leaves nothing using the mark, and the linker then drops it from the
 * image - so a web update couldn't see which board the firmware is for. The volatile pointer can't
 * be worked out, so the mark stays in. */
static const char *volatile s_mark = k_board_mark;

static void mark_key(char key[MARK_LEN])
{
    static const uint8_t k[MARK_LEN] = { 0x01 ^ 0x5a, 'M' ^ 0x5a, 'S' ^ 0x5a, 'B' ^ 0x5a, 'O' ^ 0x5a,
                                         'A' ^ 0x5a, 'R' ^ 0x5a, 'D' ^ 0x5a, '=' ^ 0x5a };
    volatile uint8_t x = 0x5a;                    /* volatile: never folded into a stored string */
    for (int i = 0; i < MARK_LEN; i++) key[i] = (char)(k[i] ^ x);
}

/* a whole mark (key, a name, the closing \x01) in p..p+n: the name into s->found */
static bool find_in(board_mark_scan_t *s, const char *p, size_t n)
{
    char key[MARK_LEN];
    mark_key(key);
    const char *end = p + n;
    for (const char *q = p; q + MARK_LEN < end; q++) {
        q = memchr(q, 0x01, (size_t)(end - q));
        if (!q || q + MARK_LEN >= end) return false;
        if (memcmp(q, key, MARK_LEN) != 0) continue;
        const char *name = q + MARK_LEN;
        size_t i = 0;
        while (name + i < end && i < sizeof(s->found) - 1 && name[i] != 0x01) i++;
        if (i > 0 && name + i < end && name[i] == 0x01) {
            memcpy(s->found, name, i);
            s->found[i] = 0;
            return true;
        }
    }
    return false;
}

void board_mark_scan(board_mark_scan_t *s, const void *data, size_t len)
{
    const char *d = data;
    if (s->found[0] || !len) return;
    /* a mark that started in the previous piece */
    char b[sizeof(s->tail) + 40];
    size_t h = len < 40 ? len : 40;
    memcpy(b, s->tail, (size_t)s->tail_len);
    memcpy(b + s->tail_len, d, h);
    if (s->tail_len && find_in(s, b, (size_t)s->tail_len + h)) return;
    if (find_in(s, d, len)) return;
    /* keep the last 31 bytes for the next piece */
    const size_t keep = sizeof(s->tail) - 1;
    if (len >= keep) {
        memcpy(s->tail, d + len - keep, keep);
        s->tail_len = (int)keep;
    } else {
        size_t old = (size_t)s->tail_len + len > keep ? keep - len : (size_t)s->tail_len;
        memmove(s->tail, s->tail + s->tail_len - old, old);
        memcpy(s->tail + old, d, len);
        s->tail_len = (int)(old + len);
    }
}

const char *board_mark_found(const board_mark_scan_t *s)
{
    return s->found[0] ? s->found : NULL;
}

/* this firmware's own board, read from its mark (which also keeps the mark in the image) */
const char *board_id(void)
{
    static char id[24];
    if (!id[0]) {
        const char *m = s_mark;
        size_t n = strlen(m + MARK_LEN);
        if (n && m[MARK_LEN + n - 1] == 0x01) n--;
        if (n >= sizeof(id)) n = sizeof(id) - 1;
        memcpy(id, m + MARK_LEN, n);
    }
    return id;
}
