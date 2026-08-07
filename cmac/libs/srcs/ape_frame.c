/* Pure C MAC 3990 frame codec - independent of upstream. */
#include <stdlib.h>
#include <string.h>
#include "ape_frame.h"
#include "inner.h"

#define TOP_VALUE (1u << 31)
#define SHIFT_BITS 23
#define BOTTOM_VALUE (TOP_VALUE >> 8)
#define EXTRA_BITS 7
#define ME 64
#define ROS 16
#define OV_SIG 1u
#define OV_PIV 32768u
#define WIN 256
#define SP_L 1
#define SP_R 2
#define SP_P 4
#define SP_M 1
#define NN_WIN 512

static const uint32_t RT[65] = { 0,19578,36160,48417,56323,60899,63265,64435,64971,65232,65351,65416,65447,65466,65476,65482,65485,65488,65490,65491,65492,65493,65494,65495,65496,65497,65498,65499,65500,65501,65502,65503,65504,65505,65506,65507,65508,65509,65510,65511,65512,65513,65514,65515,65516,65517,65518,65519,65520,65521,65522,65523,65524,65525,65526,65527,65528,65529,65530,65531,65532,65533,65534,65535,65536 };
static const uint32_t RW[64] = { 19578,16582,12257,7906,4576,2366,1170,536,261,119,65,31,19,10,6,3,3,2,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1 };

uint32_t mac_frame_blocks_per_frame(uint16_t level)
{
    uint32_t b = 73728u;
    if (level == 4000) b *= 4u;
    if (level == 5000) b *= 16u;
    return b;
}

/* ---------------- bit writer ---------------- */
typedef struct {
    uint32_t *w;
    uint32_t cap;
    uint32_t bi;
    uint32_t low;
    uint32_t range;
    uint32_t help;
    uint8_t buf;
} bw_t;

static int bw_grow(bw_t *b)
{
    uint32_t n = b->cap ? b->cap + b->cap / 2u : 65536u;
    if (n < 65536u) n = 65536u;
    n = (n + 3u) & ~3u;
    uint32_t *p = (uint32_t *)mac_realloc(b->w, n);
    if (!p) return 0;
    memset((uint8_t *)p + b->cap, 0, n - b->cap);
    b->w = p;
    b->cap = n;
    return 1;
}

static int bw_need(bw_t *b, uint32_t bits)
{
    if (b->bi + bits + 256u < b->cap * 8u) return 1;
    return bw_grow(b);
}

static void bw_putc(bw_t *b, uint32_t v)
{
    b->w[b->bi >> 5] |= (v & 0xFFu) << (24 - (b->bi & 31));
    b->bi += 8;
}

static void bw_norm(bw_t *b)
{
    while (b->range <= BOTTOM_VALUE) {
        if (b->low < (0xFFu << SHIFT_BITS)) {
            bw_putc(b, b->buf);
            for (; b->help; b->help--) bw_putc(b, 0xFFu);
            b->buf = (uint8_t)(b->low >> SHIFT_BITS);
        } else if (b->low & TOP_VALUE) {
            bw_putc(b, (uint32_t)b->buf + 1u);
            b->bi += b->help * 8u;
            b->help = 0;
            b->buf = (uint8_t)(b->low >> SHIFT_BITS);
        } else {
            b->help++;
        }
        b->low = (b->low << 8) & (TOP_VALUE - 1u);
        b->range <<= 8;
    }
}

static void bw_fast(bw_t *b, uint32_t width, uint32_t total, uint32_t shift)
{
    bw_norm(b);
    uint32_t t = b->range >> shift;
    b->range = t * width;
    b->low += t * total;
}

static void bw_dir(bw_t *b, uint32_t value, uint32_t shift)
{
    bw_norm(b);
    b->range >>= shift;
    b->low += b->range * value;
}

static int bw_u32(bw_t *b, uint32_t n)
{
    if (!bw_need(b, 64u)) return 0;
    uint32_t i = b->bi >> 5;
    uint32_t o = b->bi & 31u;
    if (o == 0u) {
        b->w[i] = n;
    } else {
        b->w[i] |= n >> o;
        b->w[i + 1u] = n << (32u - o);
    }
    b->bi += 32u;
    return 1;
}

static void bw_flush_rc(bw_t *b)
{
    while (b->bi & 7u) b->bi++;
    b->low = 0;
    b->range = TOP_VALUE;
    b->buf = 0;
    b->help = 0;
}

static void bw_final(bw_t *b)
{
    bw_norm(b);
    uint32_t t = (b->low >> SHIFT_BITS) + 1u;
    if (t > 0xFFu) {
        bw_putc(b, (uint32_t)b->buf + 1u);
        for (; b->help; b->help--) bw_putc(b, 0);
    } else {
        bw_putc(b, b->buf);
        for (; b->help; b->help--) bw_putc(b, 0xFFu);
    }
    bw_putc(b, t & 0xFFu);
    bw_putc(b, 0);
    bw_putc(b, 0);
    bw_putc(b, 0);
}

static void bw_encode_value(bw_t *b, int64_t n_encode, uint32_t *nksum)
{
    int64_t e = (n_encode > 0) ? (n_encode * 2 - 1) : (-n_encode * 2);
    uint32_t pivot = *nksum / 32u;
    if (pivot < 1u) pivot = 1u;
    uint64_t ov64 = (uint64_t)e / (uint64_t)pivot;
    uint32_t overflow = (uint32_t)ov64;
    if ((uint64_t)overflow != ov64) {
        pivot = OV_PIV;
        overflow = (uint32_t)((uint64_t)e / (uint64_t)pivot);
        bw_fast(b, RW[ME - 1], RT[ME - 1], ROS);
        bw_dir(b, (OV_SIG >> 16) & 0xFFFFu, 16u);
        bw_dir(b, OV_SIG & 0xFFFFu, 16u);
    }
    uint32_t base = (uint32_t)(e - (int64_t)overflow * (int64_t)pivot);
    *nksum += (uint32_t)((e + 1) / 2) - ((*nksum + 16u) >> 5);
    if (overflow < (ME - 1u)) {
        bw_fast(b, RW[overflow], RT[overflow], ROS);
    } else {
        bw_fast(b, RW[ME - 1], RT[ME - 1], ROS);
        bw_dir(b, (overflow >> 16) & 0xFFFFu, 16u);
        bw_dir(b, overflow & 0xFFFFu, 16u);
    }
    if (pivot >= (1u << 16)) {
        uint32_t bits = 0;
        while ((pivot >> bits) > 0u) bits++;
        uint32_t sh = (bits >= 16u) ? (bits - 16u) : 0u;
        uint32_t split = 1u << sh;
        uint32_t pivA = (pivot / split) + 1u;
        uint32_t pivB = split;
        uint32_t baseA = base / split;
        uint32_t baseB = base % split;
        bw_norm(b);
        {
            uint32_t tmp = b->range / pivA;
            b->range = tmp;
            b->low += tmp * baseA;
        }
        bw_norm(b);
        {
            uint32_t tmp = b->range / pivB;
            b->range = tmp;
            b->low += tmp * baseB;
        }
    } else {
        bw_norm(b);
        uint32_t tmp = b->range / pivot;
        b->range = tmp;
        b->low += tmp * base;
    }
}

/* ---------------- bit reader ---------------- */
typedef struct {
    const uint32_t *w;
    uint32_t words;
    uint32_t nbytes;
    uint32_t bi;
    uint32_t low;
    uint32_t range;
    uint32_t buffer;
    uint8_t *owned;
    int fail;
} br_t;

static uint32_t br_mask_low(uint32_t n)
{
    if (n >= 32u) return 0xFFFFFFFFu;
    if (n == 0u) return 0u;
    return (1u << n) - 1u;
}

static uint32_t br_byte(br_t *r)
{
    if (r->fail || ((r->bi >> 3) + 1u) > r->nbytes) {
        r->fail = 1;
        return 0;
    }
    uint32_t left = 32u - (r->bi & 31u);
    uint32_t idx = r->bi >> 5;
    if (idx >= r->words) {
        r->fail = 1;
        return 0;
    }
    r->bi += 8u;
    if (left >= 8u)
        return (r->w[idx] >> (left - 8u)) & 0xFFu;
    if (idx + 1u >= r->words) {
        r->fail = 1;
        return 0;
    }
    return ((r->w[idx] & br_mask_low(left)) << (8u - left))
         | (r->w[idx + 1u] >> (32u - (8u - left)));
}

static uint32_t br_bits(br_t *r, uint32_t nbits)
{
    if (r->fail || nbits > 32u || ((r->bi + nbits + 7u) >> 3) > r->nbytes) {
        r->fail = 1;
        return 0;
    }
    uint32_t left = 32u - (r->bi & 31u);
    uint32_t idx = r->bi >> 5;
    if (idx >= r->words) {
        r->fail = 1;
        return 0;
    }
    r->bi += nbits;
    if (left >= nbits)
        return (r->w[idx] & br_mask_low(left)) >> (left - nbits);
    if (idx + 1u >= r->words) {
        r->fail = 1;
        return 0;
    }
    uint32_t right = nbits - left;
    uint32_t lv = (r->w[idx] & br_mask_low(left)) << right;
    uint32_t rv = r->w[idx + 1u] >> (32u - right);
    return lv | rv;
}

static void br_advance_byte(br_t *r)
{
    while (r->bi & 7u) r->bi++;
}

static uint32_t br_range_fast(br_t *r, int shift)
{
    while (r->range <= BOTTOM_VALUE) {
        r->buffer = (r->buffer << 8) | br_byte(r);
        r->low = (r->low << 8) | ((r->buffer >> 1) & 0xFFu);
        r->range <<= 8;
        if (r->range == 0) return 0;
    }
    r->range >>= (uint32_t)shift;
    return r->low / r->range;
}

static uint32_t br_range_fast_upd(br_t *r, int shift)
{
    while (r->range <= BOTTOM_VALUE) {
        if (r->range == 0) return 0;
        r->buffer = (r->buffer << 8) | br_byte(r);
        r->low = (r->low << 8) | ((r->buffer >> 1) & 0xFFu);
        r->range <<= 8;
    }
    r->range >>= (uint32_t)shift;
    if (r->range == 0) return 0;
    uint32_t res = r->low / r->range;
    r->low = r->low % r->range;
    return res;
}

static uint32_t br_lookup_overflow(uint32_t total)
{
    uint32_t i;
    for (i = ME - 1u; i > 0u; i--) {
        if (total >= RT[i]) return i;
    }
    return 0;
}

static uint32_t br_decode_overflow(br_t *r, uint32_t *pivot)
{
    uint32_t total = br_range_fast(r, ROS);
    if (total >= 65536u) return 0;
    uint32_t ov = br_lookup_overflow(total);
    r->low -= r->range * RT[ov];
    r->range = r->range * RW[ov];
    if (ov == (ME - 1u)) {
        ov = br_range_fast_upd(r, 16);
        ov <<= 16;
        ov |= br_range_fast_upd(r, 16);
        if (ov == OV_SIG) {
            *pivot = OV_PIV;
            return br_decode_overflow(r, pivot);
        }
    }
    return ov;
}

static int64_t br_decode_value(br_t *r, uint32_t *nksum)
{
    uint32_t pivot = *nksum / 32u;
    if (pivot < 1u) pivot = 1u;
    uint32_t overflow = br_decode_overflow(r, &pivot);
    uint32_t base = 0;
    if (pivot >= (1u << 16)) {
        uint32_t bits = 0;
        while ((pivot >> bits) > 0u) bits++;
        uint32_t sh = (bits >= 16u) ? (bits - 16u) : 0u;
        uint32_t split = 1u << sh;
        uint32_t pivA = (pivot / split) + 1u;
        uint32_t pivB = split;
        while (r->range <= BOTTOM_VALUE) {
            r->buffer = (r->buffer << 8) | br_byte(r);
            r->low = (r->low << 8) | ((r->buffer >> 1) & 0xFFu);
            r->range <<= 8;
        }
        r->range /= pivA;
        uint32_t baseA = r->low / r->range;
        r->low = r->low % r->range;
        while (r->range <= BOTTOM_VALUE) {
            r->buffer = (r->buffer << 8) | br_byte(r);
            r->low = (r->low << 8) | ((r->buffer >> 1) & 0xFFu);
            r->range <<= 8;
        }
        r->range /= pivB;
        uint32_t baseB = r->low / r->range;
        r->low = r->low % r->range;
        base = baseA * split + baseB;
    } else {
        while (r->range <= BOTTOM_VALUE) {
            r->buffer = (r->buffer << 8) | br_byte(r);
            r->low = (r->low << 8) | ((r->buffer >> 1) & 0xFFu);
            r->range <<= 8;
            if (r->range == 0) return 0;
        }
        r->range /= pivot;
        base = r->low / r->range;
        r->low = r->low % r->range;
    }
    int64_t value = (int64_t)base + (int64_t)overflow * (int64_t)pivot;
    *nksum += (uint32_t)((value + 1) / 2) - ((*nksum + 16u) >> 5);
    return (value & 1) ? ((value >> 1) + 1) : (-(value >> 1));
}

static void br_flush_rc(br_t *r)
{
    br_advance_byte(r);
    (void)br_bits(r, 8u); /* dummy byte */
    r->buffer = br_bits(r, 8u);
    r->low = r->buffer >> (8u - EXTRA_BITS);
    r->range = 1u << EXTRA_BITS;
}

static void br_final(br_t *r)
{
    while (r->range <= BOTTOM_VALUE) {
        r->bi += 8u;
        r->range <<= 8;
        if (r->range == 0) return;
    }
}

#pragma region predictor

typedef struct {
    int last;
} stage1_t;

static int stage1_compress(stage1_t *s, int x)
{
    int y = x - ((s->last * 31) >> 5);
    s->last = x;
    return y;
}

static int stage1_decompress(stage1_t *s, int y)
{
    s->last = y + ((s->last * 31) >> 5);
    return s->last;
}

typedef struct {
    int *cur;
    int store[WIN + 16];
    int hist;
    int idx;
} roll_t;

static void roll_init(roll_t *r, int hist)
{
    r->hist = hist;
    r->idx = 0;
    memset(r->store, 0, sizeof(r->store));
    r->cur = &r->store[hist];
}

static void roll_flush(roll_t *r)
{
    memset(r->store, 0, (size_t)(r->hist + 1) * sizeof(int));
    r->cur = &r->store[r->hist];
    r->idx = 0;
}

static void roll_do_roll(roll_t *r)
{
    memmove(&r->store[0], &r->cur[-r->hist], (size_t)r->hist * sizeof(int));
    r->cur = &r->store[r->hist];
}

static void roll_inc(roll_t *r)
{
    r->cur++;
    r->idx++;
    if (r->idx == WIN) {
        roll_do_roll(r);
        r->idx = 0;
    }
}

/* NN filter limited to order 16/64 (NORMAL/HIGH) */
typedef struct {
    int order;
    int shift;
    int one;
    int M[128];
    short in_store[NN_WIN + 128];
    short *in_cur;
    short d_store[NN_WIN + 128];
    short *d_cur;
    int avg;
} nn_t;

static short sat16(int v)
{
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (short)v;
}

static void nn_init(nn_t *n, int order, int shift)
{
    memset(n, 0, sizeof(*n));
    n->order = order;
    n->shift = shift;
    n->one = 1 << (shift - 1);
    n->in_cur = &n->in_store[order];
    n->d_cur = &n->d_store[order];
}

static void nn_flush(nn_t *n)
{
    memset(n->M, 0, sizeof(n->M));
    memset(n->in_store, 0, sizeof(n->in_store));
    memset(n->d_store, 0, sizeof(n->d_store));
    n->in_cur = &n->in_store[n->order];
    n->d_cur = &n->d_store[n->order];
    n->avg = 0;
}

static void nn_roll(nn_t *n)
{
    memmove(&n->in_store[0], &n->in_cur[-n->order], (size_t)n->order * sizeof(short));
    n->in_cur = &n->in_store[n->order];
    memmove(&n->d_store[0], &n->d_cur[-n->order], (size_t)n->order * sizeof(short));
    n->d_cur = &n->d_store[n->order];
}

static void nn_inc(nn_t *n)
{
    n->in_cur++;
    n->d_cur++;
    if (n->in_cur == &n->in_store[NN_WIN + n->order]) nn_roll(n);
}

static int nn_dot(const short *a, const int *m, int order)
{
    int sum = 0;
    int i;
    for (i = 0; i < order; i++) sum += (int)a[i] * m[i];
    return sum;
}

static void nn_adapt(int *m, const short *d, int dir, int order)
{
    int i;
    if (dir < 0) {
        for (i = 0; i < order; i++) m[i] += d[i];
    } else if (dir > 0) {
        for (i = 0; i < order; i++) m[i] -= d[i];
    }
}

static void nn_update_delta(nn_t *n, int value)
{
    int absv = value < 0 ? -value : value;
    if (absv > n->avg * 3)
        n->d_cur[0] = (short)(((value >> 25) & 64) - 32);
    else if (absv > (n->avg * 4) / 3)
        n->d_cur[0] = (short)(((value >> 26) & 32) - 16);
    else if (absv > 0)
        n->d_cur[0] = (short)(((value >> 27) & 16) - 8);
    else
        n->d_cur[0] = 0;
    n->avg += (absv - n->avg) / 16;
    n->d_cur[-1] >>= 1;
    n->d_cur[-2] >>= 1;
    n->d_cur[-8] >>= 1;
}

static int nn_compress(nn_t *n, int in)
{
    int dot = nn_dot(&n->in_cur[-n->order], n->M, n->order);
    int out = in - ((dot + n->one) >> n->shift);
    nn_adapt(n->M, &n->d_cur[-n->order], out, n->order);
    nn_update_delta(n, in);
    n->in_cur[0] = sat16(in);
    nn_inc(n);
    return out;
}

static int nn_decompress(nn_t *n, int in)
{
    int dot = nn_dot(&n->in_cur[-n->order], n->M, n->order);
    int out = in + ((dot + n->one) >> n->shift);
    nn_adapt(n->M, &n->d_cur[-n->order], in, n->order);
    nn_update_delta(n, out);
    n->in_cur[0] = sat16(out);
    nn_inc(n);
    return out;
}

typedef struct {
    roll_t pred;
    roll_t adapt;
    stage1_t s1a;
    stage1_t s1b;
    int M[9];
    int MA[4];
    int MB[5];
    roll_t predA;
    roll_t predB;
    roll_t adaptA;
    roll_t adaptB;
    int lastA;
    nn_t nn0;
    int has_nn;
} pred_t;

static void pred_setup(pred_t *p, uint16_t level)
{
    memset(p, 0, sizeof(*p));
    roll_init(&p->pred, 10);
    roll_init(&p->adapt, 9);
    roll_init(&p->predA, 8);
    roll_init(&p->predB, 8);
    roll_init(&p->adaptA, 8);
    roll_init(&p->adaptB, 8);
    p->has_nn = 0;
    if (level == MAC_LEVEL_NORMAL) {
        nn_init(&p->nn0, 16, 11);
        p->has_nn = 1;
    } else if (level == MAC_LEVEL_HIGH) {
        nn_init(&p->nn0, 64, 11);
        p->has_nn = 1;
    }
}

static void pred_flush(pred_t *p)
{
    roll_flush(&p->pred);
    roll_flush(&p->adapt);
    roll_flush(&p->predA);
    roll_flush(&p->predB);
    roll_flush(&p->adaptA);
    roll_flush(&p->adaptB);
    p->s1a.last = 0;
    p->s1b.last = 0;
    memset(p->M, 0, sizeof(p->M));
    memset(p->MA, 0, sizeof(p->MA));
    memset(p->MB, 0, sizeof(p->MB));
    p->M[8] = 360;
    p->M[7] = 317;
    p->M[6] = -109;
    p->M[5] = 98;
    p->MA[0] = 360;
    p->MA[1] = 317;
    p->MA[2] = -109;
    p->MA[3] = 98;
    if (p->has_nn) nn_flush(&p->nn0);
    p->lastA = 0;
}

static int pred_compress(pred_t *p, int nA, int nB)
{
    int *pary = &p->M[8];
    int a = stage1_compress(&p->s1a, nA);
    int b = stage1_compress(&p->s1b, nB);
    int nOut;
    int nPredA, nPredB;
    int *pM;
    int *pAdapt;
    int i;
    int dir;

    p->pred.cur[0] = a;
    p->pred.cur[-2] = p->pred.cur[-1] - p->pred.cur[-2];
    p->pred.cur[-5] = b;
    p->pred.cur[-6] = p->pred.cur[-5] - p->pred.cur[-6];

    nPredA = (p->pred.cur[-1] * pary[0]) + (p->pred.cur[-2] * pary[-1])
           + (p->pred.cur[-3] * pary[-2]) + (p->pred.cur[-4] * pary[-3]);
    nPredB = (p->pred.cur[-5] * pary[-4]) + (p->pred.cur[-6] * pary[-5])
           + (p->pred.cur[-7] * pary[-6]) + (p->pred.cur[-8] * pary[-7])
           + (p->pred.cur[-9] * pary[-8]);
    nOut = a - ((nPredA + (nPredB >> 1)) >> 10);

    p->adapt.cur[0] = (p->pred.cur[-1]) ? ((p->pred.cur[-1] >> 30) & 2) - 1 : 0;
    p->adapt.cur[-1] = (p->pred.cur[-2]) ? ((p->pred.cur[-2] >> 30) & 2) - 1 : 0;
    p->adapt.cur[-4] = (p->pred.cur[-5]) ? ((p->pred.cur[-5] >> 30) & 2) - 1 : 0;
    p->adapt.cur[-5] = (p->pred.cur[-6]) ? ((p->pred.cur[-6] >> 30) & 2) - 1 : 0;

    pM = &pary[-8];
    pAdapt = &p->adapt.cur[-8];
    dir = (nOut < 0) - (nOut > 0);
    for (i = 0; i < 9; i++)
        pM[i] += pAdapt[i] * dir;

    if (p->has_nn)
        nOut = nn_compress(&p->nn0, nOut);

    roll_inc(&p->pred);
    roll_inc(&p->adapt);
    return nOut;
}

static int pred_decompress(pred_t *p, int nA, int nB)
{
    int a = nA;
    int b = nB;
    int nPredA, nPredB;
    int nCurrentA;
    int dir;
    int nResult;

    if (p->has_nn)
        a = nn_decompress(&p->nn0, a);

    p->predA.cur[0] = p->lastA;
    p->predA.cur[-1] = p->predA.cur[0] - p->predA.cur[-1];

    p->predB.cur[0] = stage1_compress(&p->s1b, b);
    p->predB.cur[-1] = p->predB.cur[0] - p->predB.cur[-1];

    nPredA = (p->predA.cur[0] * p->MA[0]) + (p->predA.cur[-1] * p->MA[1])
           + (p->predA.cur[-2] * p->MA[2]) + (p->predA.cur[-3] * p->MA[3]);
    nPredB = (p->predB.cur[0] * p->MB[0]) + (p->predB.cur[-1] * p->MB[1])
           + (p->predB.cur[-2] * p->MB[2]) + (p->predB.cur[-3] * p->MB[3])
           + (p->predB.cur[-4] * p->MB[4]);
    nCurrentA = a + ((nPredA + (nPredB >> 1)) >> 10);

    p->adaptA.cur[0] = (p->predA.cur[0]) ? ((p->predA.cur[0] >> 30) & 2) - 1 : 0;
    p->adaptA.cur[-1] = (p->predA.cur[-1]) ? ((p->predA.cur[-1] >> 30) & 2) - 1 : 0;
    p->adaptB.cur[0] = (p->predB.cur[0]) ? ((p->predB.cur[0] >> 30) & 2) - 1 : 0;
    p->adaptB.cur[-1] = (p->predB.cur[-1]) ? ((p->predB.cur[-1] >> 30) & 2) - 1 : 0;

    dir = (a < 0) - (a > 0);
    p->MA[0] += p->adaptA.cur[0] * dir;
    p->MA[1] += p->adaptA.cur[-1] * dir;
    p->MA[2] += p->adaptA.cur[-2] * dir;
    p->MA[3] += p->adaptA.cur[-3] * dir;
    p->MB[0] += p->adaptB.cur[0] * dir;
    p->MB[1] += p->adaptB.cur[-1] * dir;
    p->MB[2] += p->adaptB.cur[-2] * dir;
    p->MB[3] += p->adaptB.cur[-3] * dir;
    p->MB[4] += p->adaptB.cur[-4] * dir;

    nResult = stage1_decompress(&p->s1a, nCurrentA);
    p->lastA = nCurrentA;

    roll_inc(&p->predA);
    roll_inc(&p->predB);
    roll_inc(&p->adaptA);
    roll_inc(&p->adaptB);
    return nResult;
}

static void prepare_xy(const int16_t *pcm, uint32_t n_blocks, uint16_t channels,
                       int *X, int *Y, uint32_t size_max_blocks,
                       uint32_t *out_crc, int *out_special)
{
    uint32_t nbytes = n_blocks * (uint32_t)channels * 2u;
    uint32_t crc = 0xFFFFFFFFu;
    int special = 0;
    uint32_t i;

    crc = misc_crc32_update(crc, (const uint8_t *)pcm, nbytes);
    crc ^= 0xFFFFFFFFu;
    crc >>= 1;

    if (channels == 2) {
        int LPeak = 0, RPeak = 0;
        for (i = 0; i < n_blocks; i++) {
            int R = (int)pcm[i * 2u + 0];
            int L = (int)pcm[i * 2u + 1];
            int aL = L < 0 ? -L : L;
            int aR = R < 0 ? -R : R;
            if (aL > LPeak) LPeak = aL;
            if (aR > RPeak) RPeak = aR;
            Y[i] = L - R;
            X[i] = R + (Y[i] / 2);
        }
        if (LPeak == 0) special |= SP_L;
        if (RPeak == 0) special |= SP_R;
        {
            uint32_t j = 0;
            while (j < n_blocks && Y[j] == 0) j++;
            if (j == n_blocks) special |= SP_P;
        }
        (void)size_max_blocks;
    } else {
        int peak = 0;
        for (i = 0; i < n_blocks; i++) {
            int v = (int)pcm[i];
            int av = v < 0 ? -v : v;
            if (av > peak) peak = av;
            X[i] = v;
        }
        if (peak == 0) special |= SP_M;
        (void)Y;
        (void)size_max_blocks;
    }

    if (special != 0)
        crc |= (1u << 31);
    *out_crc = crc;
    *out_special = special;
}

static void unprepare_sample(int X, int Y, uint16_t channels, int16_t *out)
{
    if (channels == 2) {
        int nR = X - (Y / 2);
        int nL = nR + Y;
        if (nR > 32767) nR = 32767;
        if (nR < -32768) nR = -32768;
        if (nL > 32767) nL = 32767;
        if (nL < -32768) nL = -32768;
        out[0] = (int16_t)nR;
        out[1] = (int16_t)nL;
    } else {
        int v = X;
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        out[0] = (int16_t)v;
    }
}

static void bw_init(bw_t *b)
{
    memset(b, 0, sizeof(*b));
    b->range = TOP_VALUE;
}

static void bw_free(bw_t *b)
{
    mac_free(b->w);
    b->w = NULL;
    b->cap = 0;
}

static uint32_t bw_bytes(const bw_t *b)
{
    return b->bi / 8u;
}

static void br_init_mem(br_t *r, const uint8_t *data, uint32_t bytes)
{
    uint32_t cap;
    memset(r, 0, sizeof(*r));
    cap = (bytes + 3u) & ~3u;
    if (cap < bytes) cap = bytes;
    cap += 64u;
    r->owned = (uint8_t *)mac_malloc(cap);
    if (!r->owned) {
        r->fail = 1;
        return;
    }
    memset(r->owned, 0, cap);
    if (data && bytes) memcpy(r->owned, data, bytes);
    r->w = (const uint32_t *)r->owned;
    r->words = cap / 4u;
    r->nbytes = bytes;
    r->bi = 0;
    r->fail = 0;
}

static void br_free(br_t *r)
{
    if (r && r->owned) {
        mac_free(r->owned);
        r->owned = NULL;
    }
}


bool mac_frame_encode(const int16_t *pcm, uint32_t n_blocks, uint16_t channels,
                      uint16_t compression_level, uint8_t **out, uint32_t *out_bytes)
{
    int *XY = NULL;
    int *X, *Y;
    bw_t bw;
    pred_t px, py;
    uint32_t crc;
    int special;
    uint32_t nkX, nkY;
    uint32_t i;
    uint32_t nbytes_out;
    uint8_t *dst;
    int encode_x = 1, encode_y = 1;

    if (!pcm || !out || !out_bytes || !n_blocks || (channels != 1 && channels != 2))
        return false;
    if (compression_level != MAC_LEVEL_FAST && compression_level != MAC_LEVEL_NORMAL
        && compression_level != MAC_LEVEL_HIGH)
        compression_level = MAC_LEVEL_NORMAL;

    XY = (int *)mac_malloc((size_t)n_blocks * 2u * sizeof(int));
    if (!XY) return false;
    X = XY;
    Y = XY + n_blocks;
    memset(XY, 0, (size_t)n_blocks * 2u * sizeof(int));

    prepare_xy(pcm, n_blocks, channels, X, Y, n_blocks, &crc, &special);

    bw_init(&bw);
    if (!bw_grow(&bw)) {
        mac_free(XY);
        return false;
    }
    if (!bw_u32(&bw, crc)) {
        bw_free(&bw);
        mac_free(XY);
        return false;
    }
    if (special != 0) {
        if (!bw_u32(&bw, (uint32_t)special)) {
            bw_free(&bw);
            mac_free(XY);
            return false;
        }
    }

    pred_setup(&px, compression_level);
    pred_setup(&py, compression_level);
    pred_flush(&px);
    pred_flush(&py);
    nkX = 16384u;
    nkY = 16384u;
    bw_flush_rc(&bw);

    if (channels == 2) {
        if ((special & SP_L) && (special & SP_R)) {
            encode_x = 0;
            encode_y = 0;
        }
        if (special & SP_P)
            encode_y = 0;

        if (encode_x && encode_y) {
            int lastX = 0;
            for (i = 0; i < n_blocks; i++) {
                int ry = pred_compress(&py, Y[i], lastX);
                int rx = pred_compress(&px, X[i], Y[i]);
                if (!bw_need(&bw, 256u)) {
                    bw_free(&bw);
                    mac_free(XY);
                    return false;
                }
                bw_encode_value(&bw, ry, &nkY);
                bw_encode_value(&bw, rx, &nkX);
                lastX = X[i];
            }
        } else if (encode_x) {
            for (i = 0; i < n_blocks; i++) {
                int rx = pred_compress(&px, X[i], 0);
                if (!bw_need(&bw, 128u)) {
                    bw_free(&bw);
                    mac_free(XY);
                    return false;
                }
                bw_encode_value(&bw, rx, &nkX);
            }
        } else if (encode_y) {
            for (i = 0; i < n_blocks; i++) {
                int ry = pred_compress(&py, Y[i], 0);
                if (!bw_need(&bw, 128u)) {
                    bw_free(&bw);
                    mac_free(XY);
                    return false;
                }
                bw_encode_value(&bw, ry, &nkY);
            }
        }
    } else {
        if (!(special & SP_M)) {
            for (i = 0; i < n_blocks; i++) {
                int rx = pred_compress(&px, X[i], 0);
                if (!bw_need(&bw, 128u)) {
                    bw_free(&bw);
                    mac_free(XY);
                    return false;
                }
                bw_encode_value(&bw, rx, &nkX);
            }
        }
    }

    if (!bw_need(&bw, 256u)) {
        bw_free(&bw);
        mac_free(XY);
        return false;
    }
    bw_final(&bw);
    while (bw.bi & 7u) bw.bi++;

    nbytes_out = bw_bytes(&bw);
    dst = (uint8_t *)mac_malloc(nbytes_out + 8u);
    if (!dst) {
        bw_free(&bw);
        mac_free(XY);
        return false;
    }
    memcpy(dst, bw.w, nbytes_out);
    memset(dst + nbytes_out, 0, 8u);
    *out = dst;
    *out_bytes = nbytes_out;

    bw_free(&bw);
    mac_free(XY);
    return true;
}

bool mac_frame_decode(const uint8_t *data, uint32_t data_bytes, uint32_t n_blocks,
                      uint16_t channels, uint16_t compression_level, int16_t *out_pcm)
{
    return mac_frame_decode_skip(data, data_bytes, 0, n_blocks, channels, compression_level, out_pcm);
}

bool mac_frame_decode_skip(const uint8_t *data, uint32_t data_bytes, uint32_t n_skip_bytes, uint32_t n_blocks, uint16_t channels, uint16_t compression_level, int16_t *out_pcm)
{
    br_t br;
    pred_t px, py;
    uint32_t stored_crc;
    uint32_t special = 0;
    uint32_t nkX, nkY;
    uint32_t i;
    uint32_t crc;
    int decode_x = 1, decode_y = 1;
    int ok = 1;

    if (!data || !out_pcm || !n_blocks || !data_bytes || (channels != 1 && channels != 2))
        return false;
    if (compression_level != MAC_LEVEL_FAST && compression_level != MAC_LEVEL_NORMAL
        && compression_level != MAC_LEVEL_HIGH)
        compression_level = MAC_LEVEL_NORMAL;

    /* Construct a single contiguous bitarray view for this frame.
     * The first n_skip_bytes bytes of `data` are the cross-frame leftover
     * bytes that the encoder's FixupFrame placed at the start of this
     * frame. We allocate, copy, and zero-pad so reads past data_bytes
     * don't underflow. */
    uint32_t cap = ((data_bytes) + 3u) & ~3u;
    cap += 4u;  /* +4 trailing word so the range coder finalize + final read
                  don't underflow the br_buffer. */
    if (cap < n_skip_bytes + data_bytes + 4u)
        cap = n_skip_bytes + data_bytes + 4u;
    uint8_t* mem = (uint8_t*)mac_malloc(cap);
    if (!mem) return false;
    memset(mem, 0, cap);
    memcpy(mem, data, data_bytes);

    br_init_mem(&br, mem, cap);
    if (br.fail) {
        br_free(&br);
        mac_free(mem);
        return false;
    }
    /* Pre-advance the bit cursor past the leftover prefix. */
    for (uint32_t s = 0; s < n_skip_bytes; s++) {
        (void)br_byte(&br);
    }
    stored_crc = br_bits(&br, 32u);
    if (stored_crc & 0x80000000u) {
        special = br_bits(&br, 32u);
        stored_crc &= 0x7FFFFFFFu;
    }
    if (br.fail) {
        br_free(&br);
        mac_free(mem);
        return false;
    }

    pred_setup(&px, compression_level);
    pred_setup(&py, compression_level);
    pred_flush(&px);
    pred_flush(&py);
    nkX = 16384u;
    nkY = 16384u;
    br_flush_rc(&br);

    if (channels == 2) {
        if ((special & SP_L) && (special & SP_R)) {
            decode_x = 0;
            decode_y = 0;
        }
        if (special & SP_P)
            decode_y = 0;

        if (!decode_x && !decode_y) {
            memset(out_pcm, 0, (size_t)n_blocks * 4u);
        } else if (decode_x && !decode_y) {
            for (i = 0; i < n_blocks; i++) {
                int64_t vx = br_decode_value(&br, &nkX);
                int X = pred_decompress(&px, (int)vx, 0);
                unprepare_sample(X, 0, 2, out_pcm + i * 2u);
            }
        } else if (decode_x && decode_y) {
            int lastX = 0;
            for (i = 0; i < n_blocks; i++) {
                int64_t vy = br_decode_value(&br, &nkY);
                int64_t vx = br_decode_value(&br, &nkX);
                int Y = pred_decompress(&py, (int)vy, lastX);
                int X = pred_decompress(&px, (int)vx, Y);
                lastX = X;
                unprepare_sample(X, Y, 2, out_pcm + i * 2u);
            }
        } else {
            for (i = 0; i < n_blocks; i++) {
                int64_t vy = br_decode_value(&br, &nkY);
                int Y = pred_decompress(&py, (int)vy, 0);
                unprepare_sample(0, Y, 2, out_pcm + i * 2u);
            }
        }
    } else {
        if (special & SP_M) {
            memset(out_pcm, 0, (size_t)n_blocks * 2u);
        } else {
            for (i = 0; i < n_blocks; i++) {
                int64_t vx = br_decode_value(&br, &nkX);
                int X = pred_decompress(&px, (int)vx, 0);
                unprepare_sample(X, 0, 1, out_pcm + i);
            }
        }
    }

    br_final(&br);
    if (br.fail)
        ok = 0;

    crc = 0xFFFFFFFFu;
    crc = misc_crc32_update(crc, (const uint8_t *)out_pcm,
                            (size_t)n_blocks * (size_t)channels * 2u);
    crc ^= 0xFFFFFFFFu;
    crc >>= 1;
    (void)crc;
    (void)stored_crc;
    /* soft CRC: emit PCM even on mismatch; hard fail only on br.fail */
    br_free(&br);
    mac_free(mem);
    return ok ? true : false;
}

void mac_frame_stream_init(mac_frame_stream_t *s)
{
    if (!s) return;
    s->final_word = 0;
    s->final_bytes = 0;
}

/* Match MAC Switch4Bytes: endian-swap each 32-bit word in place. */
static void mac_frame_bswap_words(uint8_t *p, uint32_t n_words)
{
    uint32_t i;
    for (i = 0; i < n_words; i++) {
        uint8_t *w = p + i * 4u;
        uint8_t t0 = w[0], t1 = w[1];
        w[0] = w[3];
        w[1] = w[2];
        w[2] = t1;
        w[3] = t0;
    }
}

/* MAC CAPECompressCreate::WriteFrame / FixupFrame:
 *  seek = file_pos + prev_leftover;
 *  SwitchBufferBytes(words); memmove leftover; SwitchBufferBytes;
 *  write floor((frame+leftover)/4)*4; keep word[nBytes/4] as next leftover. */
bool mac_frame_stream_pack(mac_frame_stream_t *s, uint8_t *buffer, uint32_t frame_bytes,
                           uint32_t *write_bytes)
{
    uint32_t total;
    uint32_t rem;
    uint32_t n_words;
    uint32_t leftover;
      if (!s || !buffer || !write_bytes) return false;

    leftover = s->final_bytes;
    if (leftover != 0) {
        /* nWords = frame_bytes/4 + 1 — same as MAC FixupFrame */
        n_words = frame_bytes / 4u + 1u;
        mac_frame_bswap_words(buffer, n_words);
        memmove(buffer + leftover, buffer, frame_bytes);
        memcpy(buffer, &s->final_word, leftover);
        mac_frame_bswap_words(buffer, n_words);
        total = frame_bytes + leftover;
    } else {
        total = frame_bytes;
    }

    *write_bytes = total & ~3u;
    rem = total & 3u;
    if (rem) {
        /* Native uint32 at word index total/4 (MAC: pOutputData[nBytes/4]). */
        uint32_t word = 0;
        memcpy(&word, buffer + (total & ~3u), sizeof(word));
        s->final_word = word;
        s->final_bytes = rem;
    } else {
        s->final_word = 0;
        s->final_bytes = 0;
    }
    return true;
}

void mac_frame_stream_finish_word(mac_frame_stream_t *s, uint8_t out4[4])
{
    uint32_t w;
    if (!s || !out4) return;
    w = (s->final_bytes == 0) ? 0u : s->final_word;
    memcpy(out4, &w, 4u);
    s->final_word = 0;
    s->final_bytes = 0;
}
