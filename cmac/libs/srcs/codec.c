#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "inner.h"
#include "adpcm-lib.h"
#include "ape_format.h"
#include "cter.h"

#pragma region wave
#pragma region wave_private
#define mac_return_error_if_fail(expr, err, code) do { if (MAC_UNLIKELY(!(expr))) { mac_error_init((err), MAC_ERROR_DOMAIN_CODEC, code, __func__); return false; } } while (0)
#define mac_return_error_if_true(expr, err, code) do { if (MAC_UNLIKELY(expr))    { mac_error_init((err), MAC_ERROR_DOMAIN_CODEC, code, __func__); return false; } } while (0)
#define mac_set_error_and_return(err, code, val)  do { mac_error_init((err), MAC_ERROR_DOMAIN_CODEC, code, __func__); return (val); } while (0)
#define mac_set_error(err, code)                  do { mac_error_init((err), MAC_ERROR_DOMAIN_CODEC, code, __func__); } while (0)

static void wave_u16_le(uint8_t* p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static uint16_t wave_u16_rd_le(const uint8_t* p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void wave_u32_le(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static uint32_t wave_u32_rd_le(const uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

#define WAVE_FORMAT_IMA_ADPCM 0x0011u
#define ADPCM_BLOCK_FRAMES 505u
#pragma endregion // wave_private

bool mac_misc_wave_pcm_header_wrap(uint8_t** pcm, const mac_wavefmt_t* info, uint32_t* bytes, mac_error_t** err) {
    mac_return_error_if_fail(pcm && info && bytes, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(*bytes < 12 || *bytes + 36u < *bytes, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(MAC_WAVE_TYPE_PCM != info->format && MAC_WAVE_TYPE_IEEE_FLOAT != info->format, err, MAC_ERROR_INVALID_INPUT_FILE);
    mac_return_error_if_true(!info->channels || 32 < info->channels, err, MAC_ERROR_INVALID_INPUT_FILE);
    mac_return_error_if_true(8 != info->bits_per_sample && 16 != info->bits_per_sample && 24 != info->bits_per_sample && 32 != info->bits_per_sample, err, MAC_ERROR_INVALID_INPUT_FILE);

    uint32_t align = info->channels * info->bits_per_sample / 8u;
    mac_return_error_if_true(align != info->block_align, err, MAC_ERROR_BAD_PARAMETER);
    uint32_t rate = info->samples_per_sec * align;
    mac_return_error_if_true(rate != info->avg_bytes_per_sec, err, MAC_ERROR_BAD_PARAMETER);

    uint32_t size = *bytes + 44;
    uint8_t* p = mac_realloc(*pcm, size);
    *pcm = p;
    memmove(p + 44, p, *bytes);
    memcpy(p, "RIFF", 4); p += 4;
    wave_u32_le(p, size - 8u); p += 4;
    memcpy(p, "WAVE", 4); p += 4;
    memcpy(p, "fmt ", 4); p += 4;
    wave_u32_le(p, 16); p += 4;
    wave_u16_le(p, info->format); p += 2;
    wave_u16_le(p, info->channels); p += 2;
    wave_u32_le(p, info->samples_per_sec); p += 4;
    wave_u32_le(p, info->avg_bytes_per_sec); p += 4;
    wave_u16_le(p, info->block_align); p += 2;
    wave_u16_le(p, info->bits_per_sample); p += 2;
    memcpy(p, "data", 4); p += 4;
    wave_u32_le(p, *bytes);
    *bytes = size;
    return true;
}

bool mac_misc_wave_adpcm_header_wrap(uint8_t** adpcm, const mac_wavefmt_t* info, uint16_t storage_block_align, uint16_t samples_per_block, uint64_t total_pcm_frames, uint32_t* bytes, mac_error_t** err) {
    mac_return_error_if_fail(adpcm && info && bytes, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(*bytes + 60u < *bytes, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(MAC_WAVE_TYPE_PCM != info->format, err, MAC_ERROR_INVALID_INPUT_FILE);
    mac_return_error_if_true(!info->channels || 32 < info->channels, err, MAC_ERROR_INVALID_INPUT_FILE);
    mac_return_error_if_true(MAC_WAVE_16BIT_PER_SAMPLE != info->bits_per_sample, err, MAC_ERROR_INVALID_INPUT_FILE);

    uint32_t align = info->channels * info->bits_per_sample / 8u;
    mac_return_error_if_true(align != info->block_align, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(!samples_per_block || !storage_block_align, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(total_pcm_frames > ~0u, err, MAC_ERROR_BAD_PARAMETER);

    uint32_t byte_rate = (uint32_t)(((uint64_t)storage_block_align * info->samples_per_sec + samples_per_block - 1) / samples_per_block);
    uint32_t size = *bytes + 60u;

    uint8_t* p = mac_realloc(*adpcm, size);
    *adpcm = p;
    memmove(p + 60u, p, *bytes);
    memcpy(p, "RIFF", 4); p += 4;
    wave_u32_le(p, size - 8u); p += 4;
    memcpy(p, "WAVE", 4); p += 4;
    memcpy(p, "fmt ", 4); p += 4;
    wave_u32_le(p, 20); p += 4;
    wave_u16_le(p, WAVE_FORMAT_IMA_ADPCM); p += 2;
    wave_u16_le(p, info->channels); p += 2;
    wave_u32_le(p, info->samples_per_sec); p += 4;
    wave_u32_le(p, byte_rate); p += 4;
    wave_u16_le(p, storage_block_align); p += 2;
    wave_u16_le(p, 4); p += 2;
    wave_u16_le(p, 2); p += 2;
    wave_u16_le(p, samples_per_block); p += 2;
    memcpy(p, "fact", 4); p += 4;
    wave_u32_le(p, 4); p += 4;
    wave_u32_le(p, (uint32_t)total_pcm_frames); p += 4;
    memcpy(p, "data", 4); p += 4;
    wave_u32_le(p, *bytes);
    *bytes = size;
    return true;
}
#pragma endregion // wave
#pragma region codec
#pragma region codec_ring_buffer
#define DEF_RING_NODE_MIN_SIZE 4096
#define DEF_RING_BUFF_MIN_LEN 16

typedef struct _codec_ring_buffer {
    codec_ring_node_t *head, *curr;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    uint32_t size, cnt;
} codec_ring_buffer_t;

void codec_ring_buffer_free(codec_ring_buffer_t* ring) {
    pthread_cond_destroy(&ring->cond);
    pthread_mutex_destroy(&ring->lock);
    mac_free(ring->head);
    mac_free(ring);
}

codec_ring_buffer_t* codec_ring_buffer_new(uint32_t size, uint32_t cnt) {
    if (DEF_RING_BUFF_MIN_LEN > cnt)
        cnt = DEF_RING_BUFF_MIN_LEN;
    if (DEF_RING_NODE_MIN_SIZE > size)
        size = DEF_RING_NODE_MIN_SIZE;
    codec_ring_buffer_t* ring = mac_new(codec_ring_buffer_t);
    ring->cnt = cnt;
    ring->size = size;
    size += sizeof(codec_ring_buffer_t);
    ring->head = mac_malloc0(size * cnt);
    for (uint32_t i = 0; i < cnt; i++) {
        codec_ring_node_t* node = (codec_ring_node_t*)((uint8_t*)ring->head + i * size);
        node->next = (codec_ring_node_t*)((uint8_t*)ring->head + size * ((i + 1) % cnt));
    }
    ring->curr = ring->head;
    pthread_mutex_init(&ring->lock, NULL);
    pthread_cond_init(&ring->cond, NULL);
    return ring;
}

void codec_ring_buffer_reset(codec_ring_buffer_t* ring, uint32_t size, uint32_t cnt) {
    mac_return_if_fail(ring && size && cnt);
    if (ring->size >= size && ring->cnt >= cnt) return;
    pthread_mutex_lock(&ring->lock);
    ring->cnt = cnt;
    ring->size = size;
    size += sizeof(codec_ring_buffer_t);
    ring->head = mac_realloc(ring->head, size * cnt);
    for (uint32_t i = 0; i < cnt; i++) {
        codec_ring_node_t* node = (codec_ring_node_t*)((uint8_t*)ring->head + i * size);
        atomic_store_explicit(&node->state, E_CODEC_RING_NODE_STATE_IDLE, memory_order_relaxed);
        node->next = (codec_ring_node_t*)((uint8_t*)ring->head + size * ((i + 1) % cnt));
    }
    ring->curr = ring->head;
    pthread_mutex_unlock(&ring->lock);
}

#pragma region codec_ring_node

void codec_ring_buffer_free_node(codec_ring_buffer_t* ring, codec_ring_node_t* node) {
    atomic_store_explicit(&node->state, E_CODEC_RING_NODE_STATE_IDLE, memory_order_release);
    pthread_cond_signal(&ring->cond);
}

codec_ring_node_t* codec_ring_buffer_get_node(codec_ring_buffer_t* ring) {
    pthread_mutex_lock(&ring->lock);
    codec_ring_node_state_e exp = E_CODEC_RING_NODE_STATE_IDLE;
    while (!atomic_compare_exchange_strong_explicit(&ring->curr->state, &exp, E_CODEC_RING_NODE_STATE_USING, memory_order_acquire, memory_order_relaxed)) {
        pthread_cond_wait(&ring->cond, &ring->lock);
        exp = E_CODEC_RING_NODE_STATE_IDLE;
    }
    codec_ring_node_t* ret = ring->curr;
    ring->curr = ring->curr->next;
    pthread_mutex_unlock(&ring->lock);
    return ret;
}

#pragma endregion // codec_ring_node
#pragma endregion // codec_ring_buffer
#pragma region codec_container
#pragma region md5
// Minimal correct MD5 (RFC 1321 / RSA reference). Public-domain.
typedef struct _misc_md5 {
    uint32_t state[4];
    uint32_t count[2];
    uint8_t  buffer[64];
} misc_md5_t;

#define MD5_F(x, y, z) (((x) & (y)) | ((~x) & (z)))
#define MD5_G(x, y, z) (((x) & (z)) | ((y) & (~z)))
#define MD5_H(x, y, z) ((x) ^ (y) ^ (z))
#define MD5_I(x, y, z) ((y) ^ ((x) | (~z)))
#define MD5_ROT(x, n) (((x) << (n)) | ((x) >> (32 - (n))))
#define MD5_FF(a, b, c, d, x, s, ac) \
    do { (a) += MD5_F((b), (c), (d)) + (x) + (uint32_t)(ac); (a) = MD5_ROT((a), (s)); (a) += (b); } while (0)
#define MD5_GG(a, b, c, d, x, s, ac) \
    do { (a) += MD5_G((b), (c), (d)) + (x) + (uint32_t)(ac); (a) = MD5_ROT((a), (s)); (a) += (b); } while (0)
#define MD5_HH(a, b, c, d, x, s, ac) \
    do { (a) += MD5_H((b), (c), (d)) + (x) + (uint32_t)(ac); (a) = MD5_ROT((a), (s)); (a) += (b); } while (0)
#define MD5_II(a, b, c, d, x, s, ac) \
    do { (a) += MD5_I((b), (c), (d)) + (x) + (uint32_t)(ac); (a) = MD5_ROT((a), (s)); (a) += (b); } while (0)

static void misc_md5_transform(uint32_t state[4], const uint8_t block[64])
{
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3], x[16];
    for (int i = 0; i < 16; i++) {
        x[i] = (uint32_t)block[i * 4 + 0] | ((uint32_t)block[i * 4 + 1] << 8) | ((uint32_t)block[i * 4 + 2] << 16) | ((uint32_t)block[i * 4 + 3] << 24);
    }
    MD5_FF(a, b, c, d, x[ 0],  7, 0xd76aa478); MD5_FF(d, a, b, c, x[ 1], 12, 0xe8c7b756);
    MD5_FF(c, d, a, b, x[ 2], 17, 0x242070db); MD5_FF(b, c, d, a, x[ 3], 22, 0xc1bdceee);
    MD5_FF(a, b, c, d, x[ 4],  7, 0xf57c0faf); MD5_FF(d, a, b, c, x[ 5], 12, 0x4787c62a);
    MD5_FF(c, d, a, b, x[ 6], 17, 0xa8304613); MD5_FF(b, c, d, a, x[ 7], 22, 0xfd469501);
    MD5_FF(a, b, c, d, x[ 8],  7, 0x698098d8); MD5_FF(d, a, b, c, x[ 9], 12, 0x8b44f7af);
    MD5_FF(c, d, a, b, x[10], 17, 0xffff5bb1); MD5_FF(b, c, d, a, x[11], 22, 0x895cd7be);
    MD5_FF(a, b, c, d, x[12],  7, 0x6b901122); MD5_FF(d, a, b, c, x[13], 12, 0xfd987193);
    MD5_FF(c, d, a, b, x[14], 17, 0xa679438e); MD5_FF(b, c, d, a, x[15], 22, 0x49b40821);
    MD5_GG(a, b, c, d, x[ 1],  5, 0xf61e2562); MD5_GG(d, a, b, c, x[ 6],  9, 0xc040b340);
    MD5_GG(c, d, a, b, x[11], 14, 0x265e5a51); MD5_GG(b, c, d, a, x[ 0], 20, 0xe9b6c7aa);
    MD5_GG(a, b, c, d, x[ 5],  5, 0xd62f105d); MD5_GG(d, a, b, c, x[10],  9, 0x02441453);
    MD5_GG(c, d, a, b, x[15], 14, 0xd8a1e681); MD5_GG(b, c, d, a, x[ 4], 20, 0xe7d3fbc8);
    MD5_GG(a, b, c, d, x[ 9],  5, 0x21e1cde6); MD5_GG(d, a, b, c, x[14],  9, 0xc33707d6);
    MD5_GG(c, d, a, b, x[ 3], 14, 0xf4d50d87); MD5_GG(b, c, d, a, x[ 8], 20, 0x455a14ed);
    MD5_GG(a, b, c, d, x[13],  5, 0xa9e3e905); MD5_GG(d, a, b, c, x[ 2],  9, 0xfcefa3f8);
    MD5_GG(c, d, a, b, x[ 7], 14, 0x676f02d9); MD5_GG(b, c, d, a, x[12], 20, 0x8d2a4c8a);
    MD5_HH(a, b, c, d, x[ 5],  4, 0xfffa3942); MD5_HH(d, a, b, c, x[ 8], 11, 0x8771f681);
    MD5_HH(c, d, a, b, x[11], 16, 0x6d9d6122); MD5_HH(b, c, d, a, x[14], 23, 0xfde5380c);
    MD5_HH(a, b, c, d, x[ 1],  4, 0xa4beea44); MD5_HH(d, a, b, c, x[ 4], 11, 0x4bdecfa9);
    MD5_HH(c, d, a, b, x[ 7], 16, 0xf6bb4b60); MD5_HH(b, c, d, a, x[10], 23, 0xbebfbc70);
    MD5_HH(a, b, c, d, x[13],  4, 0x289b7ec6); MD5_HH(d, a, b, c, x[ 0], 11, 0xeaa127fa);
    MD5_HH(c, d, a, b, x[ 3], 16, 0xd4ef3085); MD5_HH(b, c, d, a, x[ 6], 23, 0x04881d05);
    MD5_HH(a, b, c, d, x[ 9],  4, 0xd9d4d039); MD5_HH(d, a, b, c, x[12], 11, 0xe6db99e5);
    MD5_HH(c, d, a, b, x[15], 16, 0x1fa27cf8); MD5_HH(b, c, d, a, x[ 2], 23, 0xc4ac5665);
    MD5_II(a, b, c, d, x[ 0],  6, 0xf4292244); MD5_II(d, a, b, c, x[ 7], 10, 0x432aff97);
    MD5_II(c, d, a, b, x[14], 15, 0xab9423a7); MD5_II(b, c, d, a, x[ 5], 21, 0xfc93a039);
    MD5_II(a, b, c, d, x[12],  6, 0x655b59c3); MD5_II(d, a, b, c, x[ 3], 10, 0x8f0ccc92);
    MD5_II(c, d, a, b, x[10], 15, 0xffeff47d); MD5_II(b, c, d, a, x[ 1], 21, 0x85845dd1);
    MD5_II(a, b, c, d, x[ 8],  6, 0x6fa87e4f); MD5_II(d, a, b, c, x[15], 10, 0xfe2ce6e0);
    MD5_II(c, d, a, b, x[ 6], 15, 0xa3014314); MD5_II(b, c, d, a, x[13], 21, 0x4e0811a1);
    MD5_II(a, b, c, d, x[ 4],  6, 0xf7537e82); MD5_II(d, a, b, c, x[11], 10, 0xbd3af235);
    MD5_II(c, d, a, b, x[ 2], 15, 0x2ad7d2bb); MD5_II(b, c, d, a, x[ 9], 21, 0xeb86d391);
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
}

static void misc_md5_init(misc_md5_t* ctx)
{
    ctx->count[0] = ctx->count[1] = 0;
    ctx->state[0] = 0x67452301u;
    ctx->state[1] = 0xefcdab89u;
    ctx->state[2] = 0x98badcfeu;
    ctx->state[3] = 0x10325476u;
}

static void misc_md5_update(misc_md5_t* ctx, const uint8_t* data, uint32_t len)
{
    uint32_t idx = (ctx->count[0] >> 3) & 0x3Fu;
    uint32_t bitlen = len << 3;
    if ((ctx->count[0] += bitlen) < bitlen) ctx->count[1]++;
    ctx->count[1] += (len >> 29);
    uint32_t part = 64u - idx;
    uint32_t i = 0;
    if (len >= part) {
        memcpy(ctx->buffer + idx, data, part);
        misc_md5_transform(ctx->state, ctx->buffer);
        for (i = part; i + 63u < len; i += 64u)
            misc_md5_transform(ctx->state, data + i);
        idx = 0;
    }
    if (i < len) memcpy(ctx->buffer + idx, data + i, len - i);
}

static void misc_md5_final(misc_md5_t* ctx, uint8_t digest[16])
{
    static const uint8_t padding[64] = { 0x80 };
    uint8_t bits[8];
    uint32_t lo = ctx->count[0], hi = ctx->count[1];
    bits[0] = (uint8_t)lo; bits[1] = (uint8_t)(lo >> 8);
    bits[2] = (uint8_t)(lo >> 16); bits[3] = (uint8_t)(lo >> 24);
    bits[4] = (uint8_t)hi; bits[5] = (uint8_t)(hi >> 8);
    bits[6] = (uint8_t)(hi >> 16); bits[7] = (uint8_t)(hi >> 24);
    uint32_t idx = (ctx->count[0] >> 3) & 0x3Fu;
    uint32_t pad_len = (idx < 56u) ? (56u - idx) : (120u - idx);
    misc_md5_update(ctx, padding, pad_len);
    misc_md5_update(ctx, bits, 8);
    for (int i = 0; i < 4; i++) {
        digest[i * 4 + 0] = (uint8_t)(ctx->state[i]);
        digest[i * 4 + 1] = (uint8_t)(ctx->state[i] >> 8);
        digest[i * 4 + 2] = (uint8_t)(ctx->state[i] >> 16);
        digest[i * 4 + 3] = (uint8_t)(ctx->state[i] >> 24);
    }
}

#pragma endregion // md5

#pragma region bit_io

// static inline void wr_u16_le(uint8_t* p, uint16_t v)
// {
//     p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
// }
static inline uint8_t* byte_array_data(const c_byte_array_t* a)
{
    return a->data;
}
static inline uint32_t byte_array_size(const c_byte_array_t* a)
{
    return a->len;
}
// static inline void wr_u32_le(uint8_t* p, uint32_t v)
// {
//     p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
//     p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
// }
// static inline uint16_t rd_u16_le(const uint8_t* p)
// {
//     return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
// }
// static inline uint32_t wave_u32_rd_le(const uint8_t* p)
// {
//     return (uint32_t)p[0]
//          | ((uint32_t)p[1] << 8)
//          | ((uint32_t)p[2] << 16)
//          | ((uint32_t)p[3] << 24);
// }

#pragma endregion // bit_io

#pragma region ape_builder

#ifndef MAC_APE_TAG_FLAG_CONTAINS_HEADER
#define MAC_APE_TAG_FLAG_CONTAINS_HEADER (1u << 31)
#define MAC_APE_TAG_FLAG_CONTAINS_FOOTER (1u << 30)
#define MAC_APE_TAG_FLAG_IS_HEADER       (1u << 29)
#endif
#define DEF_ENCODER_VERSION 3990u
#define DEF_PROGRAM_VERSION 13200u
/* -------------------------------------------------------------------------- */
/*  Private APE container builder (misc_ape_builder_t, declared in misc.h).   */
/*  Port of the verified `_old` mac_ape_builder logic above; callers live in  */
/*  encoder.c. The `_old` block is kept intact as reference and requires the  */
/*  `mac_ape_builder_t` typedef if ever re-enabled (removed from cmac.h).     */
/* -------------------------------------------------------------------------- */

typedef struct _misc_ape_md5_args {
    const uint8_t* header;
    const uint8_t* seek_table;
    const uint8_t* frames;
    const uint8_t* term;

    uint32_t header_bytes;
    uint32_t seek_bytes;
    uint32_t frames_bytes;
    uint32_t term_bytes;

    uint8_t ape_header[24];
} misc_ape_md5_args_t;

static bool misc_ape_seek_table_push(misc_ape_builder_t* b, uint32_t offset)
{
    uint8_t le[4];
    wave_u32_le(le, offset);
    if (!c_byte_array_append(b->seek_table32, le, 4)) return false;
    b->total_frames++;
    return true;
}

static bool misc_ape_bytes_append(misc_ape_builder_t* b, const uint8_t* bytes, uint32_t count)
{
    if (!count) return true;
    return c_byte_array_append(b->frames, bytes, count) ? true : false;
}

static void misc_ape_pack_header(uint8_t hdr[24], const misc_ape_builder_t* b)
{
    wave_u16_le(hdr + 0,  (uint16_t)b->args.level);
    wave_u16_le(hdr + 2,  0);
    wave_u32_le(hdr + 4,  b->args.blocks_per_frame);
    wave_u32_le(hdr + 8,  b->final_frame_blocks);
    wave_u32_le(hdr + 12, b->total_frames);
    wave_u16_le(hdr + 16, b->args.bits_per_sample);
    wave_u16_le(hdr + 18, b->args.channels);
    wave_u32_le(hdr + 20, b->args.sample_rate);
}

static void misc_ape_pack_descriptor(uint8_t desc[52], const misc_ape_builder_t* b, uint32_t header_data_bytes, uint32_t frames_bytes_lo, uint32_t frames_bytes_hi, uint32_t term_data_bytes, const uint8_t md5[16])
{
    uint32_t seek_bytes = b->total_frames * 4u;
    memset(desc, 0, 52);
    memcpy(desc, "MAC ", 4);
    // todo: 需要判断 MACF 的情况
    // desc[0] = 'M'; desc[1] = 'A'; desc[2] = 'C';
    // desc[3] = (b->format_flags & (1u << 12)) ? 'F' : ' ';
    wave_u16_le(desc + 4,  DEF_ENCODER_VERSION);   /* version_encoder: 3.99 * 1000 */
    wave_u16_le(desc + 6,  DEF_PROGRAM_VERSION);  /* version_program: 13.17 * 100 */
    wave_u32_le(desc + 8,  52);
    wave_u32_le(desc + 12, 24);
    wave_u32_le(desc + 16, seek_bytes);
    wave_u32_le(desc + 20, header_data_bytes);
    wave_u32_le(desc + 24, frames_bytes_lo);
    wave_u32_le(desc + 28, frames_bytes_hi);
    wave_u32_le(desc + 32, term_data_bytes);
    if (md5) memcpy(desc + 36, md5, 16);
}

static void misc_ape_md5_compute(misc_ape_md5_args_t* args, uint8_t digest[16])
{
    misc_md5_t ctx;
    misc_md5_init(&ctx);
    if (args->header_bytes && args->header)
        misc_md5_update(&ctx, args->header, args->header_bytes);
    if (args->frames && args->frames_bytes) {
        uint32_t aligned = args->frames_bytes & ~3u;
        if (aligned) misc_md5_update(&ctx, args->frames, aligned);
        if (args->frames_bytes & 3u) {
            uint8_t tail[4] = {0};
            memcpy(tail, args->frames + aligned, args->frames_bytes & 3u);
            misc_md5_update(&ctx, tail, 4);
        }
    }
    if (args->term_bytes && args->term)
        misc_md5_update(&ctx, args->term, args->term_bytes);
    misc_md5_update(&ctx, args->ape_header, 24);
    if (args->seek_bytes && args->seek_table)
        misc_md5_update(&ctx, args->seek_table, args->seek_bytes);
    misc_md5_final(&ctx, digest);
}

void misc_ape_builder_free(misc_ape_builder_t* b)
{
    mac_return_if_fail(b);
    c_byte_array_unref(b->output);
    c_byte_array_unref(b->seek_table32);
    c_byte_array_unref(b->frames);
    mac_free(b);
}

misc_ape_builder_t* misc_ape_builder_new(misc_ape_builder_args_t* args)
{
    mac_return_val_if_fail(args, NULL);
    misc_ape_builder_t* b = mac_malloc0(sizeof(misc_ape_builder_t));
    if (MAC_UNLIKELY(!b)) return NULL;
    memcpy(b, args, sizeof(misc_ape_builder_args_t));
    b->frames = c_byte_array_new();
    b->output = c_byte_array_new();
    b->seek_table32 = c_byte_array_new();
    if (MAC_LIKELY(b->frames && b->output && b->seek_table32)) {
        b->final_frame_blocks = args->blocks_per_frame;
        return b;
    }
    misc_ape_builder_free(b);
    return NULL;
}

bool misc_ape_builder_append_frame(misc_ape_builder_t* b, const uint8_t* frame_bytes, uint32_t frame_bytes_count)
{
    mac_return_val_if_true(!b || b->finalized, false);
    if (MAC_LIKELY(frame_bytes_count && c_byte_array_append(b->frames, frame_bytes, frame_bytes_count)))
        return misc_ape_seek_table_push(b, b->frames->len - frame_bytes_count);
    return false;
}

bool misc_ape_builder_adjust_last_seek(misc_ape_builder_t* b, uint32_t add)
{
    mac_return_val_if_fail(b && b->total_frames, false);
    uint8_t* p = b->seek_table32->data + (b->total_frames - 1u) * 4u;
    wave_u32_le(p, wave_u32_rd_le(p) + add);
    return true;
}

bool misc_ape_builder_append_raw(misc_ape_builder_t* b, const uint8_t* bytes, uint32_t count)
{
    mac_return_val_if_true(!b || b->finalized, false);
    if (MAC_UNLIKELY(!count)) return true;
    return misc_ape_bytes_append(b, bytes, count);
}

uint32_t misc_ape_builder_frame_count(misc_ape_builder_t* b)
{ return b ? b->total_frames : 0; }

uint32_t misc_ape_builder_frames_bytes(misc_ape_builder_t* b)
{ return b ? b->frames->len : 0; }

void misc_ape_builder_set_final_frame_blocks(misc_ape_builder_t* b,
                                             uint32_t final_frame_blocks)
{
    if (!b || b->finalized) return;
    b->final_frame_blocks = final_frame_blocks ? final_frame_blocks : b->args.blocks_per_frame;
}


bool misc_ape_builder_finalize(misc_ape_builder_t* b, const uint8_t* header_data, uint32_t header_data_bytes, const uint8_t* term_data, uint32_t term_data_bytes)
{
    mac_return_val_if_true(!b || b->finalized, false);
    if (MAC_UNLIKELY(header_data_bytes && !header_data)) return false;
    if (MAC_UNLIKELY(term_data_bytes && !term_data)) return false;

    uint32_t desc_bytes = 52;
    uint32_t header_bytes = 24;

    misc_ape_md5_args_t args = {
        .header = header_data,
        .frames = b->frames->data,
        .term = term_data,
        .header_bytes = header_data_bytes,
        .seek_bytes = b->total_frames * 4u,
        .frames_bytes = b->frames->len,
        .term_bytes = term_data_bytes,
    };
    uint32_t frames_offset = desc_bytes + header_bytes + args.seek_bytes + header_data_bytes;

    if (args.seek_bytes) {
        uint8_t* seek_w = (uint8_t*)mac_malloc(args.seek_bytes);
        if (MAC_UNLIKELY(!seek_w)) return false;
        for (uint32_t i = 0; i < b->total_frames; i++)
            wave_u32_le(seek_w + i * 4u, frames_offset + wave_u32_rd_le(b->seek_table32->data + i * 4u));
        args.seek_table = seek_w;
    }

    uint8_t digest[16];
    uint8_t desc[52];
    misc_ape_pack_header(args.ape_header, b);
    misc_ape_md5_compute(&args, digest);
    misc_ape_pack_descriptor(desc, b, header_data_bytes, args.frames_bytes, 0, term_data_bytes, digest);

    bool rev = c_byte_array_append(b->output, desc, 52);
    rev = rev && c_byte_array_append(b->output, args.ape_header, 24);
    if (rev && args.seek_bytes)
        rev = c_byte_array_append(b->output, args.seek_table, args.seek_bytes);
    if (rev && header_data_bytes)
        rev = c_byte_array_append(b->output, header_data, header_data_bytes);
    rev = rev && args.frames_bytes && c_byte_array_append(b->output, b->frames->data, args.frames_bytes);
    if (rev && term_data_bytes)
        rev = c_byte_array_append(b->output, term_data, term_data_bytes);
    if (MAC_LIKELY(rev)) {
        // Record the final layout into the descriptor pairs.
        b->descriptor          = (misc_ape_data_pair_t){ 0, desc_bytes };
        b->header              = (misc_ape_data_pair_t){ desc_bytes, header_bytes };
        b->seek_table          = (misc_ape_data_pair_t){ desc_bytes + header_bytes, args.seek_bytes };
        b->header_data         = (misc_ape_data_pair_t){ desc_bytes + header_bytes + args.seek_bytes, header_data_bytes };
        b->frame_data          = (misc_ape_data_pair_t){ frames_offset, args.frames_bytes };
        b->terminating_data    = (misc_ape_data_pair_t){ frames_offset + args.frames_bytes, term_data_bytes };
        b->tag_offset          = 0;
        memcpy(b->md5, digest, 16);

        // Make seek_table32 hold the file-absolute values (as written).
        for (uint32_t i = 0; i < b->total_frames; i++) {
            uint8_t* p = b->seek_table32->data + i * 4u;
            wave_u32_le(p, frames_offset + wave_u32_rd_le(p));
        }
        b->finalized = true;
    }

    mac_free((void*)args.seek_table);
    return rev;
}

bool misc_ape_builder_take(misc_ape_builder_t* b, uint8_t** out_bytes, uint32_t* out_bytes_count)
{
    mac_return_val_if_fail(out_bytes && out_bytes_count, false);
    mac_return_val_if_fail(b && b->finalized, false);
    *out_bytes = c_byte_array_steal(b->output, out_bytes_count);
    return *out_bytes_count;
}

bool MAC_API mac_misc_ape_md5_recompute(const uint8_t* blob, uint32_t bytes, uint8_t out_md5[16])
{
    mac_return_val_if_fail(blob && out_md5 && 76 < bytes, false);
    if (MAC_LIKELY(memcmp(blob, "MAC ", 4) && memcmp(blob, "MACF", 4)))
        return false;
    uint32_t desc_bytes     = wave_u32_rd_le(blob + 8);
    uint32_t header_bytes   = wave_u32_rd_le(blob + 12);
    uint32_t frames_hi      = wave_u32_rd_le(blob + 28);
    if (MAC_UNLIKELY(desc_bytes < 52 || header_bytes < 24 || frames_hi)) return false;
    misc_ape_md5_args_t args = {
        .header_bytes = wave_u32_rd_le(blob + 20),
        .seek_bytes = wave_u32_rd_le(blob + 16),
        .frames_bytes = wave_u32_rd_le(blob + 24),
        .term_bytes = wave_u32_rd_le(blob + 32)
    };
    uint64_t need = (uint64_t)desc_bytes + header_bytes + args.header_bytes + args.seek_bytes + args.frames_bytes + args.term_bytes;
    if (MAC_UNLIKELY(need > bytes)) return false;

    memcpy(args.ape_header, blob + desc_bytes, 24);
    args.header     = blob + desc_bytes + header_bytes + args.seek_bytes;
    args.seek_table = blob + desc_bytes + header_bytes;
    args.frames     = args.header + args.header_bytes;
    args.term       = args.frames + args.frames_bytes;
    misc_ape_md5_compute(&args, out_md5);
    return true;
}

#pragma endregion // ape_builder
#pragma region ape_parse

bool mac_misc_ape_parse(const uint8_t* blob, uint32_t bytes, mac_ape_info_t* info, mac_error_t** err)
{
    mac_return_error_if_fail(blob && info, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(76u > bytes, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(memcmp(blob, "MAC ", 4) && memcmp(blob, "MACF", 4), err, MAC_ERROR_INVALID_INPUT_FILE);
    /* 上游 MAC SDK 以 nVersion >= 3980 作为新旧容器格式分界（APEHeader.cpp:164
     * Analyze()：>= 3980 → descriptor 布局，否则 → APE_HEADER_OLD 旧布局）。
     * 旧布局（v3.97 及更早，如 3rd Party 的 Yesterday Once More / Hotel California：
     * 32 字节旧头 + WAV 头 + 帧数据，无 descriptor / seek table 字段）本库未实现解析，
     * 若继续按新布局解析会把旧字段误读成垃圾 descriptor，报出费解的
     * NEED_MORE_DATA / INVALID_INPUT_FILE，故在 prepare 阶段直接拒绝并给出明确错误。 */
    if (wave_u16_rd_le(blob + 4) < 3980)
        mac_set_error_and_return(err, MAC_ERROR_UNSUPPORTED_INPUT_FILE, false);
    memset(info, 0, sizeof(*info));
    // info->version_encoder       = wave_u16_rd_le(blob + 4);
    // info->version_program       = wave_u16_rd_le(blob + 6);
    info->descriptor_bytes      = wave_u32_rd_le(blob + 8);
    info->header_bytes          = wave_u32_rd_le(blob + 12);
    mac_return_error_if_true(52 > info->descriptor_bytes || 24 > info->header_bytes, err, MAC_ERROR_INVALID_INPUT_FILE);
    info->seek_table_offset = info->descriptor_bytes + info->header_bytes;
    info->seek_table_bytes      = wave_u32_rd_le(blob + 16);
    mac_return_error_if_true(info->seek_table_offset + info->seek_table_bytes > bytes, err, MAC_NEED_MORE_DATA);
    info->header_data_bytes     = wave_u32_rd_le(blob + 20);
    info->ape_frame_data_bytes   = wave_u32_rd_le(blob + 24);
    info->ape_frame_data_bytes_high = wave_u32_rd_le(blob + 28);
    info->terminating_data_bytes = wave_u32_rd_le(blob + 32);
    
    memcpy(info->md5, blob + 36, 16);
    info->header_offset     = info->descriptor_bytes;
    const uint8_t* hdr = blob + info->header_offset;
    info->compression_level = wave_u16_rd_le(hdr + 0);
    // info->format_flags      = wave_u16_rd_le(hdr + 2);
    info->blocks_per_frame  = wave_u32_rd_le(hdr + 4);
    info->final_frame_blocks = wave_u32_rd_le(hdr + 8);
    info->total_frames      = wave_u32_rd_le(hdr + 12);
    info->bits_per_sample   = wave_u16_rd_le(hdr + 16);
    info->channels          = wave_u16_rd_le(hdr + 18);
    info->sample_rate       = wave_u32_rd_le(hdr + 20);

    info->header_data_offset = info->seek_table_offset + info->seek_table_bytes;
    info->frames_offset      = info->header_data_offset + info->header_data_bytes;
    info->frames_bytes       = info->ape_frame_data_bytes;
    info->terminating_data_offset = info->frames_offset + info->frames_bytes;
    uint64_t end_of_data = (uint64_t)info->terminating_data_offset + info->terminating_data_bytes;
    // if (end_of_data > bytes) {
    //     if (err) mac_error_init(err, MAC_ERROR_DOMAIN_DECODE, MAC_ERROR_INVALID_INPUT_FILE, __func__);
    //     return false;
    // }
    // info->seek_table = NULL;
    // info->seek_table64 = NULL;
    if (info->seek_table_bytes > 0 && info->total_frames > 0) {
        mac_return_error_if_true(info->seek_table_offset + info->total_frames * 4u > bytes, err, MAC_NEED_MORE_DATA);
        uint32_t n = info->seek_table_bytes / 4u;
        if (n < info->total_frames) n = info->total_frames;

        uint32_t seek_table_size = info->total_frames * sizeof(uint32_t);
        uint32_t seek_table_alloc = seek_table_size + info->total_frames * sizeof(int64_t);
        if (seek_table_alloc > info->seek_table_alloc) {
            info->seek_table_alloc = seek_table_alloc;
            info->seek_table = mac_realloc(info->seek_table, seek_table_alloc);
            mac_return_error_if_fail(info->seek_table, err, MAC_ERROR_INSUFFICIENT_MEMORY);
            info->seek_table64 = (int64_t*)((uint8_t*)info->seek_table + seek_table_size);
        }
        // info->seek_table = (uint32_t*)mac_realloc(info->seek_table, info->total_frames * sizeof(uint32_t));
        // info->seek_table64 = (int64_t*)mac_realloc(info->seek_table64, info->total_frames * sizeof(int64_t));
        // if (!info->seek_table || !info->seek_table64) {
        //     if (err) mac_error_init(err, MAC_ERROR_DOMAIN_DECODE, MAC_ERROR_INSUFFICIENT_MEMORY, __func__);
        //     return false;
        // }
        /* Apply Convert32BitSeekTable-style rollover accumulation so the
         * seek values can be used directly as absolute source offsets
         * > 4 GiB without modulo surprises. Each int64 entry is the
         * absolute start of frame i in the source byte stream. */
        uint64_t carry = 0;
        uint32_t prev_raw = 0;
        for (uint32_t i = 0; i < info->total_frames; i++) {
            uint32_t cur = wave_u32_rd_le(blob + info->seek_table_offset + i * 4u);
            info->seek_table[i] = cur;
            if (i > 0 && cur < prev_raw) carry += 0x100000000ull;
            info->seek_table64[i] = (int64_t)(carry + cur);
            prev_raw = cur;
        }
    }
    info->tag_offset = 0;
    if (bytes >= end_of_data + 32 && !memcmp(blob + bytes - 32, "APETAGEX", 8)) {
        uint32_t tag_size = wave_u32_rd_le(blob + bytes - 32 + 12);
        uint32_t flags = wave_u32_rd_le(blob + bytes - 32 + 20);
        uint64_t total_tag = tag_size;
        if (flags & MAC_APE_TAG_FLAG_CONTAINS_HEADER) total_tag += 32u;
        if (total_tag <= bytes - end_of_data)
            info->tag_offset = (uint32_t)(bytes - total_tag);
    }
    return true;
}

bool mac_misc_ape_get_frame(const mac_ape_info_t* info, uint32_t frame_idx, const uint8_t* blob, uint32_t bytes, const uint8_t** frame_data, uint32_t* frame_bytes)
{
    if (!info || !frame_data || !frame_bytes) return false;
    if (frame_idx >= info->total_frames) return false;
    if (!info->seek_table64) return false;
    int64_t off64 = info->seek_table64[frame_idx];
    if (off64 < 0 || (uint64_t)off64 >= bytes) return false;
    int64_t end64;
    if (frame_idx + 1 < info->total_frames)
        end64 = info->seek_table64[frame_idx + 1];
    else
        end64 = (int64_t)((uint64_t)info->frames_offset + info->frames_bytes);
    /* Incomplete stream: do not clamp; caller should NEED_MORE_DATA. */
    if ((uint64_t)end64 > bytes) return false;
    if (end64 <= off64) return false;
    *frame_data = blob + (uint32_t)off64;
    *frame_bytes = (uint32_t)(end64 - off64);
    return true;
}

void mac_ape_info_free(mac_ape_info_t* info)
{
    if (MAC_UNLIKELY(!info)) return;
    mac_free(info->seek_table);
}

uint8_t* mac_misc_ape_barr_data(const c_byte_array_t* a) { return a->data; }
uint32_t mac_misc_ape_barr_size(const c_byte_array_t* a) { return a->len; }

#pragma endregion // ape_parse

#pragma endregion // codec
#pragma region ape_tag_builder
#define DEF_MAX_TAG_NAME_LEN 16
typedef struct _misc_tag_entry {
    char*   name;       // NUL-terminated
    uint8_t* value;
    uint32_t value_size;
    uint32_t flags;
} misc_tag_entry_t;

typedef struct mac_misc_tag_builder {
    uint32_t version;
    misc_tag_entry_t* items;
    uint32_t count, alloc;
} mac_misc_tag_builder_t;

static int mac_misc_tag_builder_find(mac_misc_tag_builder_t* builder, const char* name)
{
    for (uint32_t i = 0; i < builder->count; i++) {
        if (!pf_strncasecmp(builder->items[i].name, name, DEF_MAX_TAG_NAME_LEN))
            return (int)i;
    }
    return -1;
}

static void ape_tag_write_footer(uint8_t out[32], uint32_t version, uint32_t field_bytes, uint32_t field_count, uint32_t flags)
{
    memset(out, 0, 32);
    memcpy(out, "APETAGEX", 8);
    wave_u32_le(out + 8,  version ? version : 2000);
    wave_u32_le(out + 12, field_bytes + 32u);
    wave_u32_le(out + 16, field_count);
    wave_u32_le(out + 20, flags);
}

void MAC_API mac_misc_tag_builder_free(mac_misc_tag_builder_t* builder) {
    mac_return_if_fail(builder);
    for (uint32_t i = 0; i < builder->count; i++) {
        mac_free(builder->items[i].name);
        mac_free(builder->items[i].value);
    }
    mac_free(builder->items);
    mac_free(builder);
}

mac_misc_tag_builder_t* MAC_API mac_misc_tag_builder_new(void) {
    return mac_new0(mac_misc_tag_builder_t);
}


bool MAC_API mac_misc_tag_builder_set_field(mac_misc_tag_builder_t* builder, const char* name, const void* value, uint32_t value_size, uint32_t flags)
{
    if (!builder || !name || (!value && value_size)) return false;
    int idx = mac_misc_tag_builder_find(builder, name);
    if (idx >= 0) {
        uint8_t* nv = (uint8_t*)(value_size ? mac_malloc(value_size) : NULL);
        if (value_size && !nv) return false;
        if (value_size) memcpy(nv, value, value_size);
        mac_free(builder->items[idx].value);
        builder->items[idx].value = nv;
        builder->items[idx].value_size = value_size;
        builder->items[idx].flags = flags;
        return true;
    }
    if (builder->count == builder->alloc) {
        uint32_t nc = builder->alloc ? builder->alloc * 2 : 4;
        misc_tag_entry_t* ni = (misc_tag_entry_t*)mac_realloc(
            builder->items, nc * sizeof(misc_tag_entry_t));
        if (!ni) return false;
        builder->items = ni;
        builder->alloc = nc;
    }
    size_t nl = strlen(name) + 1;
    char* nn = (char*)mac_malloc(nl);
    if (!nn) return false;
    memcpy(nn, name, nl);
    uint8_t* nv = (uint8_t*)(value_size ? mac_malloc(value_size) : NULL);
    if (value_size && !nv) { mac_free(nn); return false; }
    if (value_size) memcpy(nv, value, value_size);
    builder->items[builder->count].name = nn;
    builder->items[builder->count].value = nv;
    builder->items[builder->count].value_size = value_size;
    builder->items[builder->count].flags = flags;
    builder->count++;
    return true;
}

bool MAC_API mac_misc_tag_builder_remove_field(mac_misc_tag_builder_t* builder, const char* name)
{
    if (!builder || !name) return false;
    int idx = mac_misc_tag_builder_find(builder, name);
    if (idx < 0) return false;
    mac_free(builder->items[idx].name);
    mac_free(builder->items[idx].value);
    uint32_t last = builder->count - 1;
    if ((uint32_t)idx != last) builder->items[idx] = builder->items[last];
    builder->count--;
    return true;
}

uint32_t MAC_API mac_misc_tag_builder_field_count(mac_misc_tag_builder_t* builder)
{
    return builder ? builder->count : 0;
}

bool MAC_API mac_misc_tag_builder_field_at(mac_misc_tag_builder_t* builder, uint32_t idx,
                                    mac_ape_tag_field_t* out)
{
    if (!builder || idx >= builder->count || !out) return false;
    out->name       = builder->items[idx].name;
    out->name_size  = (uint32_t)strlen(builder->items[idx].name) + 1;
    out->value      = builder->items[idx].value;
    out->value_size = builder->items[idx].value_size;
    out->flags      = builder->items[idx].flags;
    return true;
}

bool MAC_API mac_misc_tag_builder_wrap_ape_and_free(mac_misc_tag_builder_t* builder,
                                              uint8_t** output, uint32_t* output_bytes)
{
    if (!builder || !output || !output_bytes) return false;
    if (!*output || !*output_bytes) return false;
    uint32_t field_count = builder->count;
    if (field_count == 0) {
        mac_misc_tag_builder_free(builder);
        return true;
    }
    uint32_t body_bytes = 0;
    for (uint32_t i = 0; i < field_count; i++) {
        body_bytes += 4u + 4u + (uint32_t)strlen(builder->items[i].name) + 1u
                    + builder->items[i].value_size;
    }
    uint32_t tag_size = body_bytes + 32;
    uint32_t new_size = *output_bytes + tag_size;
    uint8_t* p = (uint8_t*)mac_realloc(*output, new_size);
    if (!p) { mac_misc_tag_builder_free(builder); return false; }
    *output = p;
    uint8_t* tag_start = p + *output_bytes;
    for (uint32_t i = 0; i < field_count; i++) {
        wave_u32_le(tag_start + 0, builder->items[i].value_size);
        wave_u32_le(tag_start + 4, builder->items[i].flags);
        tag_start += 8;
        uint32_t nlen = (uint32_t)strlen(builder->items[i].name) + 1u;
        memcpy(tag_start, builder->items[i].name, nlen);
        tag_start += nlen;
        if (builder->items[i].value_size) {
            memcpy(tag_start, builder->items[i].value, builder->items[i].value_size);
            tag_start += builder->items[i].value_size;
        }
    }
    ape_tag_write_footer(tag_start, builder->version, body_bytes, field_count,
                         MAC_APE_TAG_FLAG_CONTAINS_FOOTER);
    *output_bytes = new_size;
    mac_misc_tag_builder_free(builder);
    return true;
}

mac_misc_tag_builder_t* MAC_API mac_misc_tag_builder_parse(const uint8_t* tag_bytes, uint32_t bytes)
{
    if (!tag_bytes || bytes < 32) return NULL;
    if (memcmp(tag_bytes + bytes - 32, "APETAGEX", 8) != 0) return NULL;
    const uint8_t* footer = tag_bytes + bytes - 32;
    uint32_t version = wave_u32_rd_le(footer + 8);
    uint32_t declared = wave_u32_rd_le(footer + 12);
    uint32_t count = wave_u32_rd_le(footer + 16);
    if (declared < 32 || declared > bytes || count > 1024) return NULL;
    const uint8_t* fields = tag_bytes + bytes - declared;
    const uint8_t* fields_end = footer;
    mac_misc_tag_builder_t* b = mac_misc_tag_builder_new();
    if (!b) return NULL;
    b->version = version ? version : 2000;
    const uint8_t* p = fields;
    for (uint32_t i = 0; i < count && p + 8 <= fields_end; i++) {
        uint32_t vlen = wave_u32_rd_le(p);
        uint32_t flgs = wave_u32_rd_le(p + 4);
        p += 8;
        const uint8_t* name_end = p;
        while (name_end < fields_end && *name_end) name_end++;
        if (name_end >= fields_end) break;
        uint32_t nlen = (uint32_t)(name_end - p);
        if (nlen >= 256) break;
        char namebuf[256];
        memcpy(namebuf, p, nlen);
        namebuf[nlen] = 0;
        p = name_end + 1;
        if (p + vlen > fields_end) break;
        if (!mac_misc_tag_builder_set_field(b, namebuf, p, vlen, flgs)) {
            mac_misc_tag_builder_free(b);
            return NULL;
        }
        p += vlen;
    }
    return b;
}

bool MAC_API mac_misc_ape_info_to_wavefmt(const mac_ape_info_t* info, mac_wavefmt_t* fmt)
{
    if (!info || !fmt) return false;
    memset(fmt, 0, sizeof(*fmt));
    fmt->format = MAC_WAVE_TYPE_PCM;
    fmt->channels = info->channels;
    fmt->samples_per_sec = info->sample_rate;
    fmt->bits_per_sample = (mac_wave_bits_per_sample_e)info->bits_per_sample;
    fmt->block_align = (uint16_t)(info->channels * (info->bits_per_sample / 8u));
    fmt->avg_bytes_per_sec = info->sample_rate * fmt->block_align;
    fmt->samples_per_block = (uint16_t)(info->blocks_per_frame > UINT16_MAX
                                          ? UINT16_MAX : info->blocks_per_frame);
    return fmt->channels && fmt->samples_per_sec && fmt->block_align;
}

#pragma endregion // ape_tag_builder
