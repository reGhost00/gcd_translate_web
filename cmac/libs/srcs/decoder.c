#include <pthread.h>
#include <stdint.h>
#include <string.h>

#include "cmac.h"
#include "cter.h"
#include "inner.h"
#include "misc.h"

#pragma region decoder
#pragma region decoder_private

#define mac_return_error_if_fail(expr, err, code) do { if (MAC_UNLIKELY(!(expr))) { mac_error_init((err), MAC_ERROR_DOMAIN_DECODE, code, __func__); return false; } } while (0)
#define mac_return_error_if_true(expr, err, code) do { if (MAC_UNLIKELY(expr))    { mac_error_init((err), MAC_ERROR_DOMAIN_DECODE, code, __func__); return false; } } while (0)
#define mac_set_error_and_return(err, code, val)  do { mac_error_init((err), MAC_ERROR_DOMAIN_DECODE, code, __func__); return (val); } while (0)
#define mac_set_error(err, code)                   do { mac_error_init((err), MAC_ERROR_DOMAIN_DECODE, code, __func__); } while (0)

#define DEF_DECODE_BUFF_SIZE (1 << 16) // 32768u
#define DEF_DECODE_PLAYBACK_CHUNK_SIZE 4096u
#define DEF_DECODE_PLAYBACK_SEEK_SIZE 8192u

#define container_of(ptr, type, member) ({ \
   const typeof( ((type *)0)->member ) *__mptr = (ptr); \
   (type *)( (char *)__mptr - offsetof(type,member) );})

typedef enum _mac_decoder_state {
    E_DECODER_STATE_PREPARE,
    E_DECODER_STATE_WORKING,
    E_DECODER_STATE_PROCESS,
    E_DECODER_STATE_PLAYBACK,
    E_DECODER_STATE_DONE,
    // E_DECODER_STATE_ERROR
} mac_decoder_state_e;

typedef struct _mac_decoder_pull {
    mac_data_source_t src;
    uint8_t* buff;
    uint32_t alloc;
    uint32_t prev;
    void* usd;
} mac_decoder_pull_t;

typedef struct _mac_decoder_playback {
    mac_decoder_pull_t core;
    pfn_mac_notify close;
    uint8_t* padding;
    uint32_t alloc, read, write;

    // uint8_t*  pcm_pending;     /* s16 未交付残段（上一 container block 多余部分） */
    uint64_t  cursor;      /* 已交付给调用方的 PCM 帧数 */
    // uint32_t  pcm_cap, pcm_r, pcm_w;    /* byte cursors in pcm_pending */
} mac_decoder_playback_t;

typedef struct _wave_info {
    mac_wavefmt_t storage_format;    // fmt chunk 解析得到的"存储层"格式（block_align/bits/avg_rate 取 ADPCM 值；format 字段被强制写为 PCM，与 storage_tag 不一致，慎用 format 字段判类型）
    mac_wavefmt_t pcm_format;        // 解码输出的目标 PCM 格式（固定 PCM=1、16bit、block_align = channels*2；供编码器/用户接口对齐输入输出格式）
    uint64_t total_pcm_frames;       // 解码后 PCM 总帧数；优先取 fact chunk，否则用 data_bytes / storage_format.block_align * samples_per_block 估算
    uint32_t data_offset;            // data chunk 数据体相对输入 buffer 起点的字节偏移（= chunk 头后 8 字节）；0 表示尚未定位
    uint16_t storage_tag;            // fmt+8 处的 WAVE 格式 tag（0x0011 = IMA ADPCM 等）；判断存储类型的唯一可靠字段
    uint16_t samples_per_block;      // fmt+26 处每个 ADPCM block 含多少 PCM 帧（IMA ADPCM 通常 505，或 505*N）
} wave_info_t;

/* submit/finish、process、playback 共用 handle（互斥分派）：
 *  - 创建/重置后 handle.submit = 对应 prepare（push 或 pull）；
 *  - process 首次成功后 handle.process = working；
 *  - playback 首次 read_frames 成功后 handle.play.s16/f32 = core，
 *    与 submit/process 互斥（状态机 PREPARE→PROCESS|PLAYBACK）。 */
typedef union _mac_decode_handle {
    typeof(&mac_decoder_submit_frames) submit;
    typeof(&mac_decoder_process_frames) process;
    struct {
        typeof(&mac_decoder_read_frames_s16) s16;
        typeof(&mac_decoder_read_frames_f32) f32;
    } play;
} mac_decode_handle_u;

typedef struct _mac_decoder {
    wave_info_t wave;
    mac_ape_info_t ape_info;
    mac_decode_handle_u handle;
    c_byte_array_t* sink;
    mac_decoder_pull_t* pull;

    uint8_t* buff;            // scratch PCM output per frame

    uint32_t allocated;
    uint32_t data_offset;

    // mac_decoder_api_mode_e mode;
    /* APE container metadata only (seek table owned). No raw APE cache. */
    uint64_t frames;
    uint32_t ape_file_pos;   // absolute file offset of current user window base
    uint32_t ape_frame_idx;
    uint32_t ape_leftover_bytes;
    uint8_t ape_leftover[3];
    mac_decoder_state_e state;
    atomic_uint_fast32_t ref;
} mac_decoder_t;

typedef struct _mac_decoder_convert_ctx mac_decoder_convert_ctx_t;

typedef struct _mac_decoder_convert_job {
    mac_decoder_convert_ctx_t* ctx;
    pthread_t th;
    uint32_t pcm_bytes, idx;
    uint64_t offset, range;
    mac_error_code_e err;
} mac_decoder_convert_job_t;

typedef struct _mac_decoder_convert_ctx {
    wave_info_t wave;
    mac_ape_info_t ape_info;
    uint32_t ncpu;
    uint32_t njob;
    mac_vfs_source_t core;
    uint8_t* ape;
    uint32_t ape_bytes;
    uint8_t* pcm;
    uint32_t pcm_bytes;
    uint64_t total, range;
    mac_cancellable_t* cancel;
    mac_decoder_convert_job_t* jobs;
} mac_decoder_convert_ctx_t;

#pragma region decoder_container_reader
#pragma region decoder_bits_reader

//
// APEF process-stream header parser. Inverse of mac_encoder_process_frames().
// Layout (little-endian, 20 bytes total):
//   [APEF 4B][channels u32][sample_rate u32][block_align u32][samples_per_block u32]
// Returns MAC_NEED_MORE_DATA if bytes < 20; MAC_ERROR_INVALID_INPUT_FILE on bad magic.
static bool ape_decoder_try_parse_header(const uint8_t* data, uint64_t bytes, wave_info_t* info, uint32_t* data_offset_out, mac_error_t** err)
{
    mac_return_error_if_fail(data && info && data_offset_out, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(bytes < 20u, err, MAC_NEED_MORE_DATA);
    // mac_return_error_if_true(memcmp(data, "APEF", 4), err, MAC_ERROR_INVALID_INPUT_FILE);
    mac_return_error_if_true(memcmp(data, "APE ", 4) && memcmp(data, "APEF", 4), err, MAC_ERROR_INVALID_INPUT_FILE);
    memset(info, 0, sizeof(*info));
    uint32_t channels        = (uint32_t)data[4] | ((uint32_t)data[5] << 8) | ((uint32_t)data[6] << 16) | ((uint32_t)data[7] << 24);
    uint32_t sample_rate     = (uint32_t)data[8] | ((uint32_t)data[9] << 8) | ((uint32_t)data[10] << 16) | ((uint32_t)data[11] << 24);
    uint32_t block_align     = (uint32_t)data[12] | ((uint32_t)data[13] << 8) | ((uint32_t)data[14] << 16) | ((uint32_t)data[15] << 24);
    uint32_t samples_per_blk = (uint32_t)data[16] | ((uint32_t)data[17] << 8) | ((uint32_t)data[18] << 16) | ((uint32_t)data[19] << 24);
    mac_return_error_if_fail(channels && sample_rate && block_align && samples_per_blk, err, MAC_ERROR_INVALID_INPUT_FILE);
    mac_return_error_if_true(UINT16_MAX < channels || UINT16_MAX < block_align, err, MAC_ERROR_INVALID_INPUT_FILE);

    info->storage_tag = 0;
    info->storage_format.format        = MAC_WAVE_TYPE_PCM;
    info->storage_format.channels      = (uint16_t)channels;
    info->storage_format.samples_per_sec = sample_rate;
    info->storage_format.block_align   = (uint16_t)block_align;
    info->storage_format.bits_per_sample = MAC_WAVE_16BIT_PER_SAMPLE;
    info->storage_format.avg_bytes_per_sec = sample_rate * block_align;
    info->samples_per_block = samples_per_blk > UINT16_MAX ? UINT16_MAX : (uint16_t)samples_per_blk;
    info->pcm_format.format        = MAC_WAVE_TYPE_PCM;
    info->pcm_format.channels      = (uint16_t)channels;
    info->pcm_format.samples_per_sec = sample_rate;
    info->pcm_format.bits_per_sample = MAC_WAVE_16BIT_PER_SAMPLE;
    info->pcm_format.block_align   = (uint16_t)(channels * 2u);
    info->pcm_format.avg_bytes_per_sec = sample_rate * channels * 2u;
    info->pcm_format.samples_per_block = (uint16_t)samples_per_blk;
    info->data_offset = 0;
    info->total_pcm_frames = 0;
    *data_offset_out = 20u;  // first frame starts right after the APEF header
    return true;
}
#pragma endregion // decoder_bits_reader
//
// Unwrap a self-contained APE frame (8-byte header + payload) into
// `out` as raw ADPCM block bytes. Returns false on truncated input or
// CRC mismatch.
static bool mac_decoder_unwrap_frame(const uint8_t* frame, uint32_t frame_bytes, c_byte_array_t* out, mac_error_t** err)
{
    if (frame_bytes < 8) {
        mac_set_error_and_return(err, MAC_ERROR_INVALID_INPUT_FILE, false);
    }
    uint32_t payload_bytes = (uint32_t)frame[0] | ((uint32_t)frame[1] << 8) | ((uint32_t)frame[2] << 16) | ((uint32_t)frame[3] << 24);
    (void)payload_bytes;  // CRC is currently informational only
    if (8u > frame_bytes) {
        mac_set_error_and_return(err, MAC_ERROR_INVALID_INPUT_FILE, false);
    }
    uint32_t adpcm_bytes = (frame_bytes - 8u) / 2u;
    if (adpcm_bytes * 2u != frame_bytes - 8u) {
        mac_set_error_and_return(err, MAC_ERROR_INVALID_INPUT_FILE, false);
    }
    uint32_t old_len = out->len;
    if (!c_byte_array_set_size(out, old_len + adpcm_bytes)) {
        mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, false);
    }
    uint8_t* dst = out->data + old_len;
    const uint8_t* src = frame + 8;
    for (uint32_t i = 0; i < adpcm_bytes; i++) {
        // Each ADPCM byte is two 4-bit nibbles. payload is bit-packed
        // MSB-first across word boundaries. We read 8 bits at a time
        // (= one ADPCM byte) using 32-bit little-endian word loads.
        uint32_t bit_base = i * 8u;
        uint32_t w0_idx = bit_base >> 5;
        uint32_t w0_off = bit_base & 31u;
        uint32_t w0, w1;
        memcpy(&w0, src + w0_idx * 4, 4);
        uint32_t hi4;
        if (w0_off <= 24u) {
            hi4 = (w0 >> (24u - w0_off)) & 0xFu;
        } else {
            memcpy(&w1, src + (w0_idx + 1u) * 4, 4);
            hi4 = ((w0 << (w0_off - 24u)) | (w1 >> (32u - (w0_off - 24u)))) & 0xFu;
        }
        uint32_t bit_lo = bit_base + 4u;
        uint32_t w1_idx = bit_lo >> 5;
        uint32_t w1_off = bit_lo & 31u;
        uint32_t lo4;
        if (w1_off <= 24u) {
            memcpy(&w0, src + w1_idx * 4, 4);
            lo4 = (w0 >> (24u - w1_off)) & 0xFu;
        } else {
            memcpy(&w0, src + w1_idx * 4, 4);
            memcpy(&w1, src + (w1_idx + 1u) * 4, 4);
            lo4 = ((w0 << (w1_off - 24u)) | (w1 >> (32u - (w1_off - 24u)))) & 0xFu;
        }
        dst[i] = (uint8_t)((hi4 << 4) | lo4);
    }
    return true;
}

// Parse container header from the user window. Copies seek table only.
// On NEED_MORE_DATA / error: leaves decoder unmodified aside from err.
static bool mac_decoder_ensure_ape_parsed(mac_decoder_t* dec, const uint8_t* blob, uint32_t bytes, mac_error_t** err)
{
    if (E_DECODER_STATE_PREPARE < dec->state) return true;
    if (!mac_misc_ape_parse(blob, bytes, &dec->ape_info, err)) return false;

    dec->wave.storage_format.format = MAC_WAVE_TYPE_PCM;
    dec->wave.storage_format.bits_per_sample = MAC_WAVE_16BIT_PER_SAMPLE;// (mac_wave_bits_per_sample_e)bps;
    if (dec->ape_info.bits_per_sample)
        dec->wave.storage_format.bits_per_sample = (mac_wave_bits_per_sample_e)dec->ape_info.bits_per_sample;
    dec->wave.storage_format.channels = dec->ape_info.channels;
    dec->wave.storage_format.block_align = dec->ape_info.channels * (dec->wave.storage_format.bits_per_sample / 8u);
    dec->wave.storage_format.samples_per_sec = dec->ape_info.sample_rate;
    dec->wave.storage_format.avg_bytes_per_sec = dec->ape_info.sample_rate * dec->wave.storage_format.block_align;
    dec->wave.samples_per_block = UINT16_MAX;
    if (UINT16_MAX > dec->ape_info.blocks_per_frame)
        dec->wave.samples_per_block = (uint16_t)dec->ape_info.blocks_per_frame;
    dec->wave.pcm_format = dec->wave.storage_format;
    dec->ape_file_pos = 0;
    dec->ape_frame_idx = 0;
    dec->wave.total_pcm_frames = 0;
    if (1 == dec->ape_info.total_frames) {
        if (dec->ape_info.final_frame_blocks)
            dec->wave.total_pcm_frames = dec->ape_info.final_frame_blocks;
        else
            dec->wave.total_pcm_frames = dec->ape_info.blocks_per_frame;
    }
    else
        dec->wave.total_pcm_frames = (dec->ape_info.total_frames - 1) * dec->ape_info.blocks_per_frame + dec->ape_info.final_frame_blocks;
    uint32_t expect = dec->ape_info.blocks_per_frame * dec->wave.storage_format.block_align + 1024u;
    if (expect > dec->allocated) {
        uint8_t* nb = mac_realloc(dec->buff, expect);
        if (MAC_UNLIKELY(!nb)) {
            mac_ape_info_free(&dec->ape_info);
            mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, false);
        }
        dec->buff = nb;
        dec->allocated = expect;
    }
    return true;
}

// Frame absolute offset/length from seek table (no blob required).
static bool mac_decoder_frame_span(const mac_ape_info_t* info, uint32_t frame_idx, uint32_t* off_out, uint32_t* len_out)
{
    mac_return_val_if_fail(info && info->seek_table64 && frame_idx < info->total_frames, false);
    // if (!info || !info->seek_table64 || frame_idx >= info->total_frames)
    //     return false;
    int64_t end;
    int64_t off = info->seek_table64[frame_idx];
    if (frame_idx + 1u < info->total_frames)
        end = info->seek_table64[frame_idx + 1u];
    else
        end = (int64_t)info->frames_offset + (int64_t)info->frames_bytes;
    if (MAC_UNLIKELY(end <= off || end - off > UINT32_MAX || off < 0))
        return false;
    *off_out = (uint32_t)off;
    *len_out = (uint32_t)(end - off);
    return true;
}

// Number of bytes to skip at the start of a frame's window (= seek_table64[i]
// minus the 4-byte aligned start of frame i's "real" data). This matches
// MAC SDK's `nSeekRemainder = (seek[i] - seek[0]) % 4` semantics and is
// what makes third-party encoders (fooobar2000, etc.) decode correctly.
// Returns 0 when seek_table64 is absent.
static uint32_t mac_decoder_seek_reminder_for(const mac_ape_info_t* info, uint32_t frame_idx)
{
    if (MAC_LIKELY(info && info->seek_table64 && frame_idx < info->total_frames)) {
        int64_t delta = info->seek_table64[frame_idx] - info->seek_table64[0];
        mac_return_val_if_true(delta < 0, 0);
        return (uint32_t)((uint64_t)delta % 4u);
    }
    return 0;
}

#pragma endregion // decoder_container_reader
#pragma region decoder_init
#pragma region decoder_core

typedef enum _mac_decoder_ape_working_rev {
    E_DECODER_APE_WORKING_REV_FAIL,
    E_DECODER_APE_WORKING_REV_BREAK,
    E_DECODER_APE_WORKING_REV_SUCC
} mac_decoder_ape_working_rev_e;

typedef struct _mac_decoder_ape_working_args {
    uint32_t available;
    uint32_t produced;
    uint32_t samples;
    uint32_t offset;
    uint32_t n_skip;
    uint32_t frame_size;
    uint32_t buff_size;
    uint8_t* buff;
    uint8_t* frame;
} mac_decoder_ape_working_args_t;

#define WAVE_FORMAT_IMA_ADPCM 0x0011u

static uint16_t misc_wave_rd_u16_le(const uint8_t* p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t misc_wave_rd_u32_le(const uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t misc_wave_align_u64(uint64_t v, uint64_t a)
{
    return ((v + a - 1) / a) * a;
}

static bool misc_decoder_try_parse_header(const uint8_t* data, uint64_t bytes, wave_info_t* info, mac_error_t** err)
{
    mac_return_error_if_fail(data && info, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(12 > bytes, err, MAC_NEED_MORE_DATA);
    mac_return_error_if_true(memcmp(data, "RIFF", 4) || memcmp(data + 8, "WAVE", 4), err, MAC_ERROR_INVALID_INPUT_FILE);
    memset(info, 0, sizeof(wave_info_t));

    uint64_t pos = 12;
    bool have_fmt = false;
    bool have_data = false;
    bool have_fact = false;
    uint32_t data_chunk_size = 0;

    while (pos + 8 <= bytes) {
        const uint8_t* chunk = data + pos;
        uint32_t chunk_size = misc_wave_rd_u32_le(chunk + 4);
        bool chunk_complete = (pos + 8 + misc_wave_align_u64(chunk_size, 2)) <= bytes;
        /* fmt and fact must fit fully in the buffered bytes; for data we
         * also need the header (pos+8) to be readable, but the body may
         * extend past the buffer — the decoder will read more later. */
        bool is_fmt  = memcmp(chunk, "fmt ", 4) == 0;
        bool is_fact = memcmp(chunk, "fact", 4) == 0;
        bool is_data = memcmp(chunk, "data", 4) == 0;
        if ((is_fmt || is_fact) && !chunk_complete) {
            mac_set_error(err, MAC_NEED_MORE_DATA);
            return false;
        }

        if (is_fmt) {
            mac_return_error_if_true(chunk_size < 20, err, MAC_ERROR_INVALID_INPUT_FILE);
            info->storage_tag = misc_wave_rd_u16_le(chunk + 8);
            info->storage_format.format = MAC_WAVE_TYPE_PCM;
            info->storage_format.channels = misc_wave_rd_u16_le(chunk + 10);
            info->storage_format.samples_per_sec = misc_wave_rd_u32_le(chunk + 12);
            info->storage_format.avg_bytes_per_sec = misc_wave_rd_u32_le(chunk + 16);
            info->storage_format.block_align = misc_wave_rd_u16_le(chunk + 20);
            info->storage_format.bits_per_sample = (mac_wave_bits_per_sample_e)misc_wave_rd_u16_le(chunk + 22);
            info->samples_per_block = misc_wave_rd_u16_le(chunk + 26);
            mac_return_error_if_true(info->storage_tag != WAVE_FORMAT_IMA_ADPCM, err, MAC_ERROR_INVALID_INPUT_FILE);
            info->pcm_format.format = MAC_WAVE_TYPE_PCM;
            info->pcm_format.channels = info->storage_format.channels;
            info->pcm_format.samples_per_sec = info->storage_format.samples_per_sec;
            info->pcm_format.bits_per_sample = MAC_WAVE_16BIT_PER_SAMPLE;
            info->pcm_format.block_align = (uint16_t)(info->pcm_format.channels * 2);
            info->pcm_format.avg_bytes_per_sec = info->pcm_format.samples_per_sec * info->pcm_format.block_align;
            have_fmt = true;
        } else if (is_fact) {
            mac_return_error_if_true(chunk_size < 4, err, MAC_ERROR_INVALID_INPUT_FILE);
            info->total_pcm_frames = misc_wave_rd_u32_le(chunk + 8);
            have_fact = true;
        } else if (is_data) {
            info->data_offset = (uint32_t)(pos + 8);
            data_chunk_size = chunk_size;
            have_data = true;
        }

        if (chunk_complete)
            pos += 8 + misc_wave_align_u64(chunk_size, 2);
        else
            pos = bytes; /* skip the rest of the buffer */
        if (have_fmt && have_data) break;
    }

    mac_return_error_if_true(!have_fmt || !have_data, err, MAC_NEED_MORE_DATA);
    if (!have_fact)
        info->total_pcm_frames = (data_chunk_size / info->storage_format.block_align) * info->samples_per_block;
    return true;
}

// Capture into dec->ape_leftover the nSkip bytes that immediately
// precede file position `next_frame_off` (i.e. the prefix that the
// MAC SDK's `FixupFrame` placed at the end of the previous frame's
// 4-byte-aligned block in the file).
//
// Returns true on success. If the bytes are not yet in this submit's
// window, dec->ape_leftover is cleared and the caller should re-try on
// the next submit. We assume the bytes come before `next_frame_off`.
static void mac_decoder_capture_next_leftover(mac_decoder_t* dec, const uint8_t* win, uint32_t win_len, uint32_t file_pos, uint32_t next_frame_idx)
{
    if (next_frame_idx >= dec->ape_info.total_frames) {
        dec->ape_leftover_bytes = 0;
        return;
    }
    uint32_t nSkip_next = mac_decoder_seek_reminder_for(&dec->ape_info, next_frame_idx);
    if (nSkip_next == 0) {
        dec->ape_leftover_bytes = 0;
        return;
    }
    uint32_t next_off = 0, dummy = 0;
    if (!mac_decoder_frame_span(&dec->ape_info, next_frame_idx, &next_off, &dummy)) {
        dec->ape_leftover_bytes = 0;
        return;
    }
    /* Skip bytes live at file positions [next_off - nSkip_next, next_off). */
    uint32_t hi = next_off;
    uint32_t lo = hi - nSkip_next;
    if (hi > file_pos && lo >= file_pos && hi <= file_pos + win_len) {
        memcpy(dec->ape_leftover, win + (lo - file_pos), nSkip_next);
        dec->ape_leftover_bytes = nSkip_next;
    } else {
        /* Bytes not yet in this submit's window: clear and refill later. */
        dec->ape_leftover_bytes = 0;
    }
}

// Build a self-contained per-frame decode buffer from dec->ape_leftover +
// the current window. On success, sets *out_buf and *out_total (caller
// frees with mac_misc_free). On failure, sets err and leaves *out_buf NULL.
static bool mac_decoder_assemble_frame_buf(const mac_decoder_t* dec, const uint8_t* win, uint32_t file_pos, uint32_t off, uint32_t frame_bytes, uint32_t nSkip, uint8_t** out_buf, uint32_t* out_total, mac_error_t** err)
{
    // *out_buf = NULL;
    // *out_total = 0;
    if (nSkip && dec->ape_leftover_bytes != nSkip) {
        mac_set_error_and_return(err, MAC_ERROR_INVALID_INPUT_FILE, false);
    }
    uint32_t need = nSkip + frame_bytes + 4u;
    uint8_t* buf = (uint8_t*)mac_malloc(need);
    if (!buf) { mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, false); }
    memset(buf, 0, need);
    if (nSkip) memcpy(buf, dec->ape_leftover, nSkip);
    if (off >= file_pos)
        memcpy(buf + nSkip, win + (off - file_pos), frame_bytes);
    *out_buf = buf;
    *out_total = need;
    return true;
}

static mac_decoder_ape_working_rev_e mac_decoder_decode_prepare(mac_decoder_t* dec, const uint8_t* ape, mac_decoder_ape_working_args_t* args, mac_error_t** err) {
    // uint32_t frame_bytes = 0;
    if (MAC_UNLIKELY(!mac_decoder_frame_span(&dec->ape_info, dec->ape_frame_idx, &args->offset, &args->frame_size))) {
        mac_set_error_and_return(err, MAC_ERROR_INVALID_INPUT_FILE, E_DECODER_APE_WORKING_REV_FAIL);
    }
    if (MAC_UNLIKELY(args->offset < dec->ape_file_pos)) {
        mac_set_error_and_return(err, MAC_ERROR_INVALID_INPUT_FILE, E_DECODER_APE_WORKING_REV_FAIL);
    }
    /* Frame starts after current window → need a larger prefix from same base. */
    if (args->offset >= dec->ape_file_pos + args->available)
        return E_DECODER_APE_WORKING_REV_BREAK;
    /* Incomplete frame in window. */
    if ((uint64_t)args->offset + args->frame_size > (uint64_t)dec->ape_file_pos + args->available)
        return E_DECODER_APE_WORKING_REV_BREAK;

    /* Align into a per-frame buffer carrying leftover + frame + trailer. */
    args->n_skip = mac_decoder_seek_reminder_for(&dec->ape_info, dec->ape_frame_idx);
    if (args->n_skip) {
        mac_decoder_assemble_frame_buf(dec, ape, dec->ape_file_pos, args->offset, args->frame_size, args->n_skip, &args->buff, &args->buff_size, err);
        if (MAC_UNLIKELY(!args->buff_size)) {
            mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, E_DECODER_APE_WORKING_REV_FAIL);
        }
    }

    args->frame = args->buff ? args->buff : (uint8_t*)(ape + (args->offset - dec->ape_file_pos));
    args->samples = dec->ape_info.blocks_per_frame;
    if (dec->ape_frame_idx + 1u == dec->ape_info.total_frames && dec->ape_info.final_frame_blocks)
        args->samples = dec->ape_info.final_frame_blocks;
    args->produced = args->samples * dec->wave.pcm_format.block_align;
    if (dec->wave.total_pcm_frames) {
        uint64_t remaining = 0;
        if (dec->wave.total_pcm_frames > dec->frames)
            remaining = dec->wave.total_pcm_frames - dec->frames;
        if (remaining * dec->wave.pcm_format.block_align < args->produced)
            args->produced = (uint32_t)(remaining * dec->wave.pcm_format.block_align);
        if (!args->produced) {
            mac_free(args->buff);
            return E_DECODER_APE_WORKING_REV_BREAK;
        }
        args->samples = args->produced / dec->wave.pcm_format.block_align;
    }
    return E_DECODER_APE_WORKING_REV_SUCC;
}

static mac_decoder_ape_working_rev_e mac_decoder_decode_core(mac_decoder_t* dec, mac_decoder_ape_working_args_t* args, uint16_t level, mac_error_t** err) {
    if (args->produced > dec->allocated) {
        uint8_t* nb = mac_realloc(dec->buff, args->produced + 64u);
        mac_return_error_if_fail(nb, err, MAC_ERROR_INSUFFICIENT_MEMORY);
        dec->buff = nb;
        dec->allocated = args->produced + 64u;
    }
    bool succ;
    if (args->n_skip) {
        succ = mac_frame_decode_skip(args->buff, args->n_skip + args->frame_size, args->n_skip, args->samples, dec->ape_info.channels, level, (int16_t*)dec->buff);
        mac_free(args->buff);
    }
    else
        succ = mac_frame_decode(args->frame, args->frame_size, args->samples, dec->ape_info.channels, level, (int16_t*)dec->buff);

    if (MAC_LIKELY(succ))
        return E_DECODER_APE_WORKING_REV_SUCC;
    mac_set_error_and_return(err, MAC_ERROR_DECODER_FRAME, E_DECODER_APE_WORKING_REV_FAIL);
}

static bool mac_decoder_ape_working_passthrough(mac_decoder_t* dec, const uint8_t* ape, uint32_t* available, uint8_t* output, uint32_t* produced, mac_error_t** err) {
    uint32_t total = 0;
    uint32_t pos = dec->ape_file_pos;
    uint16_t level = dec->ape_info.compression_level;
    if (!level) level = MAC_ENCODE_LEVEL_NORMAL;

    while (dec->ape_frame_idx < dec->ape_info.total_frames) {
        uint32_t n_skip, buff_size, offset;
        uint8_t* buff = NULL;
        mac_decoder_ape_working_args_t args = { *available };
        mac_decoder_ape_working_rev_e rev = mac_decoder_decode_prepare(dec, ape, &args, err);
        if (E_DECODER_APE_WORKING_REV_FAIL == rev) return false;
        if (E_DECODER_APE_WORKING_REV_BREAK == rev) break;
        if (args.produced > produced[0] - total) {
            mac_free(args.buff);
            if (!total) {
                produced[0] = args.produced;
                mac_set_error_and_return(err, MAC_NEED_MORE_SPACE, false);
            }
            break;
        }

        rev = mac_decoder_decode_core(dec, &args, level, err);
        if (E_DECODER_APE_WORKING_REV_FAIL == rev) return false;
        if (E_DECODER_APE_WORKING_REV_BREAK == rev) break;

        memcpy(output + total, dec->buff, args.produced);
        dec->frames += args.samples;
        total += args.produced;
        dec->ape_frame_idx++;

        mac_decoder_capture_next_leftover(dec, ape, available[0], pos, dec->ape_frame_idx);
    }

    /* How far the window base can advance (drop fully finished APE bytes). */
    uint32_t new_pos = pos;
    if (dec->ape_frame_idx >= dec->ape_info.total_frames) {
        /* Frames done: consume whole window (tag/term after APE is caller junk). */
        new_pos = pos + available[0];
    } else {
        uint32_t next_off = 0, dummy = 0;
        if (mac_decoder_frame_span(&dec->ape_info, dec->ape_frame_idx, &next_off, &dummy)
            && next_off >= pos && next_off <= pos + available[0])
            new_pos = next_off;
    }
    available[0] = available[0] - (new_pos - pos);
    produced[0] = total;
    return true;
}

static bool mac_decoder_ape_working_sink(mac_decoder_t* dec, const uint8_t* ape, uint32_t* available, uint32_t* produced, mac_error_t** err) {
    uint32_t total = 0;
    uint32_t pos = dec->ape_file_pos;
    uint16_t level = dec->ape_info.compression_level;
    if (!level) level = MAC_ENCODE_LEVEL_NORMAL;

    while (dec->ape_frame_idx < dec->ape_info.total_frames) {
        uint32_t n_skip, buff_size, offset;
        uint8_t* buff = NULL;
        mac_decoder_ape_working_args_t args = { *available };
        mac_decoder_ape_working_rev_e rev = mac_decoder_decode_prepare(dec, ape, &args, err);
        if (E_DECODER_APE_WORKING_REV_FAIL == rev) return false;
        if (E_DECODER_APE_WORKING_REV_BREAK == rev) break;

        rev = mac_decoder_decode_core(dec, &args, level, err);
        if (E_DECODER_APE_WORKING_REV_FAIL == rev) return false;
        if (E_DECODER_APE_WORKING_REV_BREAK == rev) break;

        if (MAC_UNLIKELY(!c_byte_array_append(dec->sink, dec->buff, args.produced))) {
            mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, false);
        }
        dec->frames += args.samples;
        total += args.produced;
        dec->ape_frame_idx++;

        mac_decoder_capture_next_leftover(dec, ape, *available, pos, dec->ape_frame_idx);
    }

    /* How far the window base can advance (drop fully finished APE bytes). */
    uint32_t new_pos = pos;
    if (dec->ape_frame_idx >= dec->ape_info.total_frames) {
        /* Frames done: consume whole window (tag/term after APE is caller junk). */
        new_pos = pos + *available;
    }
    else {
        uint32_t next_off = 0, dummy = 0;
        if (mac_decoder_frame_span(&dec->ape_info, dec->ape_frame_idx, &next_off, &dummy)
            && next_off >= pos && next_off <= pos + *available)
            new_pos = next_off;
    }
    *available = *available - (new_pos - pos);
    *produced = total;
    return true;
}
/* 解码窗口内的 APE 帧。
 *   ape         : 当前 APE 字节窗口起点
 *   available   : in=窗口字节数；out=窗口中剩余未消费的字节数（caller 用 原大小-available 算已消费）
 *   output      : *output 非 NULL 走直通（写入 caller buffer，写后 *output 保持不变）；
 *                 *output 为 NULL 走 sink 内部缓存（写后 *output 指向 sink 中 PCM 起点）；
 *                 传 NULL 表示完全不关心 PCM 起点
 *   produced    : [sink]产出的 PCM 字节数
 *               : [直通] caller buffer 的最大可写字节数（0 = 无容量，触发 NEED_MORE_SPACE）
 *                 放不下当前帧时：produced_total==0 → false + MAC_NEED_MORE_SPACE，*produced=所需最小容量（输入不动，可扩容重试）；
 *                 已产部分帧 → 停止本轮，返回 true，输入只推进到该帧起点（该帧不消费，可扩容重试）
 * 直通模式下假定 caller buffer 至少能装 1 帧 PCM（内部已按 remaining 总 PCM 限流 want） */
static bool mac_decoder_ape_working(mac_decoder_t* dec, const uint8_t* ape, uint32_t* available, uint8_t* output, uint32_t* produced, mac_error_t** err)
{
    mac_return_val_if_fail(ape && dec->wave.pcm_format.block_align, false);
    /* Ensure dec->ape_leftover matches what we'd need for the first frame
     * in this submit (only relevant after cross-submit streaming). */
    if (dec->ape_frame_idx < dec->ape_info.total_frames) {
        uint32_t want_first_skip = mac_decoder_seek_reminder_for(&dec->ape_info, dec->ape_frame_idx);
        if (dec->ape_leftover_bytes != want_first_skip) {
            mac_decoder_capture_next_leftover(dec, ape, *available, dec->ape_file_pos, dec->ape_frame_idx);
        }
    }

    if (!output)
        return mac_decoder_ape_working_sink(dec, ape, available, produced, err);
    return mac_decoder_ape_working_passthrough(dec, ape, available, output, produced, err);
}


#pragma endregion // decoder_core
#pragma region decoder_submit
#pragma region decoder_submit_push

static bool mac_decoder_submit_done(mac_decoder_t* dec, uint8_t** unused, const uint8_t** pcm, uint32_t* bytes, mac_error_t** err) {
    (void)unused;
    if (bytes) *bytes = dec->sink->len;
    if (pcm) *pcm = dec->sink->data;
    mac_set_error(err, MAC_EOF);
    return false;
}

static void mac_decoder_reset_core(mac_decoder_t* dec)
{
    mac_ape_info_free(&dec->ape_info);
    memset(&dec->ape_info, 0, sizeof(mac_ape_info_t));
    memset(&dec->wave, 0, sizeof(wave_info_t));
    memset(&dec->frames, 0, offsetof(mac_decoder_t, ref) - offsetof(mac_decoder_t, frames));
}

static bool mac_decoder_push_submit_blocks_working(mac_decoder_t* dec, uint8_t** blob, const uint8_t** pcm, uint32_t* bytes, mac_error_t** err) {
    mac_return_error_if_fail(blob && *bytes, err, MAC_ERROR_BAD_PARAMETER);
    uint8_t* base = *blob;
    uint32_t available = *bytes;
    uint32_t produced = 0;
    uint8_t* pcm_out = NULL;
    uint32_t prev = dec->sink->len;
    if (MAC_UNLIKELY(!mac_decoder_ape_working(dec, base, &available, NULL, &produced, err)))
        return false;
    if (MAC_UNLIKELY(!produced && dec->ape_frame_idx < dec->ape_info.total_frames)) {
        /* Incomplete window: do not mutate blob or bytes. */
        mac_set_error_and_return(err, MAC_NEED_MORE_DATA, false);
    }
    /* available 出口是剩余字节数；caller 用 *bytes - available 算已消费 */
    uint32_t consumed = *bytes - available;
    *blob = base + consumed;
    dec->ape_file_pos += consumed;
    *bytes = produced;
    if (pcm) *pcm = dec->sink->data + prev;
    return true;
}

static bool mac_decoder_push_submit_blocks_prepare(mac_decoder_t* dec, uint8_t** blob, const uint8_t** pcm, uint32_t* bytes, mac_error_t** err) {
    mac_return_val_if_true(dec->state, false);
    mac_return_error_if_fail(blob && *bytes, err, MAC_ERROR_BAD_PARAMETER);
    if (mac_decoder_ensure_ape_parsed(dec, *blob, *bytes, err)) {
        dec->state = E_DECODER_STATE_WORKING;
        dec->handle.submit = mac_decoder_push_submit_blocks_working;
        mac_decoder_push_submit_blocks_working(dec, blob, pcm, bytes, err);
        return true;
    }
    return false;
}

/*
 * Compute the byte span required to read the *last* frame.
 * Returns false when the container is not yet fully parsed.
 * Used by finish() to size the zero-padded tail buffer so the last
 * (potentially partially-received) frame is still fully readable.
 */
static bool mac_decoder_last_frame_span(const mac_decoder_t* dec, uint32_t* last_off_out, uint32_t* last_bytes_out)
{
    mac_return_val_if_fail(dec && dec->ape_info.seek_table && dec->ape_info.total_frames, false);
    uint32_t total = dec->ape_info.total_frames;
    /* Compute via frame_span for correctness — this already picks the
       proper sibling-bound or frames_end for the last frame. */
    uint32_t lo = 0, lb = 0;
    if (!mac_decoder_frame_span(&dec->ape_info, total - 1u, &lo, &lb))
        return false;
    if (last_off_out)  *last_off_out  = lo;
    if (last_bytes_out) *last_bytes_out = lb;
    return true;
}

/*
 * Compute the maximum window size the caller MUST make available at
 * `blob` for a `mac_decoder_submit_finish(blob, &remain, ...)` call. We
 * deliberately do not allocate — the contract is that the caller has
 * already done `memset(0, consumed_prefix)` and `memmove(tail_to_base)`
 * (see tools/convert.pull.c). With those done, `blob[0..need-1]` is a
 * zeroed prefix followed by the user's `*bytes` actual bytes; we round
 * `need` up to 4 and to at least one full last frame so the range coder
 * never reads past `*bytes` of meaningful data.
 */
static bool mac_decoder_submit_done_window_size(const mac_decoder_t* dec, uint32_t user_bytes, uint32_t* window_bytes_out, mac_error_t** err)
{
    /* Maximum of last-frame-bytes and user_bytes. Last-frame-bytes is the
       minimum the caller must hold so the trailing frame reads off a
       known boundary. */
    uint32_t last_off = 0, last_bytes = 0;
    mac_return_error_if_fail(mac_decoder_last_frame_span(dec, &last_off, &last_bytes), err, MAC_ERROR_INVALID_OPERATION);

    uint32_t need = last_bytes;
    if (need < user_bytes) need = user_bytes;
    /* +4 trailing word; bit reader padding. Round up to 4. */
    uint32_t win = (need + 4u + 3u) & ~3u;
    *window_bytes_out = win;
    return true;
}

static bool mac_decoder_push_finish(mac_decoder_t* dec, const uint8_t* blob, uint32_t* bytes, uint8_t** output, mac_error_t** err)
{
    mac_return_val_if_true(E_DECODER_STATE_WORKING < dec->state, false);
    if (E_DECODER_STATE_DONE != dec->state && blob && bytes && *bytes) {
        if (!dec->state) {
            if (MAC_UNLIKELY(!mac_decoder_ensure_ape_parsed(dec, blob, *bytes, err)))
                return false;
        }
        uint32_t available = 0;
        if (MAC_UNLIKELY(!mac_decoder_submit_done_window_size(dec, *bytes, &available, err))) {
            if (!dec->sink->len) goto err;
            goto out;
        }
        /* Defensive: if the user's byte count < 1 frame size, we need
         * ceil-frame-size bytes of zero-padded buffer. We never write
         * beyond `*bytes` of real user data; the rest is implicitly zero
         * by caller's prior memset. */
        // uint32_t available = win_bytes;
        uint32_t remain = available;
        uint32_t produced = 0;
        if (MAC_LIKELY(mac_decoder_ape_working(dec, blob, &remain, NULL, &produced, err)))
            dec->ape_file_pos += (available - remain);
        else if (!dec->sink->len) {
err:
            dec->handle.submit = mac_decoder_submit_done;
            dec->state = E_DECODER_STATE_DONE;
            return false;
        }
    }
out:
    if (!output) {
        *bytes = dec->sink->len;
        dec->state = E_DECODER_STATE_DONE;
        dec->handle.submit = mac_decoder_submit_done;
        return true;
    }

    mac_return_error_if_fail(dec->sink->len, err, MAC_ERROR_NO_DATA);

    dec->handle.submit = mac_decoder_push_submit_blocks_prepare;
    *output = c_byte_array_steal(dec->sink, bytes);
    mac_decoder_reset_core(dec);
    return true;
}
#pragma endregion // decoder_submit_push
#pragma region decoder_submit_pull

static uint8_t* mac_decoder_pull_ensure_capacity(mac_decoder_pull_t* pull, uint32_t bytes, mac_error_t** err)
{
    if (pull->alloc < bytes) {
        uint8_t* nb = mac_realloc(pull->buff, bytes);
        if (MAC_UNLIKELY(!nb)) {
            mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, NULL);
        }
        pull->buff = nb;
        pull->alloc = bytes;
    }
    return pull->buff;
}

static bool mac_decoder_pull_submit_blocks_working(mac_decoder_t* dec, uint8_t** unused, const uint8_t** pcm, uint32_t* bytes, mac_error_t** err)
{
    (void)unused;
    mac_return_val_if_true(E_DECODER_STATE_WORKING != dec->state, false);
    mac_decoder_pull_t* pull = dec->pull;
    uint32_t align = dec->wave.pcm_format.block_align;
    uint32_t spb = dec->wave.samples_per_block;
    uint32_t expect = misc_maxu(DEF_DECODE_BUFF_SIZE, spb * align);
    uint32_t need = expect + pull->prev;

    uint8_t* curr = mac_decoder_pull_ensure_capacity(pull, need, err);
    if (MAC_UNLIKELY(!curr)) return false;
    int64_t read = pull->src.read(curr + pull->prev, expect, pull->usd);
    mac_return_error_if_true(read < 0, err, MAC_ERROR_OPERATION_FAILED);
    if (MAC_UNLIKELY(!read)) {
        if (pull->prev) {
            uint32_t produced = pull->prev;
            uint8_t* tail = pull->buff;
            if (mac_decoder_push_submit_blocks_working(dec, &tail, pcm, &produced, err)) {
                pull->prev = 0;
                *bytes = produced;
                return true;
            }
            /* Incomplete last frame (truncated): drop the trailing junk and
             * report EOF; pull_finish/self-decode catch the missing frames. */
            pull->prev = 0;
        }
        dec->state = E_DECODER_STATE_DONE;
        dec->handle.submit = mac_decoder_submit_done;
        return mac_decoder_submit_done(dec, NULL, pcm, bytes, err);
    }
    uint32_t available = (uint32_t)read + pull->prev;
    uint32_t produced = available;
    if (MAC_LIKELY(mac_decoder_push_submit_blocks_working(dec, &curr, pcm, &produced, err))) {
        uint32_t consumed = (uint32_t)(curr - pull->buff);
        pull->prev = misc_clampu(available - consumed, 0, available);
        if (pull->prev)
            memmove(pull->buff, curr, pull->prev);
        *bytes = produced;
        return true;
    }
    /* Decode stopped at a partial frame boundary: keep everything. */
    pull->prev = available;
    *bytes = 0;
    return false;
}

static bool mac_decoder_pull_submit_blocks_prepare(mac_decoder_t* dec, uint8_t** unused, const uint8_t** pcm, uint32_t* bytes, mac_error_t** err)
{
    (void)unused;
    mac_return_val_if_true(dec->state, false);
    mac_decoder_pull_t* pull = dec->pull;
    uint32_t expect = DEF_DECODE_BUFF_SIZE; // misc_maxu(DEF_DECODE_BUFF_SIZE, *bytes);
    if (bytes && *bytes > expect)
        expect = *bytes;
    uint8_t* buff = mac_decoder_pull_ensure_capacity(pull, expect, err);
    if (MAC_UNLIKELY(!buff)) return false;
    int64_t read = pull->src.read(buff, expect, pull->usd);
    uint32_t available = 0, produced = 0;
    mac_error_t* e = NULL;

    while (read > 0) {
        available += (uint32_t)read;
        produced = available;
        uint8_t* curr = buff;
        if (mac_decoder_push_submit_blocks_prepare(dec, &curr, pcm, &produced, &e)) {
            uint32_t consumed = (uint32_t)(curr - pull->buff);
            pull->prev = misc_clampu(available - consumed, 0, available);
            if (pull->prev)
                memmove(pull->buff, curr, pull->prev);
            dec->handle.submit = mac_decoder_pull_submit_blocks_working;
            if (bytes)
                *bytes = produced;
            mac_error_free(e);
            return true;
        }
        if (!e || e->code != MAC_NEED_MORE_DATA) {
            if (e)
                mac_error_propagate(err, e);
            else {
                mac_set_error(err, MAC_ERROR_OPERATION_FAILED);
            }
            return false;
        }
        buff = mac_decoder_pull_ensure_capacity(pull, pull->alloc + expect, err);
        if (MAC_UNLIKELY(!buff))
            return false;
        read = pull->src.read(buff + available, expect, pull->usd);
    }

    mac_error_free(e);
    mac_return_error_if_true(!read, err, MAC_EOF);
    mac_set_error_and_return(err, MAC_ERROR_OPERATION_FAILED, false);
}

static bool mac_decoder_pull_finish(mac_decoder_t* dec, uint32_t* bytes, uint8_t** output, mac_error_t** err)
{
    mac_return_val_if_fail(dec->pull, false);
    /* Drain `pull->src.read()` until EOF (or error), letting the
       decoder consume the new data via `dec->handle.submit`. This is the
       equivalent of "call submit() repeatedly with `blob=NULL` and
       let the library drive the source" in push mode. */
    mac_error_t* e = NULL;
    mac_decoder_pull_t* pull = dec->pull;
    uint32_t expect = DEF_DECODE_BUFF_SIZE;
    if (bytes && *bytes > expect)
        expect = *bytes;
    while (E_DECODER_STATE_DONE != dec->state) {
        if (dec->handle.submit(dec, NULL, NULL, &expect, &e)) {
            if (dec->ape_frame_idx < dec->ape_info.total_frames)
                continue;
            break;
        }
        else if (e && MAC_NEED_MORE_DATA == e->code)
            continue;

        mac_error_propagate(err, e);
        if (!dec->sink->len)
            return false;
        break;
    }
    mac_error_free(e);
    if (!output) {
        *bytes = dec->sink->len;
        dec->state = E_DECODER_STATE_DONE;
        dec->handle.submit = mac_decoder_submit_done;
        return true;
    }

    *output = c_byte_array_steal(dec->sink, bytes);
    dec->handle.submit = mac_decoder_pull_submit_blocks_prepare;
    mac_decoder_reset_core(dec);
    return true;
}

#pragma endregion // decoder_submit_pull
#pragma endregion // decoder_submit
#pragma region decoder_process

/*
 * 无缓存流式解码（process 模式），双格式自动识别：
 *   - 真实 .ape 容器（magic "MAC "/"MACF"）：解析头 + seek table，按帧流式解码（ape_working 直通）；
 *   - APEF 流（magic "APEF"/"APE "，encoder 侧 mac_encoder_process_frames 产物）：8 字节帧头 + 载荷。
 * 调用契约：
 *   - *ape：输入位置，调用后推进到已消费处（不足一帧的余尾保留在 *ape 起点，可追加数据后重试）；
 *   - in_size：从 *ape 起可读字节数；
 *   - pcm：输出缓冲；NULL = 仅解析/查询（不消费输入、不产数据，*out_size 写 0）；
 *   - *out_size：入参 = pcm 容量（字节）；出参 = 本次产出的 PCM 字节数。
 *     容量不足：未产任何字节 → false + MAC_NEED_MORE_SPACE，*out_size = 所需最小容量（输入不动，扩容后重试）；
 *               已产部分帧 → 停止本轮，返回 true（输入只推进到未解码帧起点）。
 *   - 输入不足：未消费且未产出 → false + MAC_NEED_MORE_DATA（*ape 不动，追加数据后重试）。
 *   - 首调用解析容器头并进入 process 态；此后 handle.process 直通（submit/finish 与 process 互斥）。
 *   - 复用：mac_decoder_reset() 回到初始态（PREPARE）后可处理新流。
 *   - 实现拆为 push/pull × prepare/working 四段：prepare 成功解析容器头后置 PROCESS 态并把
 *     handle.process 指向对应 working，后续调用由 process_frames 直接经 handle.process 转发。
 */

/* ===== process 推模式：WORKING 段 =====
 * 前置：state == PROCESS 且 pcm/out_size 有效；*ape/in_size 为待解码窗口。
 * 真实 .ape 走 ape_working（seek table 直通）；APEF 走 8 字节帧头循环。 */
static bool mac_decoder_push_process_frames_working(mac_decoder_t* dec, uint8_t** ape, uint32_t in_size, uint8_t* pcm, uint32_t* out_size, mac_error_t** err)
{
    mac_return_error_if_fail(pcm && out_size, err, MAC_ERROR_BAD_PARAMETER);

    uint8_t* curr = *ape;
    uint32_t available = in_size;
    uint32_t produced = *out_size;
#ifdef _with_apef
    if (dec->ape_info.seek_table) {
        /* ===== 真实 .ape：按 seek table 流式解码 ===== */
#endif
    uint8_t* out = pcm;
    // uint32_t capacity = *out_size;
    if (MAC_UNLIKELY(!mac_decoder_ape_working(dec, curr, &available, out, &produced, err))) {
        /* NEED_MORE_SPACE：*produced = 所需最小容量（输入未动） */
        *out_size = produced;
        return false;
    }
    if (!produced && dec->ape_frame_idx < dec->ape_info.total_frames)
        mac_set_error_and_return(err, MAC_NEED_MORE_DATA, false);
#ifdef _with_apef
    }
    else {
        /* ===== APEF 流：8 字节帧头 + 载荷 ===== */
        const uint32_t pcm_align = dec->wave.pcm_format.block_align;
        mac_return_error_if_true(!pcm_align || !dec->wave.pcm_format.channels, err, MAC_ERROR_INVALID_OPERATION);
        uint32_t capacity = *out_size;
        while (available >= 8u) {
            uint32_t frame_bytes = misc_wave_rd_u32_le(curr + 0);
            uint32_t frame_blocks = misc_wave_rd_u32_le(curr + 4);
            mac_return_error_if_true(!frame_bytes || !frame_blocks, err, MAC_ERROR_INVALID_INPUT_FILE);
            if (available < frame_bytes + 8u)
                break; /* 帧不完整：留待更多输入 */
            uint32_t frame_pcm = frame_blocks * pcm_align;
            if (produced) {
                if (frame_pcm > capacity - produced)
                    break; /* 已产部分帧：停止本轮，可扩容重试 */
            }
            else if (frame_pcm > capacity) {
                *out_size = frame_pcm; /* 首帧放不下：扩容重试 */
                mac_set_error_and_return(err, MAC_NEED_MORE_SPACE, false);
            }
            if (MAC_UNLIKELY(!mac_frame_decode(curr + 8u, frame_bytes, frame_blocks,
                dec->wave.pcm_format.channels, MAC_LEVEL_NORMAL, (int16_t*)(pcm + produced)))) {
                mac_set_error_and_return(err, MAC_ERROR_DECODER_FRAME, false);
            }
            curr += frame_bytes + 8u;
            available -= frame_bytes + 8u;
            produced += frame_pcm;
            dec->frames += frame_blocks;
        }
        if (!(in_size - available) && !produced)
            mac_set_error_and_return(err, MAC_NEED_MORE_DATA, false);
    }
#endif
    uint32_t consumed = in_size - available;
    if (dec->ape_info.seek_table) {
        /* 真实 .ape：ape_working 只推进 available，*ape 起点未动 → 补一次 consumed */
        *ape = curr + consumed;
        dec->ape_file_pos += consumed;
    }
    else
        *ape = curr; /* APEF：循环已直接推进 curr（含帧头）；prepare 已消费 APEF 头 */
    *out_size = produced;
    return true;
}

/* ===== process 推模式：PREPARE 段 =====
 * 首次调用：识别格式并解析容器头。APEF 头即刻消费；真实 .ape 头留在窗口内、不消费。
 * 成功后 state → PROCESS，handle.process → push working；pcm 非空时立即尝试解码
 * （working 只面对载荷：APEF 传 data_offset 之后的窗口，避免头被二次计入消费量）。 */
static bool mac_decoder_push_process_frames_prepare(mac_decoder_t* dec, uint8_t** ape, uint32_t in_size, uint8_t* pcm, uint32_t* out_size, mac_error_t** err)
{
    mac_return_error_if_fail(ape && *ape && in_size, err, MAC_ERROR_BAD_PARAMETER);

    uint8_t* curr = *ape;
    uint32_t available = in_size;
    if (MAC_UNLIKELY(available < 4u))
        mac_set_error_and_return(err, MAC_NEED_MORE_DATA, false);
    if (MAC_UNLIKELY(!memcmp(curr, "APEF", 4) || !memcmp(curr, "APE ", 4))) {
        uint32_t data_offset = 0;
        if (MAC_UNLIKELY(!ape_decoder_try_parse_header(curr, available, &dec->wave, &data_offset, err)))
            return false;
        *ape = curr + data_offset; /* APEF 头即刻消费；查询与解码都只面对载荷 */
        available -= data_offset;
    }
    else {
        if (MAC_UNLIKELY(!mac_decoder_ensure_ape_parsed(dec, curr, available, err)))
            return false;
        *ape = curr; /* 真实 .ape 头留在窗口内、不消费 */
    }

    dec->state = E_DECODER_STATE_PROCESS;
    dec->handle.process = mac_decoder_push_process_frames_working;
    if (!pcm) {
        if (out_size) *out_size = 0;
        return true;
    }
    return mac_decoder_push_process_frames_working(dec, ape, available, pcm, out_size, err);
}

/* ===== process 拉模式：WORKING 段 =====
 * 输入一律从 dec->pull->src 读取（忽略 *ape/in_size），产物写 pcm。
 * pull->prev 语义与 submit 拉模式一致：buff 头部未处理字节数。 */
static bool mac_decoder_pull_process_frames_working(mac_decoder_t* dec, uint8_t** ape, uint32_t in_size, uint8_t* pcm, uint32_t* out_size, mac_error_t** err)
{
    (void)ape;
    (void)in_size;
    mac_return_error_if_fail(pcm && out_size, err, MAC_ERROR_BAD_PARAMETER);
    mac_decoder_pull_t* pull = dec->pull;
    mac_return_error_if_fail(pull, err, MAC_ERROR_OPERATION_FAILED);

    uint32_t capacity = *out_size;
    uint32_t produced = 0;
    const uint32_t align = dec->wave.pcm_format.block_align;
#ifdef _with_apef
    if (dec->ape_info.seek_table) {
        /* ===== 真实 .ape：窗口 = pull->buff，读块 → ape_working 直通 ===== */
#endif
    uint32_t spb = dec->wave.samples_per_block;
    uint32_t expect = misc_maxu(DEF_DECODE_BUFF_SIZE, spb * align);
    while (true) {
        if (dec->ape_frame_idx >= dec->ape_info.total_frames)
            break; /* 所有帧已解码 */
        if (!pull->prev) {
            uint8_t* nb = mac_decoder_pull_ensure_capacity(pull, expect, err);
            if (MAC_UNLIKELY(!nb)) return false;
            int64_t read = pull->src.read(nb, expect, pull->usd);
            mac_return_error_if_true(read < 0, err, MAC_ERROR_OPERATION_FAILED);
            if (MAC_UNLIKELY(!read))
                break; /* 干净 EOF */
            pull->prev = (uint32_t)read;
        }
        uint32_t win = pull->prev;
        uint32_t p2 = capacity - produced;
        uint8_t* out = pcm + produced;
        mac_error_t* e = NULL;
        if (MAC_LIKELY(mac_decoder_ape_working(dec, pull->buff, &win, out, &p2, &e))) {
            produced += p2;
            uint32_t consumed = pull->prev - win;
            if (consumed) {
                dec->ape_file_pos += consumed;
                if (win) memmove(pull->buff, pull->buff + consumed, win);
                pull->prev = win;
            }
            if (dec->ape_frame_idx >= dec->ape_info.total_frames)
                break;
            if (p2)
                continue; /* 有产出：继续解下一帧 */
            /* 无产出：窗口不够下一帧（off 超出窗口），补读 */
        }
        else {
            if (MAC_UNLIKELY(!e))
                mac_set_error_and_return(err, MAC_ERROR_OPERATION_FAILED, false);
            if (MAC_UNLIKELY(MAC_NEED_MORE_DATA != e->code)) {
                if (produced > 0) {
                    /* 已产部分帧：停止本轮，返回 true（输入只推进到未解码帧起点）；
                        * 下一轮以 produced==0 触发 NEED_MORE_SPACE 再扩容。 */
                    mac_error_free(e);
                    break;
                }
                mac_error_propagate(err, e);
                *out_size = produced + p2;
                return false;
            }
            mac_error_free(e);
        }
        /* 补读：追加到窗口尾部 */
        uint8_t* nb = mac_decoder_pull_ensure_capacity(pull, pull->prev + expect, err);
        if (MAC_UNLIKELY(!nb)) return false;
        int64_t read = pull->src.read(nb + pull->prev, expect, pull->usd);
        mac_return_error_if_true(read < 0, err, MAC_ERROR_OPERATION_FAILED);
        if (MAC_UNLIKELY(!read))
            break; /* EOF：剩余半帧/尾帧丢弃（与 pull submit 同语义） */
        pull->prev += (uint32_t)read;
    }
#ifdef _with_apef
    }
    else {
        /* ===== APEF 拉模式：整帧缓冲后解码 ===== */
        mac_return_error_if_true(!align || !dec->wave.pcm_format.channels, err, MAC_ERROR_INVALID_OPERATION);
        for (;;) {
            uint32_t avail = pull->prev;
            uint8_t* curr = pull->buff;
            uint32_t want = 0;
            while (avail >= 8u) {
                uint32_t frame_bytes = misc_wave_rd_u32_le(curr + 0);
                uint32_t frame_blocks = misc_wave_rd_u32_le(curr + 4);
                mac_return_error_if_true(!frame_bytes || !frame_blocks, err, MAC_ERROR_INVALID_INPUT_FILE);
                mac_return_error_if_true(frame_bytes > 0xFFFFF0u, err, MAC_ERROR_INVALID_INPUT_FILE); /* 防超大帧占满内存 */
                if (avail < frame_bytes + 8u) {
                    want = frame_bytes + 8u - avail;
                    break; /* 帧不完整：补读 */
                }
                uint32_t frame_pcm = frame_blocks * align;
                if (produced) {
                    if (frame_pcm > capacity - produced) {
                        if (avail) memmove(pull->buff, curr, avail);
                        pull->prev = avail;
                        goto pull_apef_filled; /* 已产部分帧：停止本轮，可扩容重试 */
                    }
                }
                else if (frame_pcm > capacity) {
                    *out_size = frame_pcm; /* 首帧放不下：扩容重试 */
                    mac_set_error_and_return(err, MAC_NEED_MORE_SPACE, false);
                }
                if (MAC_UNLIKELY(!mac_frame_decode(curr + 8u, frame_bytes, frame_blocks,
                    dec->wave.pcm_format.channels, MAC_LEVEL_NORMAL, (int16_t*)(pcm + produced)))) {
                    mac_set_error_and_return(err, MAC_ERROR_DECODER_FRAME, false);
                }
                curr += frame_bytes + 8u;
                avail -= frame_bytes + 8u;
                produced += frame_pcm;
                dec->frames += frame_blocks;
            }
            if (avail)
                memmove(pull->buff, curr, avail); /* 未处理余尾归位到头部 */
            pull->prev = avail;
            if (want) {
                uint8_t* nb = mac_decoder_pull_ensure_capacity(pull, avail + want, err);
                if (MAC_UNLIKELY(!nb)) return false;
                int64_t read = pull->src.read(nb + avail, want, pull->usd);
                mac_return_error_if_true(read < 0, err, MAC_ERROR_OPERATION_FAILED);
                if (MAC_UNLIKELY(!read))
                    break; /* EOF：截断的尾帧丢弃 */
                pull->prev = avail + (uint32_t)read;
                continue;
            }
            uint8_t* nb = mac_decoder_pull_ensure_capacity(pull, avail + DEF_DECODE_BUFF_SIZE, err);
            if (MAC_UNLIKELY(!nb)) return false;
            int64_t read = pull->src.read(nb + avail, DEF_DECODE_BUFF_SIZE, pull->usd);
            mac_return_error_if_true(read < 0, err, MAC_ERROR_OPERATION_FAILED);
            if (MAC_UNLIKELY(!read))
                break; /* 干净 EOF */
            pull->prev = avail + (uint32_t)read;
        }
    }
pull_apef_filled:
#endif
    *out_size = produced;
    return true;
}

/* ===== process 拉模式：PREPARE 段 =====
 * 忽略 *ape/in_size：从 dec->pull->src 读入足够字节识别格式并解析容器头。
 * 成功后 state → PROCESS，handle.process → pull working。 */
static bool mac_decoder_pull_process_frames_prepare(mac_decoder_t* dec, uint8_t** ape, uint32_t in_size, uint8_t* pcm, uint32_t* out_size, mac_error_t** err)
{
    (void)ape;
    (void)in_size;
    mac_decoder_pull_t* pull = dec->pull;
    mac_return_error_if_fail(pull, err, MAC_ERROR_OPERATION_FAILED);

    while (true) {
        uint8_t* buff = pull->buff;
        uint32_t avail = pull->prev;
        if (avail < 4u) {
            buff = mac_decoder_pull_ensure_capacity(pull, DEF_DECODE_BUFF_SIZE, err);
            if (MAC_UNLIKELY(!buff)) return false;
            int64_t read = pull->src.read(buff + avail, DEF_DECODE_BUFF_SIZE, pull->usd);
            mac_return_error_if_true(read < 0, err, MAC_ERROR_OPERATION_FAILED);
            mac_return_error_if_true(!read && !avail, err, MAC_EOF);
            mac_return_error_if_true(!read, err, MAC_ERROR_INVALID_INPUT_FILE); /* 不足 4 字节魔数 */
            pull->prev = avail + (uint32_t)read;
            continue;
        }
#ifdef _with_apef
        if (MAC_UNLIKELY(!memcmp(buff, "APEF", 4) || !memcmp(buff, "APE ", 4))) {
            mac_error_t* e = NULL;
            uint32_t data_offset = 0;
            if (!ape_decoder_try_parse_header(buff, pull->prev, &dec->wave, &data_offset, &e)) {
                if (!e || MAC_NEED_MORE_DATA != e->code) {
                    if (e) mac_error_propagate(err, e);
                    else mac_set_error(err, MAC_ERROR_OPERATION_FAILED);
                    return false;
                }
                mac_error_free(e);
                e = NULL;
                /* 头不完整：续读 */
                buff = mac_decoder_pull_ensure_capacity(pull, pull->prev + DEF_DECODE_BUFF_SIZE, err);
                if (MAC_UNLIKELY(!buff)) return false;
                int64_t read = pull->src.read(buff + pull->prev, DEF_DECODE_BUFF_SIZE, pull->usd);
                mac_return_error_if_true(read < 0, err, MAC_ERROR_OPERATION_FAILED);
                mac_return_error_if_true(!read, err, MAC_ERROR_INVALID_INPUT_FILE); /* EOF：头不完整 */
                pull->prev += (uint32_t)read;
                continue;
            }
            uint32_t payload = pull->prev - data_offset;
            if (payload) memmove(buff, buff + data_offset, payload);
            pull->prev = payload; /* APEF 头即刻消费 */
            break;
        }
#endif
        /* 真实 .ape：解析头 + seek table（头留在窗口内、不消费） */
        mac_error_t* e = NULL;
        if (!mac_decoder_ensure_ape_parsed(dec, buff, pull->prev, &e)) {
            if (!e || MAC_NEED_MORE_DATA != e->code) {
                if (e) mac_error_propagate(err, e);
                else mac_set_error(err, MAC_ERROR_OPERATION_FAILED);
                return false;
            }
            mac_error_free(e);
            e = NULL;
            /* 头不完整：续读 */
            buff = mac_decoder_pull_ensure_capacity(pull, pull->prev + DEF_DECODE_BUFF_SIZE, err);
            if (MAC_UNLIKELY(!buff)) return false;
            int64_t read = pull->src.read(buff + pull->prev, DEF_DECODE_BUFF_SIZE, pull->usd);
            mac_return_error_if_true(read < 0, err, MAC_ERROR_OPERATION_FAILED);
            mac_return_error_if_true(!read, err, MAC_ERROR_INVALID_INPUT_FILE); /* EOF：头不完整 */
            pull->prev += (uint32_t)read;
            continue;
        }
        break;
    }

    /* 头解析成功：进入 PROCESS，挂上拉模式 working */
    dec->state = E_DECODER_STATE_PROCESS;
    dec->handle.process = mac_decoder_pull_process_frames_working;
    if (pcm && out_size)
        return mac_decoder_pull_process_frames_working(dec, ape, in_size, pcm, out_size, err);
    return true;
}
#pragma endregion // decoder_process
#pragma region decoder_playback

static bool mac_decoder_read_frames_core_s16(mac_decoder_t* dec, int16_t* output, uint64_t* frames, mac_error_t** err);
static bool mac_decoder_read_frames_core_f32(mac_decoder_t* dec, float* output, uint64_t* frames, mac_error_t** err);

static void mac_decoder_playback_destroy(void* usd) {
    mac_decoder_playback_t* pb = (mac_decoder_playback_t*)container_of(usd, mac_decoder_pull_t, usd);
    pb->close(pb->core.usd);
    mac_free(pb->padding);
}

static mac_decoder_playback_t* mac_decoder_playback_of(mac_decoder_t* dec)
{
    return (mac_decoder_playback_t*)dec->pull;
}

/* Upgrade pull → playback（core 为首成员，dec->pull 仍指向同一块）。 */
static bool mac_decoder_playback_prepare(mac_decoder_t* dec, mac_error_t** err)
{
    mac_return_val_if_fail(dec && dec->pull, false);
    if (MAC_LIKELY(!dec->state && mac_decoder_pull_process_frames_prepare(dec, NULL, 0, NULL, NULL, err))) {
        mac_decoder_playback_t* pb = mac_realloc(dec->pull, sizeof(mac_decoder_playback_t));
        pb->close = pb->core.src.close;
        pb->core.src.close = mac_decoder_playback_destroy;
        pb->padding = mac_malloc(DEF_DECODE_BUFF_SIZE);
        pb->alloc = DEF_DECODE_BUFF_SIZE;
        pb->read = 0;
        pb->write = 0;
        // memset((uint8_t*)pb + sizeof(mac_decoder_pull_t), 0, sizeof(mac_decoder_playback_t) - sizeof(mac_decoder_pull_t));
        dec->handle.play.s16 = mac_decoder_read_frames_core_s16;
        dec->handle.play.f32 = mac_decoder_read_frames_core_f32;
        dec->state = E_DECODER_STATE_PLAYBACK;
        dec->pull = &pb->core;
        return true;
    }
    return false;
}

static bool mac_decoder_playback_refill(mac_decoder_t* dec, mac_error_t** err)
{
    mac_print_func();
    mac_return_val_if_true(E_DECODER_STATE_PLAYBACK > dec->state, false);
    mac_decoder_playback_t* pb = (mac_decoder_playback_t*)dec->pull;// mac_decoder_playback_of(dec);
    if (pb->read == pb->write)
        pb->read = pb->write = 0;

    while (true) {
        uint32_t available = misc_maxu(pb->alloc - pb->write, 0);
        if (!available) {
            uint32_t alloc = pb->alloc + DEF_DECODE_BUFF_SIZE;
            uint8_t* nb = mac_realloc(pb->padding, alloc);
            mac_return_error_if_fail(nb, err, MAC_ERROR_INSUFFICIENT_MEMORY);
            pb->padding = nb;
            pb->alloc = alloc;
            continue;
        }
        
        mac_error_t* e = NULL;
        uint32_t produced = available;
        if (MAC_LIKELY(mac_decoder_pull_process_frames_working(dec, NULL, 0, pb->padding + pb->write, &produced, &e))) {
            pb->write += produced;
            return true;
        }
        if (e && MAC_NEED_MORE_SPACE == e->code) {
            uint32_t alloc = misc_maxu(pb->alloc + DEF_DECODE_BUFF_SIZE, produced);
            uint8_t* nb = mac_realloc(pb->padding, alloc);
            mac_return_error_if_fail(nb, err, MAC_ERROR_INSUFFICIENT_MEMORY);
            pb->padding = nb;
            pb->alloc = alloc;
            continue;
        }
        if (e)
            mac_error_propagate(err, e);
        else
            mac_set_error(err, MAC_ERROR_OPERATION_FAILED);
        return false;
    }
}

/* 从 pending 交付至多 want 帧 s16；不改 cursor。返回是否仍可继续（pending 或源未尽）。 */
static bool mac_decoder_playback_deliver_s16(mac_decoder_t* dec, int16_t* output, uint64_t want, uint64_t* got_out, mac_error_t** err)
{
    mac_decoder_playback_t* pb = mac_decoder_playback_of(dec);
    uint32_t ch = dec->wave.pcm_format.channels;
    mac_return_error_if_fail(ch, err, MAC_ERROR_INVALID_OPERATION);
    uint32_t bpf = ch * 2u;
    uint64_t got = 0;

    while (got < want) {
        uint32_t avail = (pb->write - pb->read) / bpf;
        if (avail) {
            uint64_t take = want - got;
            if (take > avail)
                take = avail;
            memcpy(output + got * ch, pb->padding + pb->read, (size_t)take * bpf);
            pb->read += (uint32_t)(take * bpf);
            if (pb->read == pb->write) {
                pb->read =pb->write = 0;
            }
            got += take;
            continue;
        }
        if (MAC_UNLIKELY(!mac_decoder_playback_refill(dec, err))) {
            *got_out = got;
            return got > 0;
        }
        if (pb->read == pb->write)
            break;
    }
    *got_out = got;
    return true;
}

static bool mac_decoder_read_frames_core_s16(mac_decoder_t* dec, int16_t* output, uint64_t* frames, mac_error_t** err)
{
    mac_return_error_if_fail(dec && output && frames && *frames, err, MAC_ERROR_BAD_PARAMETER);
    uint64_t got = 0;
    bool ok = mac_decoder_playback_deliver_s16(dec, output, *frames, &got, err);
    mac_decoder_playback_of(dec)->cursor += got;
    *frames = got;
    return ok;
}

static bool mac_decoder_read_frames_core_f32(mac_decoder_t* dec, float* output, uint64_t* frames, mac_error_t** err)
{
    mac_return_error_if_fail(dec && output && frames && *frames, err, MAC_ERROR_BAD_PARAMETER);
    uint32_t ch = dec->wave.pcm_format.channels;
    mac_return_error_if_fail(ch && ch <= 8u, err, MAC_ERROR_INVALID_OPERATION);

    uint64_t want = *frames;
    uint64_t got = 0;
    int16_t tmp[DEF_DECODE_PLAYBACK_CHUNK_SIZE * 8u];

    while (got < want) {
        uint64_t n = want - got;
        if (n > DEF_DECODE_PLAYBACK_CHUNK_SIZE)
            n = DEF_DECODE_PLAYBACK_CHUNK_SIZE;
        uint64_t nr = 0;
        if (MAC_UNLIKELY(!mac_decoder_playback_deliver_s16(dec, tmp, n, &nr, err))) {
            if (nr)
                mac_misc_wave_s16_to_f32(tmp, output + got * ch, nr, ch);
            got += nr;
            mac_decoder_playback_of(dec)->cursor += got;
            *frames = got;
            return got > 0;
        }
        if (!nr)
            break;
        mac_misc_wave_s16_to_f32(tmp, output + got * ch, nr, ch);
        got += nr;
    }
    mac_decoder_playback_of(dec)->cursor += got;
    *frames = got;
    return true;
}

static uint64_t mac_decoder_seek_legacy(mac_decoder_t* dec, uint64_t frames, mac_error_t** err) {
/* 无 seek table：倒回文件头后线性丢弃（APEF/退化路径） */
    mac_decoder_playback_t* pb = mac_decoder_playback_of(dec);
    if (0 > dec->pull->src.seek(0, MAC_FILE_SEEK_SET, dec->pull->usd)) {
        mac_set_error_and_return(err, MAC_ERROR_OPERATION_FAILED, pb->cursor);
    }
    
    uint64_t prev = pb->cursor;
    pb->cursor = 0;
    // dec->frames = 0;
    dec->ape_file_pos = 0;
    dec->ape_frame_idx = 0;
    if (frames > dec->wave.total_pcm_frames)
        frames = dec->wave.total_pcm_frames;

    /* 丢弃 frames 个 PCM */
    while (pb->cursor < frames) {
        uint64_t need = frames - pb->cursor;
        if (need > DEF_DECODE_PLAYBACK_SEEK_SIZE)
            need = DEF_DECODE_PLAYBACK_SEEK_SIZE;
        /* 用 pending 路径：refill 后推进 r */
        if (!mac_decoder_playback_refill(dec, err))
            break;
        uint32_t ch = dec->wave.pcm_format.channels;
        if (!ch)
            break;
        uint32_t bpf = ch * 2u;
        uint32_t avail = (pb->write - pb->read) / bpf;
        if (!avail)
            break;
        uint32_t take = (uint32_t)need;
        if (take > avail)
            take = avail;
        pb->read += take * bpf;
        if (pb->read == pb->write) {
            pb->read = pb->write = 0;
        }
        pb->cursor += take;
        dec->frames = pb->cursor;
    }
    return prev;
}

static uint64_t mac_decoder_seek_normal(mac_decoder_t* dec, uint64_t frames, mac_error_t** err) {
    mac_decoder_playback_t* pb = mac_decoder_playback_of(dec);
    uint64_t total = dec->wave.total_pcm_frames;
    uint32_t bpf = misc_maxu(dec->ape_info.blocks_per_frame, 1u);
    uint64_t prev = pb->cursor;
    uint32_t ape_idx = 0, skip_pcm = 0;
    if (frames >= total)
        ape_idx = dec->ape_info.total_frames;
    else if (dec->ape_info.total_frames <= 1u)
        skip_pcm = (uint32_t)frames;
    else {
        uint64_t last_start = (uint64_t)(dec->ape_info.total_frames - 1u) * bpf;
        if (frames < last_start) {
            ape_idx = (uint32_t)(frames / bpf);
            skip_pcm = (uint32_t)(frames % bpf);
        }
        else {
            ape_idx = dec->ape_info.total_frames - 1u;
            skip_pcm = (uint32_t)(frames - last_start);
        }
    }

    if (ape_idx >= dec->ape_info.total_frames) {
        /* EOF 位置 */
        uint32_t off = 0, len = 0;
        if (dec->ape_info.total_frames && mac_decoder_frame_span(&dec->ape_info, dec->ape_info.total_frames - 1u, &off, &len)) {
            int64_t end = (int64_t)off + (int64_t)len;
            if (0 > dec->pull->src.seek((uint64_t)end, MAC_FILE_SEEK_SET, dec->pull->usd)) {
                mac_set_error_and_return(err, MAC_ERROR_OPERATION_FAILED, prev);
            }
            dec->ape_file_pos = (uint32_t)end;
        }
        dec->ape_frame_idx = dec->ape_info.total_frames;
        dec->frames = total;
        pb->cursor = total;
        return prev;
    }

    uint32_t off = 0, flen = 0;
    if (MAC_UNLIKELY(!mac_decoder_frame_span(&dec->ape_info, ape_idx, &off, &flen))) {
        mac_set_error(err, MAC_ERROR_INVALID_OPERATION);
        return prev;
    }
    uint32_t n_skip = mac_decoder_seek_reminder_for(&dec->ape_info, ape_idx);
    if (n_skip) {
        if (off < n_skip || dec->pull->src.seek(off - n_skip, MAC_FILE_SEEK_SET, dec->pull->usd) < 0) {
            mac_set_error(err, MAC_ERROR_OPERATION_FAILED);
            return prev;
        }
        int64_t rd = dec->pull->src.read(dec->ape_leftover, n_skip, dec->pull->usd);
        if (rd != (int64_t)n_skip) {
            mac_set_error(err, MAC_ERROR_OPERATION_FAILED);
            return prev;
        }
        dec->ape_leftover_bytes = n_skip;
    }
    if (dec->pull->src.seek(off, MAC_FILE_SEEK_SET, dec->pull->usd) < 0) {
        mac_set_error(err, MAC_ERROR_OPERATION_FAILED);
        return prev;
    }
    dec->ape_file_pos = off;
    dec->ape_frame_idx = ape_idx;
    dec->frames = (uint64_t)ape_idx * bpf;
    if (ape_idx + 1u == dec->ape_info.total_frames && dec->ape_info.total_frames > 1u)
        dec->frames = (uint64_t)(dec->ape_info.total_frames - 1u) * bpf;

    pb->cursor = dec->frames;
    if (skip_pcm) {
        while ((pb->write - pb->read) / (dec->wave.pcm_format.channels * 2u) < skip_pcm) {
            if (!mac_decoder_playback_refill(dec, err))
                break;
            if (pb->read == pb->write)
                break;
        }
        uint32_t ch = dec->wave.pcm_format.channels;
        uint32_t sbpf = ch * 2u;
        uint32_t avail = (pb->write - pb->read) / sbpf;
        uint32_t take = skip_pcm < avail ? skip_pcm : avail;
        pb->read += take * sbpf;
        if (pb->read == pb->write) {
            pb->read = pb->write = 0;
        }
        pb->cursor += take;
        dec->frames = pb->cursor;
    }
    else
        pb->cursor = frames;
    /* 精确对齐目标（若 skip 未凑满则停在可达处） */
    if (pb->cursor >= frames)
        pb->cursor = frames;
    dec->frames = pb->cursor;
    return prev;
}
#pragma endregion // decoder_playback

static void mac_decoder_pull_free(mac_decoder_pull_t* pull)
{
    if (MAC_UNLIKELY(!pull)) return;
    if (pull->src.close)
        pull->src.close(pull->usd);
    mac_free(pull->buff);
    mac_free(pull);
}

static mac_decoder_pull_t* mac_decoder_pull_new(const mac_data_source_t* src, void* usd)
{
    mac_decoder_pull_t* pull = mac_malloc0(sizeof(mac_decoder_pull_t));
    memcpy(&pull->src, src, sizeof(pull->src));
    pull->buff = mac_malloc(DEF_DECODE_BUFF_SIZE);
    pull->alloc = DEF_DECODE_BUFF_SIZE;
    pull->usd = usd;
    return pull;
}

static bool mac_decoder_init_core(mac_decoder_t* dec, mac_error_t** err)
{
    dec->allocated = DEF_DECODE_BUFF_SIZE;
    dec->buff = mac_malloc(dec->allocated);
    mac_return_error_if_fail(dec->buff, err, MAC_ERROR_INSUFFICIENT_MEMORY);

    dec->sink = c_byte_array_new();
    atomic_init(&dec->ref, 1u);
    return true;
}

static mac_decoder_t* mac_decoder_init_push(mac_decoder_t* dec, mac_error_t** err)
{
    if (MAC_UNLIKELY(!dec)) return NULL;
    if (MAC_LIKELY(mac_decoder_init_core(dec, err))) {
        dec->handle.submit = mac_decoder_push_submit_blocks_prepare;
        return dec;
    }
    mac_free(dec);
    return NULL;
}

static mac_decoder_t* mac_decoder_init_pull(mac_decoder_t* dec, const mac_data_source_t* src, void* usd, mac_error_t** err)
{
    if (MAC_UNLIKELY(!dec)) return NULL;
    if (src->open && !src->open(usd)) {
        mac_set_error(err, MAC_ERROR_OPERATION_FAILED);
        goto out;
    }
    if (MAC_LIKELY(mac_decoder_init_core(dec, err))) {
        dec->handle.submit = mac_decoder_pull_submit_blocks_prepare;
        dec->pull = mac_decoder_pull_new(src, usd);
        return dec;
    }
    if (src->close)
        src->close(usd);
out:
    mac_free(dec);
    return NULL;
}

#pragma endregion // decoder_init
#pragma region decoder_convert

static bool mac_decoder_convert_cancelled(mac_decoder_convert_ctx_t* ctx, mac_error_t** err)
{
    return ctx && ctx->cancel && mac_cancellable_set_error_if_cancelled(ctx->cancel, err);
}

static uint64_t mac_decoder_convert_pcm_frames(const mac_ape_info_t* info, uint64_t offset, uint64_t range)
{
    uint64_t end = offset + range;
    if (end > info->total_frames)
        end = info->total_frames;
    if (offset >= end)
        return 0;
    if (end < info->total_frames)
        return (end - offset) * (uint64_t)info->blocks_per_frame;
    uint64_t n = 0;
    if (offset + 1u < info->total_frames)
        n = (info->total_frames - 1u - offset) * (uint64_t)info->blocks_per_frame;
    n += info->final_frame_blocks ? info->final_frame_blocks : info->blocks_per_frame;
    return n;
}

static void* mac_decoder_convert_job(void* args)
{
    mac_decoder_convert_job_t* curr = (mac_decoder_convert_job_t*)args;
    mac_decoder_convert_job_t* child = NULL;
    mac_decoder_convert_ctx_t* ctx = curr->ctx;
    mac_error_t* e = NULL;

    if (mac_decoder_convert_cancelled(ctx, &e)) {
        curr->err = e ? e->code : MAC_ERROR_CANCELLED;
        mac_error_free(e);
        goto join;
    }

    if (curr->idx + 1 < ctx->ncpu && curr->offset + curr->range + ctx->range < ctx->total) {
        child = curr + 1;
        child->ctx = ctx;
        child->offset = curr->offset + curr->range;
        child->range = misc_minu64(ctx->total - child->offset, ctx->range);
        child->idx = ctx->njob++;
        if (pthread_create(&child->th, NULL, mac_decoder_convert_job, child)) {
            curr->range = ctx->total - curr->offset;
            ctx->njob--;
            child = NULL;
        }
    }
    else {
        curr->range = ctx->total - curr->offset;
    }

    uint32_t align = ctx->wave.pcm_format.block_align;
    uint32_t bpf = ctx->ape_info.blocks_per_frame;
    if (MAC_UNLIKELY(!align || !bpf || !ctx->ape || !ctx->pcm || !ctx->ape_info.seek_table64)) {
        curr->err = MAC_ERROR_INVALID_OPERATION;
        goto join;
    }
    if (curr->offset > ctx->total) {
        curr->err = MAC_ERROR_INVALID_OPERATION;
        goto join;
    }
    if (curr->offset + curr->range > ctx->total)
        curr->range = ctx->total - curr->offset;
    uint64_t pcm_frames = mac_decoder_convert_pcm_frames(&ctx->ape_info, curr->offset, curr->range);
    uint64_t pcm_off = curr->offset * (uint64_t)bpf * align;
    uint64_t pcm_bytes_u64 = pcm_frames * (uint64_t)align;
    if (MAC_UNLIKELY(!pcm_frames || pcm_off + pcm_bytes_u64 > ctx->pcm_bytes || pcm_bytes_u64 > UINT32_MAX)) {
        curr->err = MAC_ERROR_OPERATION_FAILED;
        goto join;
    }
    uint32_t pcm_bytes = (uint32_t)pcm_bytes_u64;
    uint8_t* dest = ctx->pcm + pcm_off;

    mac_decoder_t dec = {0};
    dec.wave = ctx->wave;
    dec.ape_info = ctx->ape_info;
    dec.state = E_DECODER_STATE_PROCESS;
    dec.ape_frame_idx = (uint32_t)curr->offset;
    dec.ape_file_pos = 0;
    dec.frames = curr->offset * (uint64_t)bpf;

    uint32_t available = ctx->ape_bytes;
    uint32_t produced = pcm_bytes;
    if (mac_decoder_ape_working(&dec, ctx->ape, &available, dest, &produced, &e) && produced == pcm_bytes) {
        curr->pcm_bytes = produced;
        mac_free(dec.buff);
        goto join;
    }
    if (e) {
        curr->err = e->code;
        mac_error_free(e);
    }
    else
        curr->err = MAC_ERROR_OPERATION_FAILED;
    mac_free(dec.buff);
join:
    if (child)
        pthread_join(child->th, NULL);
    return NULL;
}

static uint8_t* mac_decoder_convert_assemble(mac_decoder_convert_ctx_t* ctx, uint32_t* bytes, mac_error_t** err)
{
    uint8_t* wav = NULL;
    uint64_t got = 0;
    for (uint32_t i = 0; i < ctx->njob; i++) {
        mac_decoder_convert_job_t* job = ctx->jobs + i;
        if (job->err) {
            mac_set_error(err, job->err);
            return NULL;
        }
        if (MAC_UNLIKELY(!job->pcm_bytes)) {
            mac_set_error(err, MAC_ERROR_OPERATION_FAILED);
            return NULL;
        }
        got += job->pcm_bytes;
    }
    if (MAC_UNLIKELY(got != ctx->pcm_bytes)) {
        mac_set_error(err, MAC_ERROR_OPERATION_FAILED);
        return NULL;
    }
    wav = ctx->pcm;
    ctx->pcm = NULL;
    *bytes = ctx->pcm_bytes;
    if (MAC_UNLIKELY(!mac_misc_wave_pcm_header_wrap(&wav, &ctx->wave.pcm_format, bytes, err))) {
        mac_free(wav);
        return NULL;
    }
    return wav;
}

static void mac_decoder_convert_cleanup(mac_decoder_convert_ctx_t* ctx)
{
    if (MAC_UNLIKELY(!ctx)) return;
    mac_free(ctx->jobs);
    ctx->jobs = NULL;
    mac_free(ctx->ape);
    ctx->ape = NULL;
    mac_free(ctx->pcm);
    ctx->pcm = NULL;
    mac_ape_info_free(&ctx->ape_info);
    memset(&ctx->ape_info, 0, sizeof(ctx->ape_info));
    mac_vfs_source_destroy(&ctx->core);
}

#pragma endregion // decoder_convert
#pragma endregion // decoder_private
#pragma region decoder_codec
void MAC_API mac_decoder_free(mac_decoder_t* dec)
{
    if (MAC_UNLIKELY(!dec)) return;
    mac_decoder_pull_free(dec->pull);
    c_byte_array_unref(dec->sink);
    mac_ape_info_free(&dec->ape_info);
    mac_free(dec->buff);
    mac_free(dec);
}

void MAC_API mac_decoder_unref(mac_decoder_t* dec)
{
    if (!dec || 1u < atomic_fetch_sub_explicit(&dec->ref, 1u, memory_order_acq_rel))
        return;
    mac_decoder_free(dec);
}

mac_decoder_t* MAC_API mac_decoder_ref(mac_decoder_t* dec)
{
    mac_return_val_if_fail(dec, NULL);
    atomic_fetch_add_explicit(&dec->ref, 1u, memory_order_relaxed);
    return dec;
}

mac_decoder_t* MAC_API mac_decoder_new_full(const mac_data_source_t* src, void* usd, mac_error_t** err)
{
    if (src) {
        if (MAC_UNLIKELY(!src->read)) {
            mac_set_error(err, MAC_ERROR_BAD_PARAMETER);
            return NULL;
        }
        return mac_decoder_init_pull(mac_malloc0(sizeof(mac_decoder_t)), src, usd, err);
    }
    return mac_decoder_init_push(mac_malloc0(sizeof(mac_decoder_t)), err);
}

mac_decoder_t* MAC_API mac_decoder_new_with_source(const mac_data_source_t* src, void* usd)
{
    return mac_decoder_new_full(src, usd, NULL);
}

mac_decoder_t* MAC_API mac_decoder_new()
{
    return mac_decoder_new_full(NULL, NULL, NULL);
}

uint8_t* MAC_API mac_decoder_convert(const char* pin, mac_cancellable_t* cancellable, uint32_t* bytes, mac_error_t** err)
{
    if (MAC_UNLIKELY(!(pin && bytes))) {
        mac_set_error_and_return(err, MAC_ERROR_BAD_PARAMETER, NULL);
    }
    if (MAC_UNLIKELY(mac_cancellable_set_error_if_cancelled(cancellable, err)))
        return NULL;

    mac_decoder_convert_ctx_t ctx = {
        .njob = 1,
        .cancel = cancellable
    };
    if (MAC_UNLIKELY(!mac_vfs_source_init(&ctx.core, pin))) {
        mac_set_error_and_return(err, MAC_ERROR_INVALID_INPUT_FILE, NULL);
    }

    int64_t sz = ctx.core.core.query(&ctx.core);
    if (sz < 0) {
        ctx.core.core.seek(0, MAC_FILE_SEEK_END, &ctx.core);
        sz = ctx.core.core.seek(0, MAC_FILE_SEEK_SET, &ctx.core);
    }

    if (MAC_UNLIKELY(sz <= 0 || (uint64_t)sz > UINT32_MAX)) {
        mac_decoder_convert_cleanup(&ctx);
        mac_set_error_and_return(err, MAC_ERROR_INVALID_INPUT_FILE, NULL);
    }
    
    ctx.ape_bytes = (uint32_t)sz;
    ctx.ape = mac_malloc(ctx.ape_bytes);
    if (MAC_UNLIKELY(!ctx.ape)) {
        mac_decoder_convert_cleanup(&ctx);
        mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, NULL);
    }
    if (0 > ctx.core.core.seek(0, MAC_FILE_SEEK_SET, &ctx.core)) {
        mac_decoder_convert_cleanup(&ctx);
        mac_set_error_and_return(err, MAC_ERROR_OPERATION_FAILED, NULL);
    }
    int64_t got = ctx.core.core.read(ctx.ape, ctx.ape_bytes, &ctx.core);
    if (got <= 0 || (uint64_t)got > ctx.ape_bytes) {
        mac_decoder_convert_cleanup(&ctx);
        mac_set_error_and_return(err, MAC_ERROR_INVALID_INPUT_FILE, NULL);
    }
    ctx.ape_bytes = (uint32_t)got;

    mac_decoder_t probe = {0};
    if (!mac_decoder_ensure_ape_parsed(&probe, ctx.ape, ctx.ape_bytes, err)) {
        mac_ape_info_free(&probe.ape_info);
        mac_free(probe.buff);
        mac_decoder_convert_cleanup(&ctx);
        return NULL;
    }
    ctx.wave = probe.wave;
    ctx.ape_info = probe.ape_info;
    memset(&probe.ape_info, 0, sizeof(probe.ape_info));
    mac_free(probe.buff);
    if (MAC_UNLIKELY(!ctx.ape_info.total_frames || !ctx.ape_info.blocks_per_frame || !ctx.ape_info.seek_table64
        || !ctx.wave.pcm_format.block_align || !ctx.wave.total_pcm_frames)) {
        mac_decoder_convert_cleanup(&ctx);
        mac_set_error_and_return(err, MAC_ERROR_INVALID_INPUT_FILE, NULL);
    }

    uint32_t align = ctx.wave.pcm_format.block_align;
    uint64_t pcm_bytes_u64 = ctx.wave.total_pcm_frames * (uint64_t)align;
    if (MAC_UNLIKELY(pcm_bytes_u64 > UINT32_MAX)) {
        mac_decoder_convert_cleanup(&ctx);
        mac_set_error_and_return(err, MAC_ERROR_TOO_MUCH_DATA, NULL);
    }
    ctx.pcm_bytes = (uint32_t)pcm_bytes_u64;
    ctx.pcm = mac_malloc(ctx.pcm_bytes);
    if (MAC_UNLIKELY(!ctx.pcm)) {
        mac_decoder_convert_cleanup(&ctx);
        mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, NULL);
    }

    ctx.ncpu = misc_get_cpu_count();
    if (MAC_UNLIKELY(!ctx.ncpu))
        ctx.ncpu = 1;
    ctx.jobs = mac_malloc0(sizeof(mac_decoder_convert_job_t) * ctx.ncpu);
    if (MAC_UNLIKELY(!ctx.jobs)) {
        mac_decoder_convert_cleanup(&ctx);
        mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, NULL);
    }

    ctx.total = ctx.ape_info.total_frames;
    uint32_t bpf = ctx.ape_info.blocks_per_frame;
    uint32_t rate = ctx.wave.pcm_format.samples_per_sec;
    ctx.range = rate ? ((uint64_t)rate * 11u + bpf - 1u) / bpf : 1u;
    if (!ctx.range)
        ctx.range = 1;
    uint64_t even = (ctx.total + ctx.ncpu - 1u) / ctx.ncpu;
    if (even > ctx.range)
        ctx.range = even;
    if (ctx.range > ctx.total)
        ctx.range = ctx.total;
    ctx.jobs->offset = 0;
    ctx.jobs->range = ctx.range;
    ctx.jobs->idx = 0;
    ctx.jobs->ctx = &ctx;
    if (pthread_create(&ctx.jobs->th, NULL, mac_decoder_convert_job, ctx.jobs)) {
        mac_decoder_convert_cleanup(&ctx);
        mac_set_error_and_return(err, MAC_ERROR_OPERATION_FAILED, NULL);
    }
    pthread_join(ctx.jobs->th, NULL);
    uint8_t* wav = mac_decoder_convert_assemble(&ctx, bytes, err);
    mac_decoder_convert_cleanup(&ctx);
    return wav;
}

/*
 * push 提交：
 *   输入: *blob = 当前待解码字节，*bytes = 长度；
 *   输出: *blob = 推进到未消费位置，*bytes = 本次新增 PCM 字节数；pcm -> 新增 PCM 起始位置。
 *
 * 与 encoder 完全镜像：src.read 拉一批送进核心 decode（首次为 prepare，解析 WAV 头后转 working）。
 * 这里与 encoder 不同之处在于 *bytes 既是入参也是出参，所以 read 返回值不再回写 *bytes。
 */
bool MAC_API mac_decoder_submit_frames(mac_decoder_t* dec, uint8_t** blob, const uint8_t** pcm, uint32_t* bytes, mac_error_t** err)
{
    mac_return_error_if_fail(dec && bytes, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(E_DECODER_STATE_WORKING < dec->state, err, MAC_ERROR_INVALID_OPERATION);

    return dec->handle.submit(dec, blob, pcm, bytes, err);
}

bool MAC_API mac_decoder_get_format(mac_decoder_t* dec, mac_wavefmt_t* wfe, mac_error_t** err)
{
    mac_return_error_if_fail(dec && wfe, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_fail(dec->state, err, MAC_ERROR_INVALID_OPERATION);

    memcpy(wfe, &dec->wave.pcm_format, sizeof(mac_wavefmt_t));
    return true;
}

bool MAC_API mac_decoder_get_frames(mac_decoder_t* dec, uint64_t* frames, mac_error_t** err)
{
    mac_return_error_if_fail(dec && frames, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_fail(dec->state, err, MAC_ERROR_INVALID_OPERATION);

    *frames = dec->wave.total_pcm_frames;
    return true;
}

/*
 * 解码收尾：
 *   - 若 blob != NULL && *bytes != 0：把尾段 ADPCM 灌进 decoder（截断块会被 working 跳过）；
 *   - output == NULL：仅查询已产 PCM 字节总数（写回 *bytes），decoder 进入 DONE 状态；
 *   - output != NULL：从 sink 偷出数据交给调用方，输出弱引用 PCM，decoder 重置为 PREPARE。
 * 期间 get_format / get_frames 只在 DONE 态可调（两次 finish 之间），与 encoder 对称。
 */
//
//  推
//  `blob`      [可选] ape 数据。可以是多帧或不足 1 帧的余尾。
//  `bytes`     如果 blob ！= NULL, *bytes 表示 blob 大小。输出：APE 产物大小（与 `output` 配合使用）
//  `output`    为 NULL 时仅查询 APE 体积；非 NULL 时取出 APE 字节流（mac_misc_free 释放）
//  注意：
//  1. 调用此函数后不能再调用 submit 以及带 *blob 参数
//  2. process 模式不可使用
bool MAC_API mac_decoder_submit_finish(mac_decoder_t* dec, const uint8_t* blob, uint32_t* bytes, uint8_t** output, mac_error_t** err)
{
    mac_return_error_if_fail(dec && bytes, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(E_DECODER_STATE_WORKING < dec->state, err, MAC_ERROR_INVALID_OPERATION);
    if (dec->pull)
        return mac_decoder_pull_finish(dec, bytes, output, err);
    return mac_decoder_push_finish(dec, blob, bytes, output, err);

}

/* ===== process 模式：公开入口 =====
 * 仅做参数/状态检查后按模式分派：
 *   - PREPARE（state == 0）→ push/pull prepare（解析容器头，成功后挂上对应 working）；
 *   - PROCESS → dec->handle.process 直通；
 *   - 其他状态（WORKING/DONE）→ INVALID_OPERATION（submit/finish 与 process 互斥）。 */
bool MAC_API mac_decoder_process_frames(mac_decoder_t* dec, uint8_t** ape, uint32_t in_size, uint8_t* pcm, uint32_t* out_size, mac_error_t** err)
{
    mac_return_error_if_fail(dec, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_fail(!pcm || out_size, err, MAC_ERROR_BAD_PARAMETER);

    if (MAC_UNLIKELY(!dec->state)) {
        if (dec->pull)
            return mac_decoder_pull_process_frames_prepare(dec, ape, in_size, pcm, out_size, err);
        return mac_decoder_push_process_frames_prepare(dec, ape, in_size, pcm, out_size, err);
    }
    /* 仅 PROCESS；PLAYBACK/WORKING/DONE 与 process 互斥 */
    mac_return_error_if_true(E_DECODER_STATE_PROCESS != dec->state, err, MAC_ERROR_INVALID_OPERATION);
    return dec->handle.process(dec, ape, in_size, pcm, out_size, err);
}

bool MAC_API mac_decoder_process_finish(mac_decoder_t* dec, uint8_t** ape, uint32_t in_size, uint8_t* pcm, uint32_t* out_size, mac_error_t** err)
{
    mac_return_error_if_fail(dec, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(dec->state && E_DECODER_STATE_PROCESS > dec->state, err, MAC_ERROR_INVALID_OPERATION);

    if (MAC_LIKELY(mac_decoder_process_frames(dec, ape, in_size, pcm, out_size, err))) {
        mac_decoder_reset_core(dec);
        if (dec->pull)
            dec->handle.submit = mac_decoder_pull_submit_blocks_prepare;
        else
            dec->handle.submit = mac_decoder_push_submit_blocks_prepare;
        dec->state = E_DECODER_STATE_PREPARE;
        return true;
    }
    return false;
}
#pragma endregion // decoder_codec
#pragma region decoder_playback

/*
 * 解码出指定 PCM 帧数据（playback 面）。
 * `frames`：in 希望帧数；out 实际帧数（短读/EOF 时 < 请求；0 表示 EOF）。
 * 首次调用：拉模式解析头 → 进入 PLAYBACK，挂上 handle.play.*。
 */
bool MAC_API mac_decoder_read_frames_f32(mac_decoder_t* dec, float* output, uint64_t* frames, mac_error_t** err)
{
    mac_return_error_if_fail(dec && output && frames, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_fail(dec->pull, err, MAC_ERROR_INVALID_OPERATION);
    mac_return_error_if_true(dec->state && E_DECODER_STATE_PLAYBACK > dec->state, err, MAC_ERROR_INVALID_OPERATION);

    if (E_DECODER_STATE_PLAYBACK != dec->state) {
        if (MAC_UNLIKELY(!mac_decoder_playback_prepare(dec, err)))
            return false;
    }
    mac_return_error_if_true(!(*frames), err, MAC_ERROR_BAD_PARAMETER);
    return dec->handle.play.f32(dec, output, frames, err);
}

bool MAC_API mac_decoder_read_frames_s16(mac_decoder_t* dec, int16_t* output, uint64_t* frames, mac_error_t** err)
{
    mac_return_error_if_fail(dec && output && frames, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_fail(dec->pull, err, MAC_ERROR_INVALID_OPERATION);
    mac_return_error_if_true(dec->state && E_DECODER_STATE_PLAYBACK > dec->state, err, MAC_ERROR_INVALID_OPERATION);

    if (E_DECODER_STATE_PLAYBACK != dec->state) {
        if (MAC_UNLIKELY(!mac_decoder_playback_prepare(dec, err)))
            return false;
    }
    mac_return_error_if_true(!(*frames), err, MAC_ERROR_BAD_PARAMETER);
    return dec->handle.play.s16(dec, output, frames, err);
}

uint64_t MAC_API mac_decoder_seek_to_frame(mac_decoder_t* dec, uint64_t frames, mac_error_t** err)
{
    mac_return_error_if_fail(dec && dec->pull, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(dec->state && E_DECODER_STATE_PLAYBACK > dec->state, err, MAC_ERROR_INVALID_OPERATION);
    if (!(dec->state || mac_decoder_playback_prepare(dec, err)))
        return 0;

    mac_decoder_playback_t* pb = mac_decoder_playback_of(dec);
    if (MAC_UNLIKELY(!dec->pull->src.seek)) {
        mac_set_error_and_return(err, MAC_ERROR_INVALID_OPERATION, pb->cursor);
    }

    pb->read = pb->write = 0;
    dec->pull->prev = 0;
    dec->ape_leftover_bytes = 0;
    memset(dec->ape_leftover, 0, sizeof(dec->ape_leftover));
    if (MAC_LIKELY(dec->ape_info.total_frames && dec->ape_info.seek_table64))
        return mac_decoder_seek_normal(dec, frames, err);
    return mac_decoder_seek_legacy(dec, frames, err);

}

uint64_t MAC_API mac_decoder_get_prev_frame(mac_decoder_t* dec, mac_error_t** err)
{
    if (MAC_UNLIKELY(!dec || !dec->pull)) {
        mac_set_error(err, MAC_ERROR_BAD_PARAMETER);
        return 0;
    }
    if (E_DECODER_STATE_PLAYBACK != dec->state) {
        mac_set_error(err, MAC_ERROR_INVALID_OPERATION);
        return 0;
    }
    return mac_decoder_playback_of(dec)->cursor;
}

#pragma endregion decoder_playback
void MAC_API mac_decoder_reset(mac_decoder_t* dec) {
    if (MAC_UNLIKELY(!dec)) return;
    mac_free(c_byte_array_steal(dec->sink, NULL));
    if (dec->pull) {
        if (E_DECODER_STATE_PLAYBACK == dec->state) {
            mac_decoder_playback_t* pb = (mac_decoder_playback_t*)dec->pull;
            pb->cursor = pb->read = pb->write = 0;
        }
        dec->pull->prev = 0;
        dec->handle.submit = mac_decoder_pull_submit_blocks_prepare;
    }
    else
        dec->handle.submit = mac_decoder_push_submit_blocks_prepare;
    mac_decoder_reset_core(dec);
}

#pragma endregion // decoder
