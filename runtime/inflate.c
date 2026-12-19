/* inflate.c - raw DEFLATE decoder (RFC 1951), enough for reading APK assets without zlib.
 * rt_inflate(src, srclen, dst, dstlen) returns the number of bytes written, or -1 on bad data. */
#include <stdint.h>
#include <stddef.h>
#include <string.h>

typedef struct { const uint8_t *s; size_t n, pos; uint32_t bitbuf; int bitcnt; int err; } Bits;
typedef struct { uint16_t count[16]; uint16_t symbol[288]; } Huff;

static int getbits(Bits *b, int need) {
    uint32_t v = b->bitbuf;
    while (b->bitcnt < need) {
        if (b->pos >= b->n) { b->err = 1; return 0; }
        v |= (uint32_t)b->s[b->pos++] << b->bitcnt; b->bitcnt += 8;
    }
    b->bitbuf = v >> need; b->bitcnt -= need;
    return (int)(v & ((1u << need) - 1));
}
/* canonical Huffman decode, one bit at a time (codes are stored MSB-first) */
static int decode(Bits *b, const Huff *h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len < 16; len++) {
        code |= getbits(b, 1);
        int count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count; first += count; first <<= 1; code <<= 1;
        if (b->err) return -1;
    }
    return -1;
}
/* returns 0 ok, <0 over-subscribed, >0 incomplete (allowed for single-code distance trees) */
static int build(Huff *h, const uint8_t *len, int n) {
    uint16_t offs[16];
    memset(h->count, 0, sizeof h->count);
    for (int s = 0; s < n; s++) h->count[len[s]]++;
    if (h->count[0] == n) return 0;
    int left = 1;
    for (int l = 1; l < 16; l++) { left <<= 1; left -= h->count[l]; if (left < 0) return left; }
    offs[1] = 0;
    for (int l = 1; l < 15; l++) offs[l + 1] = offs[l] + h->count[l];
    for (int s = 0; s < n; s++) if (len[s]) h->symbol[offs[len[s]]++] = (uint16_t)s;
    return left;
}
static const uint16_t LBASE[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
static const uint8_t  LEXT[29]  = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
static const uint16_t DBASE[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
static const uint8_t  DEXT[30]  = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};

static int codes(Bits *b, uint8_t *out, size_t cap, size_t *op, const Huff *lh, const Huff *dh) {
    for (;;) {
        int sym = decode(b, lh);
        if (sym < 0 || b->err) return -1;
        if (sym < 256) { if (*op >= cap) return -1; out[(*op)++] = (uint8_t)sym; continue; }
        if (sym == 256) return 0;
        sym -= 257; if (sym >= 29) return -1;
        size_t len = LBASE[sym] + (size_t)getbits(b, LEXT[sym]);
        int ds = decode(b, dh); if (ds < 0 || ds >= 30) return -1;
        size_t dist = DBASE[ds] + (size_t)getbits(b, DEXT[ds]);
        if (b->err || dist > *op || *op + len > cap) return -1;
        for (size_t i = 0; i < len; i++, (*op)++) out[*op] = out[*op - dist];
    }
}
long long rt_inflate(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen) {
    Bits b = { src, srclen, 0, 0, 0, 0 };
    size_t op = 0; int last;
    static const uint8_t ORDER[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
    do {
        last = getbits(&b, 1);
        int type = getbits(&b, 2);
        if (b.err) return -1;
        if (type == 0) {                                   /* stored */
            b.bitbuf = 0; b.bitcnt = 0;
            if (b.pos + 4 > b.n) return -1;
            unsigned len = b.s[b.pos] | (b.s[b.pos + 1] << 8), nlen = b.s[b.pos + 2] | (b.s[b.pos + 3] << 8);
            b.pos += 4;
            if (len != (~nlen & 0xffff) || b.pos + len > b.n || op + len > dstlen) return -1;
            memcpy(dst + op, b.s + b.pos, len); b.pos += len; op += len;
        } else if (type == 1) {                            /* fixed Huffman */
            static Huff lf, df; static int init;
            if (!init) {
                uint8_t l[288]; int s = 0;
                for (; s < 144; s++) l[s] = 8; for (; s < 256; s++) l[s] = 9; for (; s < 280; s++) l[s] = 7; for (; s < 288; s++) l[s] = 8;
                build(&lf, l, 288);
                for (s = 0; s < 30; s++) l[s] = 5;
                build(&df, l, 30);
                init = 1;
            }
            if (codes(&b, dst, dstlen, &op, &lf, &df)) return -1;
        } else if (type == 2) {                            /* dynamic Huffman */
            int nlen = getbits(&b, 5) + 257, ndist = getbits(&b, 5) + 1, ncode = getbits(&b, 4) + 4;
            if (b.err || nlen > 286 || ndist > 30) return -1;
            uint8_t l[320]; memset(l, 0, sizeof l);
            for (int i = 0; i < ncode; i++) l[ORDER[i]] = (uint8_t)getbits(&b, 3);
            Huff lh, dh;
            if (build(&lh, l, 19) != 0) return -1;
            int i = 0;
            while (i < nlen + ndist) {
                int sym = decode(&b, &lh);
                if (sym < 0 || b.err) return -1;
                if (sym < 16) { l[i++] = (uint8_t)sym; continue; }
                int rep, val = 0;
                if (sym == 16) { if (i == 0) return -1; val = l[i - 1]; rep = 3 + getbits(&b, 2); }
                else if (sym == 17) rep = 3 + getbits(&b, 3);
                else rep = 11 + getbits(&b, 7);
                if (i + rep > nlen + ndist) return -1;
                while (rep--) l[i++] = (uint8_t)val;
            }
            if (l[256] == 0) return -1;
            int e = build(&lh, l, nlen); if (e < 0 || (e > 0 && nlen - lh.count[0] != 1)) return -1;
            e = build(&dh, l + nlen, ndist); if (e < 0 || (e > 0 && ndist - dh.count[0] != 1)) return -1;
            if (codes(&b, dst, dstlen, &op, &lh, &dh)) return -1;
        } else return -1;
    } while (!last);
    return (long long)op;
}
