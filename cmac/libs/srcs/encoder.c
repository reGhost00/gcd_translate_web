#include <pthread.h>
#include <stdint.h>
#include <string.h>

#include "adpcm-lib.h"
#include "cmac.h"
#include "cter.h"
#include "inner.h"
#include "misc.h"

#pragma region encoder
#pragma region encoder_private
/* ========================================================================== */
/*  Encoder — data flow & member roles                                        */
/* ========================================================================== */
/*
 *  Two memory models share one core:
 *
 *    push     — caller owns the input PCM buffer; each submit() moves
 *               the caller's pointer past whole APE-frame-sized chunks.
 *    push-pull— caller owns a `mac_data_source_t` whose `read` callback
 *               the library drives to refill an internal `pull->buff`.
 *
 *  Data flow (push):
 *    user PCM buffer  ─submit_frames─▶  *pcm advanced by whole frames
 *                                       (≤ 1 frame leftover stays in
 *                                        caller's buffer, library does
 *                                        NOT retain it)
 *                                     ▶  encoded APE frame bytes
 *                                       appended to `enc->sink`
 *                                     ▶  *bytes = bytes added to sink
 *                                     ▶  *blob  = weak pointer into sink
 *
 *  Data flow (push-pull):
 *    src.read()       ─fill─▶  pull->buff[0..pull->prev + just_read)
 *                       then  `mac_encoder_push_submit_blocks_*`  is
 *                       invoked with curr = pull->buff.
 *                                     ▶  same append/return semantics
 *                                     ▶  leftover < 1 frame is memmoved
 *                                        to pull->buff base
 *
 *  Member roles on `mac_encoder_t`:
 *    cfg           — user-supplied PCM layout (channel, rate, block size,
 *                    samples_per_block) + total_pcm_frames hint.
 *    sink          — APE output staging. Only the WORKING step appends
 *                    encoded frame bytes here. finish() steals it.
 *    ape_builder   — APE container (descriptor + seek table + frame
 *                    data). Initialized in PREPARE, finalized in finish.
 *    ape_stream    — bit-level packer for residual bytes that cross
 *                    frame boundaries (MAC's range-coder FinalBytes
 *                    fix-up). Lives with the builder.
 *    state         — PREPARE (waiting for first input / parsing RIFF
 *                    header), WORKING (encoding frames), DONE (finished).
 *    submit        — current submit dispatch (push_prepare / push_working
 *                    / pull_prepare / pull_working depending on mode +
 *                    state).
 *    pull          — push-pull state: src vtable, internal read buffer
 *                    (`buff`/`alloc`), `prev` = bytes of valid unread
 *                    data at buff[0].
 *
 *  The two `*_prepare2` / `*_working2` functions are the push-pull
 *  entry points; they read from `pull->src.read` into `pull->buff` and
 *  then delegate to `mac_encoder_push_submit_blocks_{prepare,working}`
 *  exactly as a push caller would.
 */

#define mac_return_error_if_fail(expr, err, code) do { if (MAC_UNLIKELY(!(expr))) { mac_error_init((err), MAC_ERROR_DOMAIN_ENCODE, code, __func__); return false; } } while (0)
#define mac_return_error_if_true(expr, err, code) do { if (MAC_UNLIKELY(expr))    { mac_error_init((err), MAC_ERROR_DOMAIN_ENCODE, code, __func__); return false; } } while (0)
#define mac_set_error_and_return(err, code, val)  do { mac_error_init((err), MAC_ERROR_DOMAIN_ENCODE, code, __func__); return (val); } while (0)
#define mac_set_error(err, code)                  do { mac_error_init((err), MAC_ERROR_DOMAIN_ENCODE, code, __func__); } while (0)

#define MAC_ENCODE_DEFAULT_ADPCM_BPS 4u
#define MAC_ENCODE_DEFAULT_SAMPLES_PER_BLOCK 73728u
#define DEF_ENCODE_BUFF_SIZE (1 << 16)
// #define DEF_ENCODE_BUFF_SIZE_FINAL 32768u

typedef enum _mac_encoder_state {
    E_ENCODER_STATE_PREPARE,
    E_ENCODER_STATE_WORKING,
    E_ENCODER_STATE_PROCESS,
    E_ENCODER_STATE_DONE
} mac_encoder_state_e;

// typedef enum _mac_encoder_api_mode {
//     E_ENCODER_API_MODE_NONE,
//     E_ENCODER_API_MODE_BATCH,
//     E_ENCODER_API_MODE_PROCESS
// } mac_encoder_api_mode_e;

typedef struct _mac_encoder_pull {
    mac_data_source_t src;   // user's data source
    uint8_t* buff;           // read staging buffer (caller-side staging only)
    uint32_t alloc;          // buff capacity
    uint32_t prev;           // valid bytes at buff[0..prev)
    void* usd;
} mac_encoder_pull_t;

/* submit/finish 模式与 process 模式共用同一函数指针槽（互斥分派）：
 *  - 编码实例创建/重置后 handle.submit = 对应模式的 prepare（push 或 pull）；
 *  - process 模式首次调用成功后 handle.process 写入对应模式的 working，
 *    与 submit 互斥（状态机 PREPARE→PROCESS 保证）。 */
typedef union _mac_encode_handle {
    typeof(&mac_encoder_submit_frames) submit;
    typeof(&mac_encoder_process_frames) process;
} mac_encode_handle_u;

typedef struct _mac_encoder {
// 以下成员结构兼容 mac_encoder_convert_ctx_t
    mac_encoder_config_t cfg;
    mac_encode_levels_e compression_level;
    mac_encoder_state_e state;
// 兼容结束

    mac_encode_handle_u handle;
    c_byte_array_t*     sink;          // APE product staging
    misc_ape_builder_t* ape_builder;   // built lazily in PREPARE
    mac_frame_stream_t  ape_stream;    // pair with ape_builder
    mac_encoder_pull_t* pull;          // non-NULL iff push-pull

    uint64_t    frames;        // PCM frames encoded
    uint32_t    last_frame_blocks;
    atomic_uint_fast32_t ref;
} mac_encoder_t;

typedef struct _mac_encoder_convert_ctx mac_encoder_convert_ctx_t;

typedef struct _mac_encoder_convert_job {
    mac_encoder_convert_ctx_t* ctx;
    pthread_t th;
    uint8_t* apef;
    uint32_t apef_bytes, idx;
    uint64_t offset, range;
    mac_error_code_e err;
} mac_encoder_convert_job_t;

typedef struct _mac_encoder_convert_ctx {
// 以下成员结构兼容 mac_encoder_t
    mac_encoder_config_t cfg;
    mac_encode_levels_e compression_level;
    uint32_t ncpu;
// 兼容结束 
    uint32_t njob;
    uint32_t offset;
    mac_vfs_source_t core;
    uint8_t* pcm;
    uint64_t total, range;
    mac_cancellable_t* cancel;
    mac_encoder_convert_job_t* jobs;
} mac_encoder_convert_ctx_t;

#pragma region encoder_container_wrapper
/* Encode exactly one APE frame worth of PCM (`pcm_samples` interleaved
 * s16le samples = `pcm_bytes` bytes) and append the resulting frame
 * body to `enc->sink`. The builder is initialized lazily the first
 * time it is called — see `mac_encoder_ensure_ape_builder`. */
static bool mac_encoder_ensure_ape_builder(mac_encoder_t* enc, mac_error_t** err)
{
    if (enc->ape_builder) return true;
    if (!enc->compression_level)
        enc->compression_level = MAC_ENCODE_LEVEL_NORMAL;
    misc_ape_builder_args_t args = {
        .level = enc->compression_level,
        .bits_per_sample = enc->cfg.pcm_format.bits_per_sample,
        .channels = enc->cfg.pcm_format.channels,
        .sample_rate = enc->cfg.pcm_format.samples_per_sec,
        .blocks_per_frame = enc->cfg.samples_per_block
    };

    enc->ape_builder = misc_ape_builder_new(&args);
    mac_return_error_if_fail(enc->ape_builder, err, MAC_ERROR_INSUFFICIENT_MEMORY);

    mac_frame_stream_init(&enc->ape_stream);
    enc->last_frame_blocks = enc->cfg.samples_per_block;
    return true;
}

static bool mac_encoder_append_pcm_frame(mac_encoder_t* enc, const uint8_t* pcm, uint32_t pcm_bytes, uint32_t pcm_samples, mac_error_t** err)
{
    uint8_t* coded = NULL;
    uint32_t coded_bytes = 0;
    uint8_t* pack_buf = NULL;
    uint32_t write_bytes = 0;
    uint32_t leftover;
    uint16_t ch;
    uint16_t level;
    uint32_t sink_prev;

    if (!mac_encoder_ensure_ape_builder(enc, err)) return false;

    ch = enc->cfg.pcm_format.channels;
    level = enc->compression_level ? enc->compression_level : MAC_ENCODE_LEVEL_NORMAL;
    if (!mac_frame_encode((const int16_t*)pcm, pcm_samples, ch, level, &coded, &coded_bytes)) {
        mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, false);
    }

    /* 4-byte-align frame body so FinalBytes stays 0 across frames (no Fixup skew). */
    {
        uint32_t pad = (4u - (coded_bytes & 3u)) & 3u;
        pack_buf = (uint8_t*)mac_malloc(coded_bytes + pad + 8u);
        if (!pack_buf) {
            mac_free(coded);
            mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, false);
        }
        memcpy(pack_buf, coded, coded_bytes);
        if (pad)
            memset(pack_buf + coded_bytes, 0, pad);
        memset(pack_buf + coded_bytes + pad, 0, 8u);
        coded_bytes += pad;
        mac_free(coded);
        coded = NULL;
    }

    leftover = enc->ape_stream.final_bytes;
    if (!mac_frame_stream_pack(&enc->ape_stream, pack_buf, coded_bytes, &write_bytes)) {
        mac_free(pack_buf);
        mac_set_error_and_return(err, MAC_ERROR_OPERATION_FAILED, false);
    }
    if (write_bytes) {
        if (!misc_ape_builder_append_frame(enc->ape_builder, pack_buf, write_bytes)) {
            mac_free(pack_buf);
            mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, false);
        }
        /* Mirror the produced frame body into enc->sink so the legacy
         * `*bytes` / `*blob` outputs in submit_frames expose the
         * freshly appended bytes. The builder remains the source of
         * truth for finalization. */
        sink_prev = enc->sink->len;
        if (!c_byte_array_append(enc->sink, pack_buf, write_bytes)) {
            mac_free(pack_buf);
            mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, false);
        }
        (void)sink_prev;
        if (leftover)
            misc_ape_builder_adjust_last_seek(enc->ape_builder, leftover);
    }
    mac_free(pack_buf);
    enc->last_frame_blocks = pcm_samples;
    misc_ape_builder_set_final_frame_blocks(enc->ape_builder, pcm_samples);
    return true;
}
#pragma endregion // encoder_container_wrapper
#pragma region encoder_init
#pragma region encoder_core
#define WAVE_FORMAT_IMA_ADPCM 0x0011u

typedef struct _mac_pcm_wave_info {
    mac_wavefmt_t fmt;
    uint32_t data_offset;
    uint64_t total_pcm_frames;
    uint16_t storage_tag;
    uint16_t adpcm_block_align;
    uint16_t adpcm_samples_per_block;
    uint8_t  adpcm_bps;
} mac_pcm_wave_info_t;

static bool mac_encoder_init_from_wave(mac_encoder_t* enc, const mac_pcm_wave_info_t* info, mac_error_t** err);

static uint16_t misc_wave_rd_u16_le(const uint8_t* p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t misc_wave_rd_u32_le(const uint8_t* p)
{
    return (uint32_t)(p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
}

static void misc_wave_wr_u32_le(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint64_t misc_wave_align_u64(uint64_t v, uint64_t align)
{
    return (v + align - 1) & ~(align - 1);
}

static bool misc_encoder_try_parse_header(const uint8_t* data, uint64_t bytes, mac_pcm_wave_info_t* info, mac_error_t** err)
{
    mac_return_error_if_fail(data && info, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(bytes < 12, err, MAC_NEED_MORE_DATA);
    mac_return_error_if_true(memcmp(data, "RIFF", 4) || memcmp(data + 8, "WAVE", 4), err, MAC_ERROR_INVALID_INPUT_FILE);

    memset(info, 0, sizeof(*info));
    uint64_t pos = 12;
    bool have_fmt = false;
    bool have_data = false;
    uint32_t data_chunk_size = 0;

    while (pos + 8 <= bytes) {
        const uint8_t* chunk = data + pos;
        uint32_t chunk_size = misc_wave_rd_u32_le(chunk + 4);
        bool chunk_complete = (pos + 8 + misc_wave_align_u64(chunk_size, 2)) <= bytes;
        bool is_fmt = memcmp(chunk, "fmt ", 4) == 0;
        bool is_data = memcmp(chunk, "data", 4) == 0;

        if (is_fmt && !chunk_complete) {
            mac_set_error(err, MAC_NEED_MORE_DATA);
            return false;
        }

        if (is_fmt) {
            uint16_t format_tag;
            mac_return_error_if_true(chunk_size < 16, err, MAC_ERROR_INVALID_INPUT_FILE);

            format_tag = misc_wave_rd_u16_le(chunk + 8);
            mac_return_error_if_true(format_tag != MAC_WAVE_TYPE_PCM, err, MAC_ERROR_INVALID_INPUT_FILE);

            info->fmt.format = MAC_WAVE_TYPE_PCM;
            info->fmt.channels = misc_wave_rd_u16_le(chunk + 10);
            info->fmt.samples_per_sec = misc_wave_rd_u32_le(chunk + 12);
            info->fmt.avg_bytes_per_sec = misc_wave_rd_u32_le(chunk + 16);
            info->fmt.block_align = misc_wave_rd_u16_le(chunk + 20);
            info->fmt.bits_per_sample = (mac_wave_bits_per_sample_e)misc_wave_rd_u16_le(chunk + 22);

            mac_return_error_if_true(!info->fmt.channels || !info->fmt.samples_per_sec, err, MAC_ERROR_INVALID_INPUT_FILE);
            mac_return_error_if_true(info->fmt.bits_per_sample != MAC_WAVE_16BIT_PER_SAMPLE, err, MAC_ERROR_INVALID_INPUT_FILE);

            uint16_t pcm_align = (uint16_t)(info->fmt.channels * sizeof(int16_t));
            uint32_t pcm_rate = info->fmt.samples_per_sec * pcm_align;
            mac_return_error_if_true(info->fmt.block_align != pcm_align, err, MAC_ERROR_INVALID_INPUT_FILE);
            mac_return_error_if_true(info->fmt.avg_bytes_per_sec != pcm_rate, err, MAC_ERROR_INVALID_INPUT_FILE);
            have_fmt = true;
        }
        else if (is_data) {
            info->data_offset = (uint32_t)(pos + 8);
            data_chunk_size = chunk_size;
            have_data = true;
        }

        if (chunk_complete)
            pos += 8 + misc_wave_align_u64(chunk_size, 2);
        else
            pos = bytes;

        if (have_fmt && have_data)
            break;
    }

    mac_return_error_if_true(!have_fmt || !have_data, err, MAC_NEED_MORE_DATA);
    info->total_pcm_frames = data_chunk_size / info->fmt.block_align;
    return true;
}
#pragma endregion encoder_core
#pragma region encoder_submit
#pragma region encoder_submit_push
void MAC_API mac_encoder_reset_core(mac_encoder_t* enc) {
    if (enc->ape_builder) {
        misc_ape_builder_free(enc->ape_builder);
        enc->ape_builder = NULL;
    }

}

/* EOF sentinel used after the source signals no more data.
 * Returns `MAC_EOF` to caller and keeps the existing sink intact. */
static bool mac_encoder_submit_done(mac_encoder_t* enc, uint8_t** unused1, const uint8_t** blob, uint32_t* bytes, mac_error_t** err) {
    (void)unused1;
    if (bytes) *bytes = enc->sink->len;
    if (blob) *blob = enc->sink->data;
    mac_set_error(err, MAC_EOF);
    return false;
}

/* Single source of truth for APE frame production.
 *   - `*pcm`     in:  pointer to a contiguous PCM window;
 *                 out: advanced by `blocks * frame_bytes` (the caller
 *                      keeps ownership of the leftover < 1 frame).
 *   - `*bytes`   in:  PCM byte count; out: APE bytes appended to
 *                      `enc->sink` by this call (i.e. the per-call
 *                      `*bytes`/`*blob` outputs the legacy API exposed).
 *   - `*blob`    out: weak pointer into `enc->sink` at this call's
 *                      new bytes (NULL if 0 bytes produced).
 *
 * Trailing < 1 frame PCM stays in the caller's buffer; we do not
 * copy it anywhere. Library does NOT retain any user pointer.
 *
 * Only this function appends to `enc->sink` and advances
 * `enc->frames`. */
static bool mac_encoder_push_submit_blocks_working(mac_encoder_t* enc, uint8_t** pcm, const uint8_t** blob, uint32_t* bytes, mac_error_t** err) {
    mac_return_val_if_true(!enc->state || E_ENCODER_STATE_WORKING < enc->state, false);
    mac_return_error_if_fail(pcm && *bytes, err, MAC_ERROR_BAD_PARAMETER);
    uint32_t align = enc->cfg.pcm_format.block_align;
    if (MAC_UNLIKELY(!align))
        align = (uint32_t)enc->cfg.pcm_format.channels * sizeof(int16_t);
    uint32_t spb = enc->cfg.samples_per_block;
    mac_return_error_if_fail(align && spb, err, MAC_ERROR_INVALID_OPERATION);
    uint32_t available = *bytes / align;
    uint32_t blocks = available / spb;
    mac_return_error_if_true(!blocks, err, MAC_NEED_MORE_DATA);
    uint32_t sink_prev = enc->sink->len;
    uint8_t* curr = *pcm;
    uint32_t frame_bytes = spb * align;
    for (uint32_t i = 0; i < blocks; i++) {
        if (MAC_UNLIKELY(!mac_encoder_append_pcm_frame(enc, curr, frame_bytes, spb, err))) {
            return false;
        }
        enc->frames += spb;
        curr += frame_bytes;
    }
    if (blob) *blob = enc->sink->data + sink_prev;
    *pcm = curr;
    *bytes = enc->sink->len - sink_prev;
    // if (blob) *blob = *bytes ? (enc->sink->data + sink_prev) : NULL;
    return true;
}

/* Parse the WAV header at the front of `*pcm` to populate
 * `enc->cfg.pcm_format`. On success transition to WORKING and feed the
 * post-header PCM body through the WORKING step. Caller still owns the
 * buffer; the < 1 frame leftover (if any) is left in place — its
 * location is `*pcm + (advancement by WORKING)`. */
static bool mac_encoder_push_submit_blocks_prepare(mac_encoder_t* enc, uint8_t** pcm, const uint8_t** blob, uint32_t* bytes, mac_error_t** err)
{
    mac_return_val_if_true(enc->state, false);
    mac_return_error_if_fail(pcm && *bytes, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(12 > *bytes, err, MAC_NEED_MORE_DATA);
    mac_pcm_wave_info_t info = {0};
    if (MAC_UNLIKELY(!misc_encoder_try_parse_header(*pcm, *bytes, &info, err))) return false;
    if (MAC_UNLIKELY(!mac_encoder_init_from_wave(enc, &info, err))) return false;
    uint32_t produced = 0;
    uint8_t* curr = *pcm + info.data_offset;
    enc->state = E_ENCODER_STATE_WORKING;
    enc->handle.submit = mac_encoder_push_submit_blocks_working;
    if (info.data_offset < *bytes) {
        uint32_t available = *bytes - info.data_offset;
        if (mac_encoder_push_submit_blocks_working(enc, &curr, blob, &available, NULL)) {
            produced = available;
        }   
    }
    *pcm = curr;
    *bytes = produced;
    return true;
}

static bool mac_encoder_push_finish(mac_encoder_t* enc, const uint8_t* blob, uint32_t* bytes, uint8_t** output, mac_error_t** err) {
    /* If the user is feeding a final PCM chunk in `blob`, push it
     * through the same prepare/working pipeline. When the encoder is
     * still in PREPARE the blob is treated as a WAV (header + body).
     *
     * `push_working` rejects inputs smaller than a single APE frame
     * with `MAC_NEED_MORE_DATA`; finish must never surface that to
     * the caller. Any whole APE frames are first routed through the
     * normal WORKING path; the remaining < 1 frame tail is then
     * emitted as a short final APE frame whose real sample count is
     * recorded in `nFinalFrameBlocks`. */
    mac_return_val_if_true(E_ENCODER_STATE_PROCESS == enc->state, false);
    if (E_ENCODER_STATE_DONE != enc->state && blob && bytes && *bytes) {
        uint8_t* curr = (uint8_t*)blob;
        uint32_t available = *bytes;
        if (!enc->state) {
            mac_pcm_wave_info_t info = {0};
            if (MAC_UNLIKELY(!misc_encoder_try_parse_header(curr, available, &info, err)))
                return false;
            if (MAC_UNLIKELY(!mac_encoder_init_from_wave(enc, &info, err)))
                return false;
            curr = (uint8_t*)blob + info.data_offset;
            available = *bytes - info.data_offset;
        }

        uint32_t align = enc->cfg.pcm_format.block_align;
        if (MAC_UNLIKELY(!align))
            align = (uint32_t)enc->cfg.pcm_format.channels * sizeof(int16_t);
        uint32_t spb = enc->cfg.samples_per_block;
        mac_return_error_if_fail(align && spb, err, MAC_ERROR_INVALID_OPERATION);

        uint32_t remain = available;
        if (available >= spb * align) {
            uint8_t* prev = curr;
            enc->state = E_ENCODER_STATE_WORKING;
            if (MAC_UNLIKELY(!mac_encoder_push_submit_blocks_working(enc, &curr, NULL, &available, err))) {
                return false;
            }
            remain = misc_clampu(remain - (uint32_t)(curr - prev), 0, remain);
        }

        uint32_t blocks = remain / align;
        if (blocks) {
            if (MAC_UNLIKELY(!mac_encoder_append_pcm_frame(enc, curr, blocks * align, blocks, err)))
                return false;
            enc->frames += blocks;

        }
        if (MAC_LIKELY(enc->ape_builder)) {
            uint32_t bpf = enc->cfg.samples_per_block ? enc->cfg.samples_per_block : 1u;
            uint32_t final_blocks = enc->last_frame_blocks ? enc->last_frame_blocks : bpf;
            if (enc->cfg.total_pcm_frames) {
                uint32_t rem = (uint32_t)(enc->cfg.total_pcm_frames % bpf);
                final_blocks = rem ? rem : bpf;
            }
            uint8_t fw[4];
            misc_ape_builder_set_final_frame_blocks(enc->ape_builder, final_blocks);
            mac_frame_stream_finish_word(&enc->ape_stream, fw);
            mac_return_error_if_fail(misc_ape_builder_append_raw(enc->ape_builder, fw, 4u), err, MAC_ERROR_INSUFFICIENT_MEMORY);
        }

    }

    if (!output) {
        if (MAC_LIKELY(enc->ape_builder)) {
            // We can't know the exact size without finalizing (MD5 +
            // offset patching). Report the frames-bytes sum as a lower
            // bound; the APE_DESCRIPTOR (52) + APE_HEADER (24) +
            // SEEK TABLE (total_frames*4) prefix is added at finalize.
            uint32_t prefix = 52 + 24 + misc_ape_builder_frame_count(enc->ape_builder) * 4u;
            *bytes = prefix + misc_ape_builder_frames_bytes(enc->ape_builder);
        }
        else
            *bytes = enc->sink->len;
        enc->state = E_ENCODER_STATE_DONE;
        enc->handle.submit = mac_encoder_submit_done;
        return true;
    }

    bool rev = false;
    if (MAC_UNLIKELY(!enc->ape_builder)) {
        // Edge case: finish was called with no frames encoded
        mac_free(c_byte_array_steal(enc->sink, NULL));
        mac_set_error(err, MAC_ERROR_NO_DATA);
        goto out;
    }

    if (MAC_UNLIKELY(!misc_ape_builder_finalize(enc->ape_builder, NULL, 0, NULL, 0))) {
        mac_set_error(err, MAC_ERROR_INSUFFICIENT_MEMORY);
        goto out;
    }
    if (MAC_UNLIKELY(!misc_ape_builder_take(enc->ape_builder, output, bytes))) {
        mac_set_error(err, MAC_ERROR_OPERATION_FAILED);
        goto out;
    }
    misc_ape_builder_free(enc->ape_builder);
    enc->ape_builder = NULL;
    rev = true;
out:
    enc->handle.submit = mac_encoder_push_submit_blocks_prepare;
    enc->state = E_ENCODER_STATE_PREPARE;
    enc->frames = 0;
    return rev;
}

#pragma endregion // encoder_submit_push
#pragma region encoder_submit_pull

/* Push-pull state machine — every entry point mirrors its push
 * counterpart but starts with a `pull->src.read` into `pull->buff`
 * and ends with `pull->prev` reflecting any < 1-frame leftover
 * compacted to buff[0..prev). */

 static void* mac_encoder_pull_ensure_capacity(mac_encoder_pull_t* pull, uint32_t bytes, mac_error_t** err) {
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

/* Refill the staging buffer so that `available = *bytes + pull->prev`
 * bytes are valid; then forward to `push_working`. *bytes is the read
 * hint — we always request at least one full APE frame worth of
 * bytes so `push_working` can encode at least one block on a single
 * read (otherwise the small DEF_ENCODE_BUFF_SIZE hint is far smaller
 * than a frame and the inner WORKING path would refuse the input
 * with `MAC_NEED_MORE_DATA`). */
static bool mac_encoder_pull_submit_blocks_working(mac_encoder_t* enc, uint8_t** unused, const uint8_t** blob, uint32_t* bytes, mac_error_t** err) {
    (void)unused;
    mac_encoder_pull_t* pull = enc->pull;
    uint32_t align = enc->cfg.pcm_format.block_align;
    uint32_t spb = enc->cfg.samples_per_block;
    uint32_t expect = misc_maxu(DEF_ENCODE_BUFF_SIZE, spb * align);
    uint8_t* curr = mac_encoder_pull_ensure_capacity(pull, expect + pull->prev, err);
    if (MAC_UNLIKELY(!curr)) return false;
    int64_t read = pull->src.read(curr + pull->prev, expect, pull->usd);
    mac_return_error_if_true(read < 0, err, MAC_ERROR_OPERATION_FAILED);
    if (MAC_UNLIKELY(!read)) {
        enc->state = E_ENCODER_STATE_DONE;
        enc->handle.submit = mac_encoder_submit_done;
        return mac_encoder_submit_done(enc, NULL, blob, bytes, err);
    }
    uint32_t available = (uint32_t)read + pull->prev;
    uint32_t produced = available;
    if (MAC_UNLIKELY(!mac_encoder_push_submit_blocks_working(enc, &curr, blob, &produced, err))) {
        pull->prev = available;
        *bytes = 0;
        return false;
    }
    uint32_t consumed = (uint32_t)(curr - pull->buff);
    pull->prev = available - consumed;
    if (pull->prev)
        memmove(pull->buff, curr, pull->prev);
    *bytes = produced;
    return true;
}

/* Same as push_prepare, but the input bytes come from the source. The
 * loop keeps reading until PREPARE succeeds — push-pull does not
 * surface `MAC_NEED_MORE_DATA` because the source is caller-owned. */
static bool mac_encoder_pull_submit_blocks_prepare(mac_encoder_t* enc, uint8_t** unused, const uint8_t** blob, uint32_t* bytes, mac_error_t** err) {
    (void)unused;
    mac_encoder_pull_t* pull = enc->pull;
    uint32_t expect = misc_maxu(DEF_ENCODE_BUFF_SIZE, *bytes);
    uint8_t* buff = mac_encoder_pull_ensure_capacity(pull, expect, err);
    if (MAC_UNLIKELY(!buff)) return false;
    int64_t read = pull->src.read(buff, expect, pull->usd);
    uint32_t available = 0, produced = 0;
    mac_error_t* e = NULL;
    while (read > 0) {
        available += (uint32_t)read;
        produced = available;
        uint8_t* curr = buff;
        if (!mac_encoder_push_submit_blocks_prepare(enc, &curr, blob, &produced, &e)) {
            if (!e || e->code != MAC_NEED_MORE_DATA) {
                mac_error_propagate(err, e);
                return false;
            }
            buff = mac_encoder_pull_ensure_capacity(pull, pull->alloc + expect, err);
            if (MAC_UNLIKELY(!buff)) {
                mac_error_free(e);
                return false;
            }
            read = pull->src.read(buff + available, expect, pull->usd);
            continue;
        }
        uint32_t consumed = (uint32_t)(curr - pull->buff);
        pull->prev = misc_clampu(available - consumed, 0, available);
        if (pull->prev)
            memmove(pull->buff, curr, pull->prev);
        enc->handle.submit = mac_encoder_pull_submit_blocks_working;
        *bytes = produced;
        mac_error_free(e);
        return true;
    }
    mac_error_free(e);
    mac_return_error_if_true(!read, err, MAC_EOF);
    mac_set_error_and_return(err, MAC_ERROR_OPERATION_FAILED, false);
}

/* Push-pull finish: drive submit until DONE, then finalize any
 * compacted < 1 frame tail still parked in pull->buff. */
static bool mac_encoder_pull_finish(mac_encoder_t* enc, uint32_t* bytes, uint8_t** output, mac_error_t** err) {
    mac_return_val_if_fail(enc->pull, false);
    mac_error_t* e = NULL;
    uint32_t expect = *bytes;
    while (E_ENCODER_STATE_DONE != enc->state) {
        if (enc->handle.submit(enc, NULL, NULL, &expect, &e))
            continue;
        if (e && MAC_NEED_MORE_DATA == e->code) {
            mac_error_free(e);
            e = NULL;
            continue;
        }

        mac_error_propagate(err, e);
        e = NULL;
        if (!enc->sink->len)
            return false;
        break;
    }

    bool rev;
    if (enc->pull && enc->pull->prev) {
        uint32_t remain = enc->pull->prev;
        enc->state = E_ENCODER_STATE_WORKING;
        rev = mac_encoder_push_finish(enc, enc->pull->buff, &remain, output, err);
        if (rev) {
            *bytes = remain;
            enc->pull->prev = 0;
        }
    }
    else {
        rev = mac_encoder_push_finish(enc, NULL, bytes, output, err);
    }
    if (rev && output && enc->pull) {
        enc->handle.submit = mac_encoder_pull_submit_blocks_prepare;
        enc->state = E_ENCODER_STATE_PREPARE;
        enc->pull->prev = 0;
    }
    mac_error_free(e);
    return rev;
}

static void mac_encoder_pull_free(mac_encoder_pull_t* pull) {
    if (MAC_UNLIKELY(!pull)) return;
    if (pull->src.close) pull->src.close(pull->usd);
    mac_free(pull->buff);
    mac_free(pull);
}

static mac_encoder_pull_t* mac_encoder_pull_new(const mac_data_source_t* src, void* usd) {
    mac_encoder_pull_t* pull = mac_malloc0(sizeof(mac_encoder_pull_t));
    pull->buff = mac_malloc(DEF_ENCODE_BUFF_SIZE);
    pull->alloc = DEF_ENCODE_BUFF_SIZE;
    pull->usd = usd;
    if (src) memcpy(&pull->src, src, sizeof(mac_data_source_t));
    return pull;
}

#pragma endregion // encoder_submit_pull
#pragma endregion // encoder_submit
#pragma region encoder_process

static bool mac_encoder_append_raw_frame(misc_ape_builder_t* builder, mac_frame_stream_t* stream, const uint8_t* coded, uint32_t coded_bytes, mac_error_t** err)
{
    uint32_t pad = (4u - (coded_bytes & 3u)) & 3u;
    uint64_t need = (uint64_t)coded_bytes + pad + 8u;
    mac_return_error_if_true(need > UINT32_MAX, err, MAC_ERROR_TOO_MUCH_DATA);
    uint8_t* pack_buf = mac_malloc((uint32_t)need);
    mac_return_error_if_fail(pack_buf, err, MAC_ERROR_INSUFFICIENT_MEMORY);
    memcpy(pack_buf, coded, coded_bytes);
    memset(pack_buf + coded_bytes, 0, pad + 8u);
    uint32_t leftover = stream->final_bytes;
    uint32_t write_bytes = 0;
    if (MAC_UNLIKELY(!mac_frame_stream_pack(stream, pack_buf, coded_bytes + pad, &write_bytes))) {
        mac_free(pack_buf);
        mac_set_error_and_return(err, MAC_ERROR_OPERATION_FAILED, false);
    }
    bool succ = write_bytes && misc_ape_builder_append_frame(builder, pack_buf, write_bytes);
    mac_free(pack_buf);
    if (MAC_UNLIKELY(!succ))
        mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, false);
    if (leftover && MAC_UNLIKELY(!misc_ape_builder_adjust_last_seek(builder, leftover)))
        mac_set_error_and_return(err, MAC_ERROR_OPERATION_FAILED, false);
    return true;
}

static bool mac_encoder_process_emit_global_header(mac_encoder_t* enc, uint8_t* ape, uint32_t* written, mac_error_t** err)
{
    mac_return_error_if_fail(enc && ape && written, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(!enc->cfg.pcm_format.channels
        || !enc->cfg.pcm_format.samples_per_sec
        || !enc->cfg.pcm_format.block_align
        || !enc->cfg.samples_per_block, err, MAC_ERROR_INVALID_OPERATION);
    memcpy(ape, "APEF", 4);
    misc_wave_wr_u32_le(ape + 4, enc->cfg.pcm_format.channels);
    misc_wave_wr_u32_le(ape + 8, enc->cfg.pcm_format.samples_per_sec);
    misc_wave_wr_u32_le(ape + 12, enc->cfg.pcm_format.block_align);
    misc_wave_wr_u32_le(ape + 16, enc->cfg.samples_per_block);
    *written = 20u;
    return true;
}

static bool mac_encoder_process_emit_frame(mac_encoder_t* enc, const uint8_t* pcm, uint32_t samples, uint8_t* ape, uint32_t* written, mac_error_t** err)
{
    mac_return_error_if_fail(enc && pcm && ape && written && samples, err, MAC_ERROR_BAD_PARAMETER);
    uint8_t* frame = NULL;
    uint32_t frame_bytes = 0;
    mac_encode_levels_e level = enc->compression_level ? enc->compression_level : MAC_ENCODE_LEVEL_HIGH;
    if (MAC_UNLIKELY(!mac_frame_encode((const int16_t*)pcm, samples, enc->cfg.pcm_format.channels, level, &frame, &frame_bytes))) {
        mac_set_error_and_return(err, MAC_ERROR_ENCODER_FRAME, false);
    }
    misc_wave_wr_u32_le(ape + 0, frame_bytes);
    misc_wave_wr_u32_le(ape + 4, samples);
    memcpy(ape + 8, frame, frame_bytes);
    *written = frame_bytes + 8u;
    mac_free(frame);
    return true;
}

/* ===== process 推模式：WORKING 段 =====
 * 前置：state == PROCESS 且 *ape/out_size 有效。 */
static bool mac_encoder_push_process_frames_working(mac_encoder_t* enc, uint8_t** pcm, uint8_t** ape, uint32_t* bytes, mac_error_t** err)
{
    uint8_t* curr = *pcm;
    uint32_t available = *bytes;
    uint8_t* out = *ape;
    uint32_t produced = 0;
    uint32_t align = enc->cfg.pcm_format.block_align;
    uint32_t spb = enc->cfg.samples_per_block;
    if (available < align) {
        *pcm = curr;
        *bytes = 0;
        mac_set_error_and_return(err, MAC_NEED_MORE_DATA, false);
    }
    while (available >= align) {
        uint32_t samples = available / align;
        if (samples > spb)
            samples = spb;
        uint32_t frame_bytes = 0;
        if (MAC_UNLIKELY(!mac_encoder_process_emit_frame(enc, curr, samples, out + produced, &frame_bytes, err)))
            return false;
        curr += samples * align;
        available -= samples * align;
        produced += frame_bytes;
        enc->frames += samples;
    }
    *pcm = curr;
    *bytes = produced;
    return true;
}

/* ===== process 推模式：PREPARE 段 =====
 * 首次调用：识别格式（自动解析 WAV 头 或 跳过 APEF 头；已 config 则直接 working）。
 * 成功后 state → PROCESS，handle.process → push working。 */
static bool mac_encoder_push_process_frames_prepare(mac_encoder_t* enc, uint8_t** pcm, uint8_t** ape, uint32_t* bytes, mac_error_t** err)
{
    mac_return_error_if_fail(pcm && *pcm && ape && *ape && bytes && *bytes, err, MAC_ERROR_BAD_PARAMETER);

    uint8_t* curr = *pcm;
    uint32_t available = *bytes;
    if (E_ENCODER_STATE_PREPARE == enc->state) {
        mac_pcm_wave_info_t info = {0};
        if (MAC_UNLIKELY(!misc_encoder_try_parse_header(curr, available, &info, err)))
            return false;
        if (MAC_UNLIKELY(!mac_encoder_init_from_wave(enc, &info, err)))
            return false;
        curr += info.data_offset;
        available -= info.data_offset;
    }
    else if (E_ENCODER_STATE_WORKING != enc->state)
        mac_set_error_and_return(err, MAC_ERROR_INVALID_OPERATION, false);

    uint8_t* out = *ape;
    uint32_t header_bytes = 0;
    if (MAC_UNLIKELY(!mac_encoder_process_emit_global_header(enc, out, &header_bytes, err)))
        return false;
    *bytes = header_bytes;
    *pcm = curr;
    *ape = out + header_bytes;
    enc->handle.process = mac_encoder_push_process_frames_working;
    enc->state = E_ENCODER_STATE_PROCESS;
    return true;
}

/* ===== process 推挽：WORKING 段 =====
 * 入参仅作为返回输出字节数的容器；PCM 从 dec->pull->src 读取，
 * 任意不足 1 帧的余尾保留在 pull->buff[0..prev) 中。 */
static bool mac_encoder_pull_process_frames_working(mac_encoder_t* enc, uint8_t** unused, uint8_t** ape, uint32_t* bytes, mac_error_t** err)
{
    (void)unused;
    mac_encoder_pull_t* pull = enc->pull;
    mac_return_error_if_fail(pull && ape && *ape && bytes, err, MAC_ERROR_OPERATION_FAILED);

    uint8_t* out = *ape;
    uint32_t produced = 0;
    uint32_t align = enc->cfg.pcm_format.block_align;
    uint32_t spb = enc->cfg.samples_per_block;
    uint32_t expect = misc_maxu(DEF_ENCODE_BUFF_SIZE, spb * align);
    while (true) {
        if (!pull->prev) {
            uint8_t* nb = mac_encoder_pull_ensure_capacity(pull, expect, err);
            if (MAC_UNLIKELY(!nb)) return false;
            int64_t read = pull->src.read(nb, expect, pull->usd);
            mac_return_error_if_true(read < 0, err, MAC_ERROR_OPERATION_FAILED);
            if (MAC_UNLIKELY(!read))
                break;
            pull->prev = (uint32_t)read;
        }
        uint8_t* curr = pull->buff;
        uint32_t available = pull->prev;
        if (available < align)
            break;
        while (available >= align) {
            uint32_t samples = available / align;
            if (samples > spb)
                samples = spb;
            uint32_t frame_bytes = 0;
            if (MAC_UNLIKELY(!mac_encoder_process_emit_frame(enc, curr, samples, out + produced, &frame_bytes, err)))
                return false;
            curr += samples * align;
            available -= samples * align;
            produced += frame_bytes;
            enc->frames += samples;
        }
        if (available)
            memmove(pull->buff, curr, available);
        pull->prev = available;
        break;
    }
    *ape = out;
    *bytes = produced;
    return true;
}

/* ===== process 推挽：PREPARE 段 =====
 * 忽略 *pcm；从 dec->pull->src 读取并解析 WAV 头（已 config 则跳过）。
 * 成功后 state → PROCESS，handle.process → pull working。 */
static bool mac_encoder_pull_process_frames_prepare(mac_encoder_t* enc, uint8_t** unused, uint8_t** ape, uint32_t* bytes, mac_error_t** err)
{
    (void)unused;
    mac_encoder_pull_t* pull = enc->pull;
    mac_return_error_if_fail(pull && ape && *ape && bytes, err, MAC_ERROR_OPERATION_FAILED);
    if (E_ENCODER_STATE_PREPARE == enc->state) {
        uint32_t expect = misc_maxu(DEF_ENCODE_BUFF_SIZE, *bytes);
        uint8_t* buff = mac_encoder_pull_ensure_capacity(pull, expect, err);
        if (MAC_UNLIKELY(!buff)) return false;
        mac_error_t* e = NULL;
        for (;;) {
            int64_t read = pull->src.read(buff + pull->prev, expect, pull->usd);
            mac_return_error_if_true(read < 0, err, MAC_ERROR_OPERATION_FAILED);
            if (!read)
                break;
            pull->prev += (uint32_t)read;
            mac_pcm_wave_info_t info = {0};
            if (misc_encoder_try_parse_header(buff, pull->prev, &info, &e)) {
                if (MAC_UNLIKELY(!mac_encoder_init_from_wave(enc, &info, err))) {
                    pull->prev = 0;
                    mac_error_free(e);
                    return false;
                }
                uint32_t used = info.data_offset;
                if (used < pull->prev) {
                    memmove(buff, buff + used, pull->prev - used);
                    pull->prev -= used;
                }
                else
                    pull->prev = 0;
                mac_error_free(e);
                break;
            }
            if (!e || e->code != MAC_NEED_MORE_DATA) {
                if (e) 
                    mac_error_propagate(err, e);
                else {
                    mac_set_error(err, MAC_ERROR_OPERATION_FAILED);
                }
                return false;
            }
            mac_error_free(e);
            e = NULL;
            buff = mac_encoder_pull_ensure_capacity(pull, pull->prev + expect, err);
            if (MAC_UNLIKELY(!buff)) return false;
        }
    }
    else if (E_ENCODER_STATE_WORKING != enc->state)
        mac_set_error_and_return(err, MAC_ERROR_INVALID_OPERATION, false);

    uint8_t* out = *ape;
    uint32_t header_bytes = 0;
    if (MAC_UNLIKELY(!mac_encoder_process_emit_global_header(enc, out, &header_bytes, err)))
        return false;
    uint8_t* frame_out = out + header_bytes;
    uint32_t produced = 0;
    if (MAC_UNLIKELY(!mac_encoder_pull_process_frames_working(enc, NULL, &frame_out, &produced, err)))
        return false;
    enc->handle.process = mac_encoder_pull_process_frames_working;
    enc->state = E_ENCODER_STATE_PROCESS;
    *ape = out;
    *bytes = header_bytes + produced;
    return true;
}
#pragma endregion // encoder_process
#pragma region encoder_convert

// static uint64_t mac_encoder_convert_min_u64(uint64_t a, uint64_t b)
// {
//     return a < b ? a : b;
// }

static bool mac_encoder_convert_cancelled(mac_encoder_convert_ctx_t* ctx, mac_error_t** err)
{
    return ctx && ctx->cancel && mac_cancellable_set_error_if_cancelled(ctx->cancel, err);
}

static bool mac_encoder_convert_parse_adpcm(const uint8_t* data, uint64_t bytes, mac_pcm_wave_info_t* info, mac_error_t** err)
{
    uint64_t pos = 12;
    bool have_fmt = false;
    bool have_data = false;
    bool have_fact = false;
    uint32_t data_chunk_size = 0;

    mac_return_error_if_fail(data && info, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(bytes < 12, err, MAC_NEED_MORE_DATA);
    mac_return_error_if_true(memcmp(data, "RIFF", 4) || memcmp(data + 8, "WAVE", 4), err, MAC_ERROR_INVALID_INPUT_FILE);
    memset(info, 0, sizeof(*info));

    while (pos + 8 <= bytes) {
        const uint8_t* chunk = data + pos;
        uint32_t chunk_size = misc_wave_rd_u32_le(chunk + 4);
        bool chunk_complete = (pos + 8 + misc_wave_align_u64(chunk_size, 2)) <= bytes;
        bool is_fmt = memcmp(chunk, "fmt ", 4) == 0;
        bool is_fact = memcmp(chunk, "fact", 4) == 0;
        bool is_data = memcmp(chunk, "data", 4) == 0;

        if ((is_fmt || is_fact) && !chunk_complete) {
            mac_set_error(err, MAC_NEED_MORE_DATA);
            return false;
        }
        if (is_fmt) {
            uint16_t format_tag;
            uint16_t channels;
            uint32_t rate;
            mac_return_error_if_true(chunk_size < 20, err, MAC_ERROR_INVALID_INPUT_FILE);
            format_tag = misc_wave_rd_u16_le(chunk + 8);
            mac_return_error_if_true(WAVE_FORMAT_IMA_ADPCM != format_tag, err, MAC_ERROR_INVALID_INPUT_FILE);
            channels = misc_wave_rd_u16_le(chunk + 10);
            rate = misc_wave_rd_u32_le(chunk + 12);
            mac_return_error_if_true(!channels || !rate, err, MAC_ERROR_INVALID_INPUT_FILE);
            info->storage_tag = format_tag;
            info->adpcm_block_align = misc_wave_rd_u16_le(chunk + 20);
            info->adpcm_bps = (uint8_t)misc_wave_rd_u16_le(chunk + 22);
            info->adpcm_samples_per_block = misc_wave_rd_u16_le(chunk + 26);
            if (!info->adpcm_bps)
                info->adpcm_bps = 4;
            mac_return_error_if_true(!info->adpcm_block_align || !info->adpcm_samples_per_block, err, MAC_ERROR_INVALID_INPUT_FILE);
            info->fmt.format = MAC_WAVE_TYPE_PCM;
            info->fmt.channels = channels;
            info->fmt.samples_per_sec = rate;
            info->fmt.bits_per_sample = MAC_WAVE_16BIT_PER_SAMPLE;
            info->fmt.block_align = (uint16_t)(channels * sizeof(int16_t));
            info->fmt.avg_bytes_per_sec = rate * info->fmt.block_align;
            have_fmt = true;
        }
        else if (is_fact) {
            mac_return_error_if_true(chunk_size < 4, err, MAC_ERROR_INVALID_INPUT_FILE);
            info->total_pcm_frames = misc_wave_rd_u32_le(chunk + 8);
            have_fact = true;
        }
        else if (is_data) {
            info->data_offset = (uint32_t)(pos + 8);
            data_chunk_size = chunk_size;
            have_data = true;
        }
        if (chunk_complete)
            pos += 8 + misc_wave_align_u64(chunk_size, 2);
        else
            pos = bytes;
        if (have_fmt && have_data)
            break;
    }
    mac_return_error_if_true(!have_fmt || !have_data, err, MAC_NEED_MORE_DATA);
    if (!have_fact && info->adpcm_block_align)
        info->total_pcm_frames = ((uint64_t)data_chunk_size / info->adpcm_block_align) * info->adpcm_samples_per_block;
    return true;
}

static bool mac_encoder_convert_read_header(mac_vfs_source_t* vfs, mac_pcm_wave_info_t* info, bool* adpcm, mac_error_t** err)
{   
    if (MAC_UNLIKELY(vfs->core.seek && 0 > vfs->core.seek(0, MAC_FILE_SEEK_SET, vfs))) {
        mac_set_error_and_return(err, MAC_ERROR_OPERATION_FAILED, false);
    }

    uint32_t alloc = DEF_ENCODE_BUFF_SIZE;
    uint8_t* buff = mac_malloc(alloc);
    mac_return_error_if_fail(buff, err, MAC_ERROR_INSUFFICIENT_MEMORY);

    uint32_t used = 0;
    mac_error_t* e = NULL;
    bool rev = false;
    while (true) {
        if (used + 16 >= alloc) {
            uint32_t ncap = alloc + DEF_ENCODE_BUFF_SIZE;
            uint8_t* nb = mac_realloc(buff, ncap);
            if (MAC_UNLIKELY(!nb)) {
                mac_set_error(err, MAC_ERROR_INSUFFICIENT_MEMORY);
                break;
            }
            buff = nb;
            alloc = ncap;
        }
        int64_t read = vfs->core.read(buff + used, alloc - used, vfs);
        if (MAC_LIKELY(0 < read)) {
            used += read;
            if (misc_encoder_try_parse_header(buff, used, info, &e)) {
                rev = true;
                break;
            }
            if (MAC_ERROR_INVALID_INPUT_FILE == e->code && mac_encoder_convert_parse_adpcm(buff, used, info, &e)) {
                rev = true;
                *adpcm = true;
                break;
            }
            if (!e || MAC_NEED_MORE_DATA != e->code) {
                if (e) {
                    mac_error_propagate(err, e);
                    e = NULL;
                }
                else {
                    mac_set_error(err, MAC_ERROR_UNDEFINED);
                }
                break;
            }
            continue;
        }
        if (!read)
            break;
        if (MAC_UNLIKELY(read < 0)) {
            mac_set_error(err, MAC_ERROR_OPERATION_FAILED);
            break;
        }
    }
    mac_error_free(e);
    mac_free(buff);
    return rev;
}

static bool mac_encoder_convert_decode_adpcm(mac_encoder_convert_ctx_t* ctx, mac_pcm_wave_info_t* info, mac_error_t** err)
{
    if (MAC_UNLIKELY(!(info->adpcm_block_align && info->fmt.channels && info->total_pcm_frames))) {
        mac_set_error_and_return(err, MAC_ERROR_INVALID_INPUT_FILE, false);
    }
    uint32_t align = info->fmt.block_align;
    uint64_t bytes = info->total_pcm_frames * align;
    if (MAC_UNLIKELY(bytes > UINT32_MAX)) {
        mac_set_error_and_return(err, MAC_ERROR_TOO_MUCH_DATA, false);
    }
    
    mac_vfs_source_t* vfs = &ctx->core;
    if (0 > vfs->core.seek(info->data_offset, MAC_FILE_SEEK_SET, vfs)) {
        mac_set_error_and_return(err, MAC_ERROR_OPERATION_FAILED, NULL);
    }

    uint8_t* pcm = mac_malloc(bytes);
    uint8_t* block = mac_malloc(info->adpcm_block_align);
    if (MAC_UNLIKELY(!(pcm && block))) {
        mac_free(pcm);
        mac_free(block);
        mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, false);
    }
    uint64_t decoded = 0;
    while (decoded < info->total_pcm_frames) {
        int64_t n = vfs->core.read(block, info->adpcm_block_align, vfs);
        if (n <= 0)
            break;
        int got = adpcm_decode_block_ex((int16_t*)(pcm + decoded * align), block, (size_t)n, info->fmt.channels, info->adpcm_bps);
        if (got <= 0)
            break;
        decoded += (uint64_t)got;
        if ((uint64_t)got < info->adpcm_samples_per_block)
            break;
    }
    mac_free(block);
    if (!decoded) {
        mac_free(pcm);
        mac_set_error_and_return(err, MAC_ERROR_INVALID_INPUT_FILE, NULL);
    }
    info->total_pcm_frames = decoded;
    ctx->pcm = pcm;
    // ctx->alloc = (uint32_t)bytes;
    return true;
}

static void* mac_encoder_convert_job(void* args)
{
    mac_encoder_convert_job_t* curr = (mac_encoder_convert_job_t*)args;
    mac_encoder_convert_job_t* child = NULL;
    mac_encoder_convert_ctx_t* ctx = curr->ctx;
    mac_error_t* e = NULL;

    if (mac_encoder_convert_cancelled(ctx, &e)) {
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
        if (pthread_create(&child->th, NULL, mac_encoder_convert_job, child)) {
            curr->range = ctx->total - curr->offset;
            ctx->njob--;
            child = NULL;
        }
    }
    else {
        curr->range = ctx->total - curr->offset;
    }

    mac_encoder_t enc = {
        .state = E_ENCODER_STATE_PROCESS
    };
    memcpy(&enc, ctx, offsetof(mac_encoder_t, state));
    uint32_t align = enc.cfg.pcm_format.block_align;
    uint32_t spb = enc.cfg.samples_per_block;
    if (MAC_UNLIKELY(!align || !spb || !ctx->pcm)) {
        curr->err = MAC_ERROR_INVALID_OPERATION;
        goto join;
    }
    if (curr->offset > ctx->total) {
        curr->err = MAC_ERROR_INVALID_OPERATION;
        goto join;
    }
    if (curr->offset + curr->range > ctx->total)
        curr->range = ctx->total - curr->offset;
    uint8_t* pcm = ctx->pcm + curr->offset * (uint64_t)align;
    uint32_t pcm_frames = (uint32_t)curr->range;
    /* Upper bound on encoded output: each PCM frame's raw byte count plus
     * an 8-byte per-frame prefix. Encoded bodies for high-entropy audio
     * can in theory reach raw PCM size, so this is a safe ceiling. */
    uint32_t approx_frames = pcm_frames / spb + 2u;
    uint64_t alloc_u64 = (uint64_t)pcm_frames * align + (uint64_t)approx_frames * 8u;
    if (MAC_UNLIKELY(alloc_u64 > UINT32_MAX)) {
        curr->err = MAC_ERROR_TOO_MUCH_DATA;
        goto join;
    }
    uint8_t* apef = mac_malloc(alloc_u64);
    if (MAC_UNLIKELY(!apef)) {
        curr->err = MAC_ERROR_INSUFFICIENT_MEMORY;
        goto join;
    }
    uint32_t pcm_bytes = pcm_frames * align;
    if (mac_encoder_push_process_frames_working(&enc, &pcm, &apef, &pcm_bytes, &e)) {
        curr->apef = apef;
        curr->apef_bytes = pcm_bytes;
        goto join;
    }
    if (e) {
        curr->err = e->code;
        mac_error_free(e);
    }
    else
        curr->err = MAC_ERROR_OPERATION_FAILED;
    mac_free(apef);
join:
    if (child)
        pthread_join(child->th, NULL);
    return NULL;
}

static uint8_t* mac_encoder_convert_assemble(mac_encoder_convert_ctx_t* ctx, uint32_t* bytes, mac_error_t** err)
{

    uint8_t* rev = NULL;
    c_byte_array_t* arr = c_byte_array_new();
    mac_encoder_convert_job_t* job;

    /* APEF global header is "transparent" — emitted exactly once here, then
     * every job's frame bytes are appended in order. Matches encode.random.c
     * process_driver which calls process_frames() repeatedly on one encoder:
     * first call emits header, subsequent calls emit frames only. */
    mac_encoder_t enc = {
        .state = E_ENCODER_STATE_PROCESS
    };
    memcpy(&enc, ctx, offsetof(mac_encoder_t, state));
    uint8_t header[20];
    uint32_t header_bytes = 0;
    if (MAC_UNLIKELY(!mac_encoder_process_emit_global_header(&enc, header, &header_bytes, err))) {
        goto out;
    }
    if (MAC_UNLIKELY(!c_byte_array_append(arr, header, header_bytes))) {
        mac_set_error(err, MAC_ERROR_INSUFFICIENT_MEMORY);
        goto out;
    }

    for (uint32_t i = 0; i < ctx->njob; i++) {
        job = ctx->jobs + i;
        if (job->err) {
            mac_set_error(err, job->err);
            goto out;
        }
        if (MAC_UNLIKELY(!job->apef || !job->apef_bytes)) {
            mac_set_error(err, MAC_ERROR_OPERATION_FAILED);
            goto out;
        }
        if (MAC_UNLIKELY(!c_byte_array_append(arr, job->apef, job->apef_bytes))) {
            mac_set_error(err, MAC_ERROR_INSUFFICIENT_MEMORY);
            goto out;
        }
    }

    *bytes = arr->len;
    if (MAC_UNLIKELY(!mac_encoder_process_finish(&enc, arr->data, bytes, &rev, err))) {
        mac_warning("failed to finish");
    }
out:
    c_byte_array_unref(arr);
    return rev;
}

static void mac_encoder_convert_cleanup(mac_encoder_convert_ctx_t* ctx)
{
    if (MAC_UNLIKELY(!ctx)) return;
    if (ctx->jobs) {
        for (uint32_t i = 0; i < ctx->njob; i++) {
            if (ctx->jobs[i].apef)
                mac_free(ctx->jobs[i].apef);
        }
        mac_free(ctx->jobs);
        ctx->jobs = NULL;
    }
    mac_free((void*)ctx->pcm);
    mac_vfs_source_destroy(&ctx->core);
}

#pragma endregion // encoder_convert
static bool mac_encoder_init_config(mac_encoder_t* enc, const mac_wavefmt_t* fmt, mac_error_t** err)
{
    mac_return_error_if_fail(enc && fmt, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(MAC_WAVE_TYPE_PCM != fmt->format, err, MAC_ERROR_INVALID_INPUT_FILE);
    mac_return_error_if_fail(fmt->channels && fmt->samples_per_sec, err, MAC_ERROR_BAD_PARAMETER);

    memcpy(&enc->cfg.pcm_format, fmt, sizeof(mac_wavefmt_t));

    uint16_t align = (uint16_t)(fmt->channels * sizeof(int16_t));
    if (MAC_UNLIKELY(!enc->cfg.pcm_format.block_align))
        enc->cfg.pcm_format.block_align = align;
    mac_return_error_if_true(enc->cfg.pcm_format.block_align != align, err, MAC_ERROR_INVALID_INPUT_FILE);

    uint32_t rate = (uint32_t)fmt->samples_per_sec * align;
    if (MAC_UNLIKELY(!enc->cfg.pcm_format.avg_bytes_per_sec))
        enc->cfg.pcm_format.avg_bytes_per_sec = rate;
    mac_return_error_if_true(enc->cfg.pcm_format.avg_bytes_per_sec != rate, err, MAC_ERROR_INVALID_INPUT_FILE);

    if (MAC_UNLIKELY(!enc->cfg.samples_per_block)) {
        mac_encode_levels_e level = enc->compression_level;// ? enc->compression_level : MAC_ENCODE_LEVEL_HIGH;
        if (MAC_ENCODE_LEVEL_FAST != level && MAC_ENCODE_LEVEL_NORMAL != level && MAC_ENCODE_LEVEL_HIGH != level && MAC_ENCODE_LEVEL_EXTRA != level && MAC_ENCODE_LEVEL_INSANE != level) {
            level = MAC_ENCODE_LEVEL_HIGH;
            enc->compression_level = level;
        }
        enc->cfg.samples_per_block = mac_frame_blocks_per_frame((uint16_t)level);
    }
    if (MAC_UNLIKELY(!enc->cfg.adpcm_bps))
        enc->cfg.adpcm_bps = MAC_ENCODE_DEFAULT_ADPCM_BPS;
    mac_return_error_if_true(2 > enc->cfg.adpcm_bps || 5 < enc->cfg.adpcm_bps, err, MAC_ERROR_INVALID_INPUT_FILE);

    // PCM frame size (interim codec stores PCM, not ADPCM)
    uint32_t storage = (uint32_t)enc->cfg.samples_per_block * (uint32_t)fmt->channels * ((uint32_t)fmt->bits_per_sample / 8u);
    mac_return_error_if_true(!storage, err, MAC_ERROR_INVALID_INPUT_FILE);
    if (MAC_UNLIKELY(!enc->cfg.storage_block_align))
        enc->cfg.storage_block_align = storage;
    mac_return_error_if_true(enc->cfg.storage_block_align != storage, err, MAC_ERROR_BAD_PARAMETER);

    return true;
}

static bool mac_encoder_init_from_wave(mac_encoder_t* enc, const mac_pcm_wave_info_t* info, mac_error_t** err)
{
    mac_return_error_if_fail(enc && info, err, MAC_ERROR_BAD_PARAMETER);
    if (MAC_UNLIKELY(!mac_encoder_init_config(enc, &info->fmt, err)))
        return false;
    if (!enc->cfg.total_pcm_frames)
        enc->cfg.total_pcm_frames = info->total_pcm_frames;
    return true;
}

static bool mac_encoder_pcm_ready(const mac_wavefmt_t* fmt)
{
    return fmt && MAC_WAVE_TYPE_PCM == fmt->format && fmt->channels && fmt->samples_per_sec && fmt->bits_per_sample;
}

static bool mac_encoder_init_core(mac_encoder_t* enc, const mac_encoder_config_t* cfg, mac_error_t** err) {
    if (cfg) {
        memcpy(&enc->cfg, cfg, sizeof(mac_encoder_config_t));
        enc->compression_level = cfg->level;
        if (!enc->cfg.samples_per_block) {
            mac_encode_levels_e level = enc->compression_level ? enc->compression_level : MAC_ENCODE_LEVEL_NORMAL;
            enc->cfg.samples_per_block = mac_frame_blocks_per_frame((uint16_t)level);
        }
        if (mac_encoder_pcm_ready(&cfg->pcm_format)) {
            if (MAC_UNLIKELY(!mac_encoder_init_config(enc, &cfg->pcm_format, err)))
                return false;
            enc->state = E_ENCODER_STATE_WORKING;
        }
        else {
            if (!enc->cfg.adpcm_bps)
                enc->cfg.adpcm_bps = MAC_ENCODE_DEFAULT_ADPCM_BPS;
            enc->state = E_ENCODER_STATE_PREPARE;
        }
    }
    else {
        enc->cfg.samples_per_block = MAC_ENCODE_DEFAULT_SAMPLES_PER_BLOCK;
        enc->cfg.adpcm_bps = MAC_ENCODE_DEFAULT_ADPCM_BPS;
        enc->state = E_ENCODER_STATE_PREPARE;
    }

    enc->sink = c_byte_array_new();
    mac_return_error_if_fail(enc->sink, err, MAC_ERROR_INSUFFICIENT_MEMORY);
    atomic_init(&enc->ref, 1u);
    return true;
}

static mac_encoder_t* mac_encoder_init_push(mac_encoder_t* enc, const mac_encoder_config_t* cfg, mac_error_t** err) {
    mac_return_val_if_fail(enc, NULL);
    if (MAC_LIKELY(mac_encoder_init_core(enc, cfg, err))) {
        if (E_ENCODER_STATE_WORKING == enc->state)
            enc->handle.submit = mac_encoder_push_submit_blocks_working;
        else
            enc->handle.submit = mac_encoder_push_submit_blocks_prepare;
        return enc;
    }
    mac_free(enc);
    return NULL;
}

static mac_encoder_t* mac_encoder_init_pull(mac_encoder_t* enc, const mac_encoder_config_t* cfg, const mac_data_source_t* src, void* usd, mac_error_t** err) {
    mac_return_val_if_fail(enc, NULL);
    if (src->open && !src->open(usd)) {
        mac_set_error(err, MAC_ERROR_OPERATION_FAILED);
        goto out;
    }
    if (MAC_LIKELY(mac_encoder_init_core(enc, cfg, err))) {
        if (E_ENCODER_STATE_WORKING == enc->state)
            enc->handle.submit = mac_encoder_pull_submit_blocks_working;
        else
            enc->handle.submit = mac_encoder_pull_submit_blocks_prepare;
        enc->pull = mac_encoder_pull_new(src, usd);
        return enc;
    }
    if (src->close)
        src->close(usd);
out:
    mac_free(enc);
    return NULL;
}
#pragma endregion // encoder_init
#pragma endregion // encoder_private

void MAC_API mac_encoder_free(mac_encoder_t* enc)
{
    if (MAC_UNLIKELY(!enc)) return;
    mac_encoder_pull_free(enc->pull);
    mac_encoder_reset_core(enc);
    c_byte_array_unref(enc->sink);
    mac_free(enc);
}

void MAC_API mac_encoder_unref(mac_encoder_t* enc)
{
    if (!enc || 1u < atomic_fetch_sub_explicit(&enc->ref, 1u, memory_order_acq_rel))
        return;
    mac_encoder_free(enc);
}

mac_encoder_t* MAC_API mac_encoder_ref(mac_encoder_t* enc)
{
    mac_return_val_if_fail(enc, NULL);
    atomic_fetch_add_explicit(&enc->ref, 1u, memory_order_relaxed);
    return enc;
}

mac_encoder_t* MAC_API mac_encoder_new_full(const mac_data_source_t* src, const mac_encoder_config_t* cfg, void* usd, mac_error_t** err) {
    if (src) {
        if (MAC_UNLIKELY(!src->read)) {
            mac_set_error_and_return(err, MAC_ERROR_BAD_PARAMETER, NULL);
            return NULL;
        }
        return mac_encoder_init_pull(mac_malloc0(sizeof(mac_encoder_t)), cfg, src, usd, err);
    }
    return mac_encoder_init_push(mac_malloc0(sizeof(mac_encoder_t)), cfg, err);
}

//
//  推挽
//  用户调用 mac_encoder_submit_frames 通知库从 src 中读取 PCM
mac_encoder_t* MAC_API mac_encoder_new_with_source(const mac_data_source_t* src, void* usd)
{
    return mac_encoder_new_full(src, NULL, usd, NULL);
}

//
//  预先配置的默认 push 模型
//  用户通过 mac_encoder_submit_frames 提供 PCM 数据源
//  跳过探测 PCM 头逻辑
mac_encoder_t* MAC_API mac_encoder_new_with_config(const mac_encoder_config_t* cfg, mac_error_t** err)
{
    return mac_encoder_new_full(NULL, cfg, NULL, err);
}

//
//  默认 push 模型
//  用户通过 mac_encoder_submit_frames 提供 PCM 数据源
//  首次调用 mac_encoder_submit_frames 时将探测 PCM 格式
mac_encoder_t* MAC_API mac_encoder_new()
{
    return mac_encoder_new_full(NULL, NULL, NULL, NULL);
}

//
//  高级接口：将输入的 wav(adpcm) 转换为 ape
//  `pin`       输入文件路径
//  `level`     压缩等级
//  `bytes`     当成功时返回输出大小
uint8_t* MAC_API mac_encoder_convert(const char* pin, mac_encode_levels_e level, mac_cancellable_t* cancellable, uint32_t* bytes, mac_error_t** err) 
{
    if (MAC_UNLIKELY(!(pin && bytes))) {
        mac_set_error_and_return(err, MAC_ERROR_BAD_PARAMETER, NULL);
    }
    if (MAC_UNLIKELY(mac_cancellable_set_error_if_cancelled(cancellable, err)))
        return NULL;

    mac_encoder_convert_ctx_t ctx = {
        .compression_level = level,
        .njob = 1,
        .cancel = cancellable
    };
    if (MAC_UNLIKELY(!mac_vfs_source_init(&ctx.core, pin))) {
        mac_set_error_and_return(err, MAC_ERROR_INVALID_INPUT_FILE, NULL);
    }
    
    mac_pcm_wave_info_t info = {0};
    bool adpcm = false;
    if (!mac_encoder_convert_read_header(&ctx.core, &info, &adpcm, err)) {
        mac_vfs_source_destroy(&ctx.core);
        return NULL;
    }

    if (!info.total_pcm_frames) {
        mac_encoder_convert_cleanup(&ctx);
        mac_set_error_and_return(err, MAC_ERROR_NO_DATA, NULL);
    }

    if (!mac_encoder_init_config((mac_encoder_t*)&ctx, &info.fmt, err)) {
        mac_encoder_convert_cleanup(&ctx);
        return NULL;
    }
    
    if (!(ctx.cfg.samples_per_block && ctx.cfg.pcm_format.block_align)) {
        mac_encoder_convert_cleanup(&ctx);
        mac_set_error_and_return(err, MAC_ERROR_INVALID_OPERATION, NULL);
    }
    
    uint64_t align = ctx.cfg.pcm_format.block_align;
    uint64_t total = info.total_pcm_frames * align;
    if (MAC_UNLIKELY(total > UINT32_MAX)) {
        mac_encoder_convert_cleanup(&ctx);
        mac_set_error_and_return(err, MAC_ERROR_TOO_MUCH_DATA, NULL);
    }

    if (adpcm) {
        if (!mac_encoder_convert_decode_adpcm(&ctx, &info, err)) {
            mac_encoder_convert_cleanup(&ctx);
            return NULL;
        }
    }
    else {
        if (0 > ctx.core.core.seek(info.data_offset, MAC_FILE_SEEK_SET, &ctx.core)) {
            mac_encoder_convert_cleanup(&ctx);
            mac_set_error_and_return(err, MAC_ERROR_OPERATION_FAILED, NULL);
        }
        ctx.pcm = mac_malloc(total);
        if (MAC_UNLIKELY(!ctx.pcm)) {
            mac_encoder_convert_cleanup(&ctx);
            mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, NULL);
        }
        int64_t got = ctx.core.core.read(ctx.pcm, total, &ctx.core);
        if (got <= 0) {
            mac_encoder_convert_cleanup(&ctx);
            mac_set_error_and_return(err, MAC_ERROR_INVALID_INPUT_FILE, NULL);
        }
        if ((uint64_t)got < total) {
            info.total_pcm_frames = (uint64_t)got / align;
            if (!info.total_pcm_frames) {
                mac_encoder_convert_cleanup(&ctx);
                mac_set_error_and_return(err, MAC_ERROR_NO_DATA, NULL);
            }
        }
    }

    ctx.ncpu = misc_get_cpu_count();
    ctx.jobs = mac_malloc0(sizeof(mac_encoder_convert_job_t) * ctx.ncpu);
    if (MAC_UNLIKELY(!ctx.jobs)) {
        mac_encoder_convert_cleanup(&ctx);
        mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, NULL);
    }

    ctx.offset = info.data_offset;
    ctx.total = info.total_pcm_frames;
    ctx.cfg.total_pcm_frames = info.total_pcm_frames;
    uint32_t spb = ctx.cfg.samples_per_block;
    ctx.range = ((uint64_t)ctx.cfg.pcm_format.samples_per_sec * 11u / spb) * spb;
    if (!ctx.range)
        ctx.range = spb;
    uint64_t even = (ctx.total + ctx.ncpu - 1u) / ctx.ncpu;
    even = ((even + spb - 1u) / spb) * spb;
    if (even > ctx.range)
        ctx.range = even;
    if (ctx.range > ctx.total)
        ctx.range = ctx.total;
    ctx.jobs->range = ctx.range;
    ctx.jobs->ctx = &ctx;
    if (pthread_create(&ctx.jobs->th, NULL, mac_encoder_convert_job, ctx.jobs)) {
        mac_encoder_convert_cleanup(&ctx);
        mac_set_error_and_return(err, MAC_ERROR_OPERATION_FAILED, NULL);
    }
    pthread_join(ctx.jobs->th, NULL);
    uint8_t* ape = mac_encoder_convert_assemble(&ctx, bytes, err);
    mac_encoder_convert_cleanup(&ctx);
    return ape;
}


//
//  从配置中读取参数
//  用户在要写文件前调用
bool MAC_API mac_encoder_get_args(mac_encoder_t* enc, uint32_t* storage_block_align, uint32_t* samples_per_block, uint32_t* adpcm_bps)
{
    mac_return_val_if_fail(enc, false);
    if (enc->cfg.storage_block_align && enc->cfg.samples_per_block && enc->cfg.adpcm_bps) {
        if (storage_block_align) *storage_block_align = enc->cfg.storage_block_align;
        if (samples_per_block) *samples_per_block = enc->cfg.samples_per_block;
        if (adpcm_bps) *adpcm_bps = enc->cfg.adpcm_bps;
        return true;
    }
    return false;
}

bool MAC_API mac_encoder_get_format(mac_encoder_t* enc, mac_wavefmt_t* wfe, mac_error_t** err)
{
    mac_return_error_if_fail(enc && wfe, err, MAC_ERROR_BAD_PARAMETER);
    if (!enc->cfg.pcm_format.channels || !enc->cfg.pcm_format.samples_per_sec || !enc->cfg.pcm_format.block_align) {
        mac_set_error_and_return(err, MAC_ERROR_INVALID_OPERATION, false);
    }
    memcpy(wfe, &enc->cfg.pcm_format, sizeof(mac_wavefmt_t));
    return true;
}

//
//  推
//  prepare:
//  尝试从 *pcm 中大小为 *bytes 的数据中解释 pcm 头。成功进入 working，失败返回 false
//  working:
//  将 *pcm 中大小为 *bytes 的数据编码为 ape 帧，保存到 sink 中，
//  移动 *pcm 本次消费的大小（整帧边界，余尾留在用户 buffer），
//  *bytes 改为本次产物大小，*blob（若非 NULL）改为指向 sink 中本次产物。
//
//  推挽
//  prepare:
//  使用用户注册的 read 读取数据并尝试解析 pcm 头。成功进入 working，失败（EOF）返回 false
//  working:
//  使用用户注册的 read 读取数据缓存并编码为 ape 帧，保存到 sink 中
//  pcm 参数被忽略，不足 1 帧的余尾会保留在 pull->buff（不外泄）
//  *bytes 为本次产物大小，*blob 指向 sink 中本次产物
bool MAC_API mac_encoder_submit_frames(mac_encoder_t* enc, uint8_t** pcm, const uint8_t** blob, uint32_t* bytes, mac_error_t** err)
{
    mac_return_error_if_fail(enc && bytes, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(E_ENCODER_STATE_WORKING < enc->state, err, MAC_ERROR_INVALID_OPERATION);

    return enc->handle.submit(enc, pcm, blob, bytes, err);
}

//
//  推
//  可选 blob 是用户最后一截 PCM 字节（短尾），会被编入最后一个 APE 帧。
//  将 sink 中累积的产物取走，*bytes 为产物大小，*output 不为 NULL 时带走所有权
//  然后重置状态。
//
//  推挽
//  循环调用用户的 read 直到 EOF，再走 push_finish 取出产物
//  blob / *bytes 被忽略
bool MAC_API mac_encoder_submit_finish(mac_encoder_t* enc, const uint8_t* blob, uint32_t* bytes, uint8_t** output, mac_error_t** err)
{
    mac_return_error_if_fail(enc && bytes, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(E_ENCODER_STATE_PROCESS == enc->state, err, MAC_ERROR_INVALID_OPERATION);
    if (enc->pull)
        return mac_encoder_pull_finish(enc, bytes, output, err);
    return mac_encoder_push_finish(enc, blob, bytes, output, err);
}

/* ===== process 模式：公开入口 =====
 * 仅做参数/状态检查后按模式分派：
 *   - PREPARE/WORKING → push/pull prepare（解析容器头，成功后挂上对应 working）；
 *   - PROCESS → enc->handle.process 直通；
 *   - 其他状态（DONE）→ INVALID_OPERATION（submit/finish 与 process 互斥）。 */
bool MAC_API mac_encoder_process_frames(mac_encoder_t* enc, uint8_t** pcm, uint8_t** ape, uint32_t* bytes, mac_error_t** err)
{
    mac_return_error_if_fail(enc && ape && *ape && bytes && *bytes, err, MAC_ERROR_BAD_PARAMETER);
    if (!enc->pull)
        mac_return_error_if_fail(pcm && *pcm, err, MAC_ERROR_BAD_PARAMETER);
    if (E_ENCODER_STATE_PREPARE == enc->state || E_ENCODER_STATE_WORKING == enc->state) {
        if (enc->pull)
            return mac_encoder_pull_process_frames_prepare(enc, pcm, ape, bytes, err);
        return mac_encoder_push_process_frames_prepare(enc, pcm, ape, bytes, err);
    }
    mac_return_error_if_true(E_ENCODER_STATE_PROCESS != enc->state, err, MAC_ERROR_INVALID_OPERATION);
    return enc->handle.process(enc, pcm, ape, bytes, err);
}

bool MAC_API mac_encoder_process_finish(mac_encoder_t* enc, const uint8_t* process, uint32_t* bytes, uint8_t** output, mac_error_t** err)
{
    mac_return_error_if_fail(enc && process && bytes && output, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(E_ENCODER_STATE_PROCESS != enc->state, err, MAC_ERROR_INVALID_OPERATION);
    mac_return_error_if_true(*bytes < 20u || memcmp(process, "APEF", 4), err, MAC_ERROR_INVALID_INPUT_FILE);

    uint32_t channels = misc_wave_rd_u32_le(process + 4);
    uint32_t sample_rate = misc_wave_rd_u32_le(process + 8);
    uint32_t block_align = misc_wave_rd_u32_le(process + 12);
    uint32_t blocks_per_frame = misc_wave_rd_u32_le(process + 16);
    mac_return_error_if_fail(channels && sample_rate && blocks_per_frame && channels < UINT16_MAX, err, MAC_ERROR_INVALID_INPUT_FILE);
    mac_return_error_if_true(block_align != channels * sizeof(int16_t), err, MAC_ERROR_INVALID_INPUT_FILE);
    mac_return_error_if_true(channels != enc->cfg.pcm_format.channels || sample_rate != enc->cfg.pcm_format.samples_per_sec || block_align != enc->cfg.pcm_format.block_align || blocks_per_frame != enc->cfg.samples_per_block, err, MAC_ERROR_INVALID_INPUT_FILE);

    const uint8_t* curr = process + 20u;
    uint32_t remain = *bytes - 20u;
    uint32_t frame_count = 0;
    uint32_t previous_blocks = 0;
    uint32_t final_blocks = 0;
    uint64_t total_blocks = 0;
    while (remain) {
        mac_return_error_if_true(remain < 8u, err, MAC_ERROR_INVALID_INPUT_FILE);
        uint32_t frame_bytes = misc_wave_rd_u32_le(curr);
        uint32_t frame_blocks = misc_wave_rd_u32_le(curr + 4);
        mac_return_error_if_fail(frame_bytes && frame_blocks && frame_blocks <= blocks_per_frame && frame_bytes <= remain - 8u, err, MAC_ERROR_INVALID_INPUT_FILE);
        mac_return_error_if_true(frame_count && previous_blocks != blocks_per_frame, err, MAC_ERROR_INVALID_INPUT_FILE);
        previous_blocks = frame_blocks;
        final_blocks = frame_blocks;
        total_blocks += frame_blocks;
        frame_count++;
        curr += 8u + frame_bytes;
        remain -= 8u + frame_bytes;
    }
    mac_return_error_if_true(!frame_count, err, MAC_ERROR_NO_DATA);
    if (enc->cfg.total_pcm_frames) {
        mac_return_error_if_true(total_blocks != enc->cfg.total_pcm_frames, err, MAC_ERROR_INVALID_INPUT_FILE);
    }

    misc_ape_builder_args_t args = {
        .level = enc->compression_level ? enc->compression_level : MAC_ENCODE_LEVEL_NORMAL,
        .bits_per_sample = enc->cfg.pcm_format.bits_per_sample,
        .channels = (uint16_t)channels,
        .sample_rate = sample_rate,
        .blocks_per_frame = blocks_per_frame
    };
    misc_ape_builder_t* builder = misc_ape_builder_new(&args);
    mac_return_error_if_fail(builder, err, MAC_ERROR_INSUFFICIENT_MEMORY);
    mac_frame_stream_t stream;
    mac_frame_stream_init(&stream);

    curr = process + 20u;
    remain = *bytes - 20u;
    bool rev = false;
    while (remain) {
        uint32_t frame_bytes = misc_wave_rd_u32_le(curr);
        if (MAC_UNLIKELY(!mac_encoder_append_raw_frame(builder, &stream, curr + 8u, frame_bytes, err)))
            goto out;
        curr += 8u + frame_bytes;
        remain -= 8u + frame_bytes;
    }
    uint8_t finish_word[4];
    mac_frame_stream_finish_word(&stream, finish_word);
    if (MAC_UNLIKELY(!misc_ape_builder_append_raw(builder, finish_word, sizeof(finish_word))))
        goto out;
    misc_ape_builder_set_final_frame_blocks(builder, final_blocks);
    if (MAC_UNLIKELY(!misc_ape_builder_finalize(builder, NULL, 0, NULL, 0) || !misc_ape_builder_take(builder, output, bytes))) {
        mac_set_error(err, MAC_ERROR_INSUFFICIENT_MEMORY);
        goto out;
    }
    rev = true;
out:
    misc_ape_builder_free(builder);
    mac_encoder_reset_core(enc);
    memset(&enc->cfg, 0, sizeof(mac_encoder_config_t));
    enc->state = E_ENCODER_STATE_PREPARE;
    return rev;
}

void MAC_API mac_encoder_reset(mac_encoder_t* enc) {
    mac_encode_levels_e level;
    if (MAC_UNLIKELY(!enc)) return;
    mac_free(c_byte_array_steal(enc->sink, NULL));
    mac_encoder_reset_core(enc);
    level = enc->compression_level;
    memset(&enc->cfg, 0, sizeof(mac_encoder_config_t));
    enc->compression_level = level;
    enc->cfg.samples_per_block = mac_frame_blocks_per_frame((uint16_t)(level ? level : MAC_ENCODE_LEVEL_NORMAL));
    enc->cfg.adpcm_bps = MAC_ENCODE_DEFAULT_ADPCM_BPS;
    enc->frames = 0;
    enc->state = E_ENCODER_STATE_PREPARE;
    if (enc->pull) {
        enc->handle.submit = mac_encoder_pull_submit_blocks_prepare;
        enc->pull->prev = 0;
    }
    else {
        enc->handle.submit = mac_encoder_push_submit_blocks_prepare;
    }
}

#pragma endregion // encoder
