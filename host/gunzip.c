/*
 * gunzip.c - minimal gzip/DEFLATE decoder (RFC 1951/1952).
 *
 * Canonical-Huffman decoding in the style of Mark Adler's "puff". Written
 * for clarity, not speed: it decodes one bit at a time, which is plenty fast
 * for the SingleStepTests files. Each gzip member's CRC32 and size are
 * checked, so a decoder bug shows up as an error, not as garbage JSON.
 */
#include <stdlib.h>
#include <string.h>
#include "gunzip.h"

#define MAXBITS 15

typedef struct {
    const uint8_t *in;
    size_t inlen, inpos;
    uint32_t bitbuf;   /* always holds fewer than 8 unconsumed bits between calls */
    int bitcnt;
    uint8_t *out;
    size_t outlen, outcap;
    int err;
} inf_t;

typedef struct {
    short count[MAXBITS + 1]; /* number of codes of each length */
    short symbol[288];        /* symbols ordered by code */
} huff_t;

static unsigned bits(inf_t *s, int need)
{
    uint32_t val = s->bitbuf;
    while (s->bitcnt < need) {
        if (s->inpos >= s->inlen) {
            s->err = -2; /* input ran out */
            return 0;
        }
        val |= (uint32_t)s->in[s->inpos++] << s->bitcnt;
        s->bitcnt += 8;
    }
    s->bitbuf = val >> need;
    s->bitcnt -= need;
    return val & ((1u << need) - 1u);
}

static int grow(inf_t *s, size_t extra)
{
    size_t cap;
    uint8_t *p;

    if (s->out && s->outlen + extra <= s->outcap)
        return 0;
    cap = s->outcap ? s->outcap : (size_t)1 << 20;
    while (cap < s->outlen + extra)
        cap *= 2;
    p = realloc(s->out, cap + 1); /* +1: room for a terminating NUL */
    if (!p) {
        s->err = -3;
        return -1;
    }
    s->out = p;
    s->outcap = cap;
    return 0;
}

static int decode(inf_t *s, const huff_t *h)
{
    int code = 0, first = 0, index = 0, len;

    for (len = 1; len <= MAXBITS; len++) {
        int count;
        code |= (int)bits(s, 1);
        count = h->count[len];
        if (code - count < first)
            return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

/* Returns 0 for a complete code, >0 incomplete, <0 over-subscribed. */
static int build(huff_t *h, const short *length, int n)
{
    short offs[MAXBITS + 1];
    int left = 1, len, sym;

    memset(h->count, 0, sizeof h->count);
    for (sym = 0; sym < n; sym++)
        h->count[length[sym]]++;
    if (h->count[0] == n)
        return 0;
    for (len = 1; len <= MAXBITS; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0)
            return left;
    }
    offs[1] = 0;
    for (len = 1; len < MAXBITS; len++)
        offs[len + 1] = (short)(offs[len] + h->count[len]);
    for (sym = 0; sym < n; sym++)
        if (length[sym] != 0)
            h->symbol[offs[length[sym]]++] = (short)sym;
    return left;
}

static const short lbase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const short lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                               3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const short dbase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
                                193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
                                6145, 8193, 12289, 16385, 24577};
static const short dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6,
                               6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static int codes(inf_t *s, const huff_t *lencode, const huff_t *distcode)
{
    for (;;) {
        int sym = decode(s, lencode);
        if (s->err)
            return s->err;
        if (sym < 0)
            return -10;
        if (sym < 256) {
            if (grow(s, 1))
                return s->err;
            s->out[s->outlen++] = (uint8_t)sym;
        } else if (sym == 256) {
            return 0;
        } else {
            size_t len, dist, i;
            int dsym;
            uint8_t *dst;
            const uint8_t *src;

            sym -= 257;
            if (sym >= 29)
                return -11;
            len = (size_t)lbase[sym] + bits(s, lext[sym]);
            dsym = decode(s, distcode);
            if (s->err)
                return s->err;
            if (dsym < 0 || dsym >= 30)
                return -12;
            dist = (size_t)dbase[dsym] + bits(s, dext[dsym]);
            if (s->err)
                return s->err;
            if (dist > s->outlen)
                return -13;
            if (grow(s, len))
                return s->err;
            dst = s->out + s->outlen;
            src = dst - dist;
            for (i = 0; i < len; i++) /* byte by byte: source and destination may overlap */
                dst[i] = src[i];
            s->outlen += len;
        }
    }
}

static int stored(inf_t *s)
{
    unsigned len, nlen;

    s->bitbuf = 0; /* skip to the next byte boundary */
    s->bitcnt = 0;
    if (s->inpos + 4 > s->inlen)
        return -2;
    len = s->in[s->inpos] | (s->in[s->inpos + 1] << 8);
    nlen = s->in[s->inpos + 2] | (s->in[s->inpos + 3] << 8);
    s->inpos += 4;
    if (len != (~nlen & 0xFFFFu))
        return -4;
    if (s->inpos + len > s->inlen)
        return -2;
    if (grow(s, len))
        return s->err;
    memcpy(s->out + s->outlen, s->in + s->inpos, len);
    s->outlen += len;
    s->inpos += len;
    return 0;
}

static int fixed(inf_t *s)
{
    static huff_t lencode, distcode;
    static int built = 0;

    if (!built) {
        short lengths[288];
        int sym;
        for (sym = 0; sym < 144; sym++) lengths[sym] = 8;
        for (; sym < 256; sym++) lengths[sym] = 9;
        for (; sym < 280; sym++) lengths[sym] = 7;
        for (; sym < 288; sym++) lengths[sym] = 8;
        build(&lencode, lengths, 288);
        for (sym = 0; sym < 30; sym++) lengths[sym] = 5;
        build(&distcode, lengths, 30);
        built = 1;
    }
    return codes(s, &lencode, &distcode);
}

static int dynamic(inf_t *s)
{
    static const short order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    short lengths[320];
    huff_t lencode, distcode;
    int nlen, ndist, ncode, index;

    nlen = (int)bits(s, 5) + 257;
    ndist = (int)bits(s, 5) + 1;
    ncode = (int)bits(s, 4) + 4;
    if (s->err)
        return s->err;
    if (nlen > 286 || ndist > 30)
        return -5;
    for (index = 0; index < ncode; index++)
        lengths[order[index]] = (short)bits(s, 3);
    for (; index < 19; index++)
        lengths[order[index]] = 0;
    if (s->err)
        return s->err;
    if (build(&lencode, lengths, 19) != 0)
        return -6;

    index = 0;
    while (index < nlen + ndist) {
        int sym = decode(s, &lencode);
        if (s->err)
            return s->err;
        if (sym < 0)
            return -7;
        if (sym < 16) {
            lengths[index++] = (short)sym;
        } else {
            short len = 0;
            if (sym == 16) {
                if (index == 0)
                    return -8;
                len = lengths[index - 1];
                sym = 3 + (int)bits(s, 2);
            } else if (sym == 17) {
                sym = 3 + (int)bits(s, 3);
            } else {
                sym = 11 + (int)bits(s, 7);
            }
            if (index + sym > nlen + ndist)
                return -9;
            while (sym--)
                lengths[index++] = len;
        }
    }
    if (lengths[256] == 0)
        return -9;
    if (build(&lencode, lengths, nlen) < 0)
        return -10;
    if (build(&distcode, lengths + nlen, ndist) < 0)
        return -11;
    return codes(s, &lencode, &distcode);
}

static int inflate_blocks(inf_t *s)
{
    int last, type, err;

    do {
        last = (int)bits(s, 1);
        type = (int)bits(s, 2);
        if (s->err)
            return s->err;
        switch (type) {
        case 0:  err = stored(s); break;
        case 1:  err = fixed(s); break;
        case 2:  err = dynamic(s); break;
        default: err = -1; break;
        }
        if (err)
            return err;
    } while (!last);
    return 0;
}

static uint32_t crc32_calc(const uint8_t *p, size_t n)
{
    static uint32_t table[256];
    static int init = 0;
    uint32_t crc = 0xFFFFFFFFu;

    if (!init) {
        uint32_t i;
        for (i = 0; i < 256; i++) {
            uint32_t c = i;
            int k;
            for (k = 0; k < 8; k++)
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = 1;
    }
    while (n--)
        crc = table[(crc ^ *p++) & 0xFFu] ^ (crc >> 8);
    return ~crc;
}

static uint32_t rd32le(const uint8_t *p)
{
    return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int gunzip(const uint8_t *in, size_t inlen, uint8_t **out, size_t *outlen)
{
    inf_t s;
    size_t pos = 0;
    int err = 0;

    memset(&s, 0, sizeof s);
    s.in = in;
    s.inlen = inlen;
    *out = NULL;
    *outlen = 0;

    /* The trailer of the (last) member holds the uncompressed size. */
    if (inlen >= 18 && grow(&s, rd32le(in + inlen - 4)))
        return s.err;

    while (pos < inlen) {
        size_t start = s.outlen;
        unsigned flg;

        if (inlen - pos < 18 || in[pos] != 0x1F || in[pos + 1] != 0x8B || in[pos + 2] != 8) {
            if (pos > 0)
                break; /* padding after the last member */
            err = -20;
            goto fail;
        }
        flg = in[pos + 3];
        pos += 10;
        if (flg & 4) { /* FEXTRA */
            pos += 2 + (in[pos] | ((size_t)in[pos + 1] << 8));
        }
        if (flg & 8) { /* FNAME */
            while (pos < inlen && in[pos]) pos++;
            pos++;
        }
        if (flg & 16) { /* FCOMMENT */
            while (pos < inlen && in[pos]) pos++;
            pos++;
        }
        if (flg & 2) /* FHCRC */
            pos += 2;
        if (pos >= inlen) {
            err = -20;
            goto fail;
        }

        s.inpos = pos;
        s.bitbuf = 0;
        s.bitcnt = 0;
        err = inflate_blocks(&s);
        if (err)
            goto fail;
        pos = s.inpos;
        if (pos + 8 > inlen) {
            err = -2;
            goto fail;
        }
        if (crc32_calc(s.out + start, s.outlen - start) != rd32le(in + pos)) {
            err = -21;
            goto fail;
        }
        if ((uint32_t)(s.outlen - start) != rd32le(in + pos + 4)) {
            err = -22;
            goto fail;
        }
        pos += 8;
    }

    if (grow(&s, 1))
        return s.err;
    s.out[s.outlen] = 0;
    *out = s.out;
    *outlen = s.outlen;
    return 0;

fail:
    free(s.out);
    return err;
}
