/* SPDX-License-Identifier: Apache-2.0 */
/* Lossless JPEG (ITU T.81 process 14) tile decoder and bit-exact re-encoder.
 * Port of newcodec/lj92.py. Restart markers and subsampling are refused. */
#include "lj92min.h"
#include "lj92.h"


static int build_tables(lj92_info *t) {
    for (int c = 0; c < t->nf; c++) {
        const lj92_huff *hf = &t->huff[c];
        int k = 0, cd = 0;
        for (int s = 0; s < 256; s++) { t->code[c][s] = -1; t->size[c][s] = 0; }
        for (int l = 0; l < 18; l++) { t->maxcode[c][l] = -1; t->valptr[c][l] = 0; t->mincode[c][l] = 0; }
        for (int length = 1; length <= 16; length++) {
            int n = hf->bits[length - 1];
            if (n) {
                t->valptr[c][length] = k;
                t->mincode[c][length] = cd;
                for (int i = 0; i < n; i++) {
                    if (k >= 256) return DAC_E_UNSUPPORTED;
                    int v = hf->vals[k];
                    t->vals[c][k] = v;
                    t->code[c][v] = cd;
                    t->size[c][v] = length;
                    cd++; k++;
                }
                t->maxcode[c][length] = cd - 1;
            }
            cd <<= 1;
        }
    }
    return DAC_OK;
}

int lj92_parse(const uint8_t *tile, size_t n, lj92_info *t) {
    memset(t, 0, sizeof *t);
    if (n < 4 || tile[0] != 0xFF || tile[1] != 0xD8) return DAC_E_UNSUPPORTED;
    size_t pos = 2;
    lj92_huff tables[16];
    int have[16] = {0};
    int frame = 0, scan = 0, ids[4] = {0}, sel[4] = {0};
    size_t header_end = 0;
    while (pos + 4 <= n) {
        if (tile[pos] != 0xFF) return DAC_E_UNSUPPORTED;
        int marker = tile[pos + 1];
        if (marker == 0xFF) { pos++; continue; }
        size_t length = ((size_t)tile[pos + 2] << 8) | tile[pos + 3];
        if (length < 2 || pos + 2 + length > n) return DAC_E_UNSUPPORTED;
        const uint8_t *seg = tile + pos + 4;
        size_t sl = length - 2;
        if (marker == 0xC4) {
            size_t p = 0;
            while (p + 17 <= sl) {
                int th = seg[p] & 15;
                int total = 0;
                for (int i = 0; i < 16; i++) { tables[th].bits[i] = seg[p + 1 + i]; total += seg[p + 1 + i]; }
                if (total > 256 || p + 17 + total > sl) return DAC_E_UNSUPPORTED;
                for (int i = 0; i < total; i++) tables[th].vals[i] = seg[p + 17 + i];
                have[th] = 1;
                p += 17 + total;
            }
        } else if (marker == 0xC3) {
            if (sl < 6) return DAC_E_UNSUPPORTED;
            t->precision = seg[0];
            t->height = (seg[1] << 8) | seg[2];
            t->width = (seg[3] << 8) | seg[4];
            t->nf = seg[5];
            if (t->nf < 1 || t->nf > 4 || sl < 6 + 3 * (size_t)t->nf) return DAC_E_UNSUPPORTED;
            for (int i = 0; i < t->nf; i++) {
                ids[i] = seg[6 + 3 * i];
                if (seg[7 + 3 * i] != 0x11) return DAC_E_UNSUPPORTED;
            }
            frame = 1;
        } else if (marker == 0xDD) {
            return DAC_E_UNSUPPORTED;
        } else if (marker == 0xDA) {
            int ns = seg[0];
            if (ns != t->nf || sl < 1 + 2 * (size_t)ns + 3) return DAC_E_UNSUPPORTED;
            for (int i = 0; i < ns; i++) {
                int found = -1;
                for (int j = 0; j < t->nf; j++) if (ids[j] == seg[1 + 2 * i]) found = j;
                if (found < 0) return DAC_E_UNSUPPORTED;
                sel[found] = seg[2 + 2 * i] >> 4;
            }
            t->predictor = seg[1 + 2 * ns];
            t->pt = seg[3 + 2 * ns] & 15;
            header_end = pos + 2 + length;
            scan = 1;
            break;
        } else if ((marker >= 0xC0 && marker <= 0xCF) && marker != 0xC4 && marker != 0xC8 && marker != 0xCC) {
            return DAC_E_UNSUPPORTED;
        }
        pos += 2 + length;
    }
    if (!frame || !scan || t->predictor < 1 || t->predictor > 7 || !t->width || !t->height
        || t->precision < 2 || t->precision > 16 || t->pt >= t->precision)
        return DAC_E_UNSUPPORTED;
    for (int c = 0; c < t->nf; c++) {
        if (!have[sel[c]]) return DAC_E_UNSUPPORTED;
        t->huff[c] = tables[sel[c]];
    }
    size_t end = header_end;
    for (;;) {
        while (end < n && tile[end] != 0xFF) end++;
        if (end + 1 >= n) return DAC_E_UNSUPPORTED;
        if (tile[end + 1] == 0x00) { end += 2; continue; }
        if (tile[end + 1] >= 0xD0 && tile[end + 1] <= 0xD7) return DAC_E_UNSUPPORTED;
        break;
    }
    t->header_len = header_end;
    t->ecs_off = header_end;
    t->ecs_len = end - header_end;
    return build_tables(t);
}

static inline int64_t predict(const int32_t *out, int w, int nf, int y, int x, int c, int pred, int64_t init) {
#define O(yy, xx) ((int64_t)out[((size_t)(yy) * w + (xx)) * nf + c])
    if (y == 0 && x == 0) return init;
    if (y == 0) return O(y, x - 1);
    if (x == 0) return O(y - 1, x);
    int64_t a = O(y, x - 1), b = O(y - 1, x), d = O(y - 1, x - 1);
#undef O
    switch (pred) {
    case 1: return a;
    case 2: return b;
    case 3: return d;
    case 4: return a + b - d;
    case 5: return a + asr(b - d, 1);
    case 6: return b + asr(a - d, 1);
    default: return asr(a + b, 1);
    }
}

typedef struct { const uint8_t *d; size_t n, pos; int64_t acc; int nbits; int err; } bitin;

static inline int getbit(bitin *b) {
    if (b->nbits == 0) {
        if (b->pos >= b->n) { b->err = 1; return 0; }
        int64_t v = b->d[b->pos++];
        if (v == 0xFF) {
            if (b->pos >= b->n || b->d[b->pos] != 0) { b->err = 1; return 0; }
            b->pos++;
        }
        b->acc = v;
        b->nbits = 8;
    }
    b->nbits--;
    return (int)((b->acc >> b->nbits) & 1);
}

int lj92_decode(const lj92_info *t, const uint8_t *ecs, int32_t *out, int *padlen, int *padbits, size_t *consumed) {
    int64_t init = (int64_t)1 << (t->precision - t->pt - 1);
    bitin b = {ecs, t->ecs_len, 0, 0, 0, 0};
    for (int y = 0; y < t->height; y++)
        for (int x = 0; x < t->width; x++)
            for (int c = 0; c < t->nf; c++) {
                int64_t cd = 0;
                int length = 0;
                for (;;) {
                    cd = (cd << 1) | getbit(&b);
                    length++;
                    if (b.err || length > 16) return DAC_E_CORRUPT;
                    if (t->maxcode[c][length] >= 0 && cd <= t->maxcode[c][length] && cd >= t->mincode[c][length]) break;
                }
                int s = t->vals[c][t->valptr[c][length] + cd - t->mincode[c][length]];
                int64_t diff;
                if (s == 16) diff = 32768;
                else if (s == 0) diff = 0;
                else if (s > 16) return DAC_E_CORRUPT;
                else {
                    int64_t v = 0;
                    for (int i = 0; i < s; i++) v = (v << 1) | getbit(&b);
                    if (b.err) return DAC_E_CORRUPT;
                    diff = v >= ((int64_t)1 << (s - 1)) ? v : v - ((int64_t)1 << s) + 1;
                }
                out[((size_t)y * t->width + x) * t->nf + c] =
                    (int32_t)((predict(out, t->width, t->nf, y, x, c, t->predictor, init) + diff) & 0xFFFF);
            }
    *padlen = b.nbits;
    *padbits = b.nbits ? (int)(b.acc & ((1 << b.nbits) - 1)) : 0;
    *consumed = b.pos;
    return DAC_OK;
}

typedef struct { uint8_t *d; size_t cap, pos; int64_t acc; int nbits; int err; } bitout;

static inline void putbyte(bitout *o, int v) {
    if (o->pos >= o->cap) { o->err = 1; return; }
    o->d[o->pos++] = (uint8_t)v;
    if (v == 0xFF) {
        if (o->pos >= o->cap) { o->err = 1; return; }
        o->d[o->pos++] = 0;
    }
}

int lj92_encode(const lj92_info *t, const int32_t *samples, uint8_t *out, size_t cap, size_t *len) {
    int64_t init = (int64_t)1 << (t->precision - t->pt - 1);
    bitout o = {out, cap, 0, 0, 0, 0};
    for (int y = 0; y < t->height; y++)
        for (int x = 0; x < t->width; x++)
            for (int c = 0; c < t->nf; c++) {
                int64_t diff = ((int64_t)samples[((size_t)y * t->width + x) * t->nf + c]
                                - predict(samples, t->width, t->nf, y, x, c, t->predictor, init)) & 0xFFFF;
                if (diff >= 32768) diff -= 65536;
                int s;
                if (diff == -32768) s = 16;
                else { int64_t a = iabs(diff); s = 0; while (a) { s++; a >>= 1; } }
                if (t->size[c][s] == 0) return DAC_E_UNSUPPORTED;
                int extra = s < 16 ? s : 0;
                int64_t v = diff >= 0 ? diff : diff + ((int64_t)1 << s) - 1;
                int total = t->size[c][s] + extra;
                int64_t word = ((int64_t)t->code[c][s] << extra) | (v & (((int64_t)1 << extra) - 1));
                for (int i = total - 1; i >= 0; i--) {
                    o.acc = (o.acc << 1) | ((word >> i) & 1);
                    if (++o.nbits == 8) { putbyte(&o, (int)o.acc); o.acc = 0; o.nbits = 0; }
                }
                if (o.err) return DAC_E_MEM;
            }
    if (o.nbits) {
        int pad = (1 << (8 - o.nbits)) - 1;   /* standard: complete the last byte with ones */
        putbyte(&o, (int)((o.acc << (8 - o.nbits)) | pad));
    }
    if (o.err) return DAC_E_MEM;
    *len = o.pos;
    return DAC_OK;
}
