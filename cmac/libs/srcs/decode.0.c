#ifdef MAC_TEST_WAV
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "adpcm-lib.h"
#include "cter.h"
#include "inner.h"
// #include "maclite.h"
#pragma region decoder
#pragma region decoder_private

#define mac_return_error_if_fail(expr, err, code) do { if (MAC_UNLIKELY(!(expr))) { mac_error_init((err), MAC_ERROR_DOMAIN_DECODE, code, __func__); return false; } } while (0)
#define mac_return_error_if_true(expr, err, code) do { if (MAC_UNLIKELY(expr))    { mac_error_init((err), MAC_ERROR_DOMAIN_DECODE, code, __func__); return false; } } while (0)
#define mac_set_error_and_return(err, code, val)  do { mac_error_init((err), MAC_ERROR_DOMAIN_DECODE, code, __func__); return (val); } while (0)
#define mac_set_error(err, code)                   do { mac_error_init((err), MAC_ERROR_DOMAIN_DECODE, code, __func__); } while (0)

#define DEF_DECODE_BUFF_SIZE 4096u
// #define DEF_DECODE_BUFF_SIZE 8192u

typedef enum _mac_decoder_state {
    // E_DECODER_STATE_PREPARE,
    E_DECODER_STATE_PREPARE,
    E_DECODER_STATE_WORKING,
    E_DECODER_STATE_DONE
} mac_decoder_state_e;

typedef struct _mac_decoder_pull {
    mac_data_source_t src;
    uint8_t* buff;
    uint32_t alloc;
    uint32_t prev;
    void* usd;
} mac_decoder_pull_t;

typedef struct _wave_info {
    mac_wavefmt_t storage_format;    // fmt chunk 解析得到的"存储层"格式（block_align/bits/avg_rate 取 ADPCM 值；format 字段被强制写为 PCM，与 storage_tag 不一致，慎用 format 字段判类型）
    mac_wavefmt_t pcm_format;        // 解码输出的目标 PCM 格式（固定 PCM=1、16bit、block_align = channels*2；供编码器/用户接口对齐输入输出格式）
    uint64_t total_pcm_frames;       // 解码后 PCM 总帧数；优先取 fact chunk，否则用 data_bytes / storage_format.block_align * samples_per_block 估算
    uint32_t data_offset;            // data chunk 数据体相对输入 buffer 起点的字节偏移（= chunk 头后 8 字节）；0 表示尚未定位
    uint16_t storage_tag;            // fmt+8 处的 WAVE 格式 tag（0x0011 = IMA ADPCM 等）；判断存储类型的唯一可靠字段
    uint16_t samples_per_block;      // fmt+26 处每个 ADPCM block 含多少 PCM 帧（IMA ADPCM 通常 505，或 505*N）
} wave_info_t;

typedef struct _mac_decoder {
    wave_info_t wave;
    typeof(&mac_decoder_submit_frames) submit;
    c_byte_array_t* sink;
    mac_decoder_pull_t* pull;

    uint8_t* buff;
    uint64_t frames;
    uint32_t allocated;
    mac_decoder_state_e state;
    atomic_uint_fast32_t ref;
} mac_decoder_t;

#pragma region decoder_init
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

#pragma region decoder_submit
#pragma region decoder_submit_push
static bool mac_decoder_push_submit_blocks_working(mac_decoder_t* dec, uint8_t** blob, const uint8_t** pcm, uint32_t* bytes, mac_error_t** err) {
    uint32_t src_align = dec->wave.storage_format.block_align;
    uint32_t tar_align = dec->wave.pcm_format.block_align;
    uint32_t channels = dec->wave.storage_format.channels;

    uint32_t prev = dec->sink->len;
    uint8_t* curr = *blob;
    uint32_t consumed = 0;

    while (consumed + src_align <= *bytes) {
        int frames = adpcm_decode_block_ex((int16_t*)dec->buff, curr, src_align, (int)channels, 4);
        if (MAC_UNLIKELY(frames <= 0)) {
            mac_set_error_and_return(err, MAC_ERROR_DECODER_FRAME, false);
        }
        uint32_t produced = (uint32_t)frames * tar_align;
        if (dec->wave.total_pcm_frames) {
            uint32_t remaining = 0;
            if (dec->wave.total_pcm_frames > dec->frames)
                remaining = dec->wave.total_pcm_frames - dec->frames;
            if (remaining * tar_align < produced)
                produced = remaining * tar_align;
        }

        if (MAC_UNLIKELY(!c_byte_array_append(dec->sink, dec->buff, produced))) {
            mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, false);
        }

        dec->frames += produced / tar_align;
        consumed += src_align;
        curr += src_align;
    }

    *blob = curr;
    *bytes = dec->sink->len - prev;
    if (pcm && consumed)
        *pcm = dec->sink->data + prev;
    return true;
}

static bool mac_decoder_push_submit_blocks_prepare(mac_decoder_t* dec, uint8_t** blob, const uint8_t** pcm, uint32_t* bytes, mac_error_t** err) {
    mac_return_error_if_fail(12 < *bytes, err, MAC_NEED_MORE_DATA);
    wave_info_t info = {0};
    if (MAC_UNLIKELY(!misc_decoder_try_parse_header(*blob, *bytes, &info, err)))
        return false;

    memcpy(&dec->wave, &info, sizeof(wave_info_t));
    uint32_t allocated = info.samples_per_block * info.pcm_format.bits_per_sample * info.pcm_format.channels;
    if (allocated > dec->allocated) {
        dec->allocated = allocated;
        dec->buff = mac_realloc(dec->buff, dec->allocated);
    }
    uint32_t produced = 0;
    if (*bytes > info.data_offset) {
        uint8_t* curr = *blob + info.data_offset;
        produced = *bytes - info.data_offset;
        if (MAC_UNLIKELY(!mac_decoder_push_submit_blocks_working(dec, &curr, pcm, &produced, err)))
            return false;
        *blob = curr;
    }

    *bytes = produced;
    dec->submit = mac_decoder_push_submit_blocks_working;
    dec->state = E_DECODER_STATE_WORKING;
    return true;
}

static bool mac_decoder_push_finish(mac_decoder_t* dec, const uint8_t* blob, uint32_t* bytes, uint8_t** output, mac_error_t** err)
{
    if (E_DECODER_STATE_DONE != dec->state && blob && *bytes) {
        if (E_DECODER_STATE_WORKING != dec->state) {
            wave_info_t info = {0};
            if (MAC_LIKELY(misc_decoder_try_parse_header(blob, *bytes, &info, err))) {
                uint32_t align = (uint32_t)info.storage_format.block_align;
                if (MAC_UNLIKELY(!align)) align = (uint32_t)info.pcm_format.channels * sizeof(int16_t);
                uint32_t allocated = info.samples_per_block * info.pcm_format.bits_per_sample * info.pcm_format.channels;
                uint32_t available = ceilf((float)(*bytes - info.data_offset) / (float)align) * align;
                uint8_t* curr = (uint8_t*)blob + info.data_offset;
                if (allocated > dec->allocated) {
                    dec->allocated = allocated;
                    dec->buff = mac_realloc(dec->buff, dec->allocated);
                }
                if (MAC_LIKELY(mac_decoder_push_submit_blocks_working(dec, &curr, NULL, &available, err)))
                    goto out;
            }
            return false;
        }
        uint32_t align = (uint32_t)dec->wave.storage_format.block_align;
        if (MAC_UNLIKELY(!align)) align = (uint32_t)dec->wave.pcm_format.channels * sizeof(int16_t);
        uint32_t available = ceilf((float)(*bytes) / (float)align) * align;
        uint8_t* curr = (uint8_t*)blob;
        if (MAC_UNLIKELY(!mac_decoder_push_submit_blocks_working(dec, &curr, NULL, &available, err)))
            return false;
    }
out:
    if (!output) {
        *bytes = dec->sink->len;
        dec->state = E_DECODER_STATE_DONE;
        return true;
    }

    *output = c_byte_array_steal(dec->sink, bytes);
    dec->submit = mac_decoder_push_submit_blocks_prepare;
    dec->state = E_DECODER_STATE_PREPARE;
    dec->frames = 0;
    return true;
}

#pragma endregion // decoder_submit_push
#pragma region decoder_submit_pull

static bool mac_decoder_pull_ensure_capacity(mac_decoder_pull_t* pull, uint32_t bytes, mac_error_t** err)
{
    mac_return_error_if_fail(pull, err, MAC_ERROR_BAD_PARAMETER);
    if (pull->alloc < bytes) {
        uint8_t* buff = mac_realloc(pull->buff, bytes);
        mac_return_error_if_fail(buff, err, MAC_ERROR_INSUFFICIENT_MEMORY);
        pull->buff = buff;
        pull->alloc = bytes;
    }
    return true;
}

static void mac_decoder_pull_compact(mac_decoder_pull_t* pull, uint8_t* curr, uint32_t available)
{
    uint32_t consumed = (uint32_t)(curr - pull->buff);
    if (MAC_UNLIKELY(available < consumed))
        consumed = available;
    pull->prev = available - consumed;
    if (pull->prev)
        memmove(pull->buff, curr, pull->prev);
    // if (consumed)
    //     memset(pull->buff + pull->prev, 0, consumed);
}

static bool mac_decoder_pull_submit_blocks_working(mac_decoder_t* dec, uint8_t** unused, const uint8_t** pcm, uint32_t* bytes, mac_error_t** err)
{
    (void)unused;
    mac_decoder_pull_t* pull = dec->pull;
    if (MAC_UNLIKELY(!mac_decoder_pull_ensure_capacity(pull, *bytes + pull->prev, err)))
        return false;

    uint8_t* curr = pull->buff;
    int64_t read = pull->src.read(curr + pull->prev, *bytes, pull->usd);
    if (MAC_LIKELY(read > 0)) {
        uint32_t available = (uint32_t)read + pull->prev;
        uint32_t produced = available;
        if (MAC_LIKELY(mac_decoder_push_submit_blocks_working(dec, &curr, pcm, &produced, err))) {
            mac_decoder_pull_compact(pull, curr, available);
            *bytes = produced;
            return true;
        }
    }
    return false;
}

static bool mac_decoder_pull_submit_blocks_prepare(mac_decoder_t* dec, uint8_t** unused, const uint8_t** pcm, uint32_t* bytes, mac_error_t** err)
{
    (void)unused;
    mac_decoder_pull_t* pull = dec->pull;
    if (MAC_UNLIKELY(!mac_decoder_pull_ensure_capacity(pull, *bytes, err)))
        return false;
    uint8_t* curr = pull->buff;
    int64_t read = pull->src.read(curr, *bytes, pull->usd);
    if (MAC_LIKELY(read > 0)) {
        uint32_t available = (uint32_t)read;
        uint32_t produced = available;
        if (MAC_LIKELY(mac_decoder_push_submit_blocks_prepare(dec, &curr, pcm, &produced, err))) {
            mac_decoder_pull_compact(pull, curr, available);
            *bytes = produced;
            dec->submit = mac_decoder_pull_submit_blocks_working;
            return true;
        }
    }
    return false;
}

static void mac_decoder_pull_finish(mac_decoder_t* dec, uint32_t* bytes, uint8_t** output, mac_error_t** err)
{
    mac_return_if_fail(dec->state);
    while (E_DECODER_STATE_DONE != dec->state) {
        uint32_t size = DEF_DECODE_BUFF_SIZE;
        if (!dec->submit(dec, NULL, NULL, &size, err)) break;
    }

    if (!output) {
        *bytes = dec->sink->len;
        dec->state = E_DECODER_STATE_DONE;
        return;
    }

    *output = c_byte_array_steal(dec->sink, bytes);
    dec->submit = mac_decoder_pull_submit_blocks_prepare;
    dec->state = E_DECODER_STATE_PREPARE;
    dec->pull->prev = 0;
    dec->frames = 0;
    return;
}


#pragma endregion // decoder_submit_pull
#pragma endregion // decoder_submit
#pragma endregion // decoder_init

static void mac_decoder_pull_free(mac_decoder_pull_t* pull)
{
    if (!pull)
        return;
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


#pragma endregion // decoder_private

void MAC_API mac_decoder_free(mac_decoder_t* dec)
{
    if (MAC_UNLIKELY(!dec)) return;
    mac_decoder_pull_free(dec->pull);
    c_byte_array_unref(dec->sink);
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

static bool mac_decoder_init_core(mac_decoder_t* dec, const mac_wavefmt_t* fmt, mac_error_t** err)
{
    if (fmt) {
        if (MAC_UNLIKELY(MAC_WAVE_TYPE_PCM != fmt->format)) {
            mac_set_error_and_return(err, MAC_ERROR_BAD_PARAMETER, false);
        }
        if (MAC_UNLIKELY(!fmt->channels || !fmt->samples_per_sec || !fmt->samples_per_block)) {
            mac_set_error_and_return(err, MAC_ERROR_BAD_PARAMETER, false);
        }
        if (MAC_UNLIKELY(MAC_WAVE_16BIT_PER_SAMPLE != fmt->bits_per_sample || (uint16_t)(fmt->channels * sizeof(int16_t)) != fmt->block_align)) {
            mac_set_error_and_return(err, MAC_ERROR_BAD_PARAMETER, false);
        }
        memcpy(&dec->wave.storage_format, fmt, sizeof(mac_wavefmt_t));
        memcpy(&dec->wave.pcm_format, fmt, sizeof(mac_wavefmt_t));
        dec->wave.samples_per_block = fmt->samples_per_block;
        dec->wave.pcm_format.avg_bytes_per_sec = fmt->samples_per_sec * fmt->block_align;
        dec->allocated = misc_maxu(DEF_DECODE_BUFF_SIZE, fmt->samples_per_block * fmt->bits_per_sample * fmt->channels);
    }
    else
        dec->allocated = DEF_DECODE_BUFF_SIZE;

    dec->buff = mac_malloc(dec->allocated);
    mac_return_error_if_fail(dec->buff, err, MAC_ERROR_INSUFFICIENT_MEMORY);

    dec->sink = c_byte_array_new();
    if (MAC_UNLIKELY(!dec->sink)) {
        mac_free(dec->buff);
        mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, false);
    }
    atomic_init(&dec->ref, 1u);
    return true;
}

static mac_decoder_t* mac_decoder_init_push(mac_decoder_t* dec, const mac_wavefmt_t* fmt, mac_error_t** err)
{
    if (MAC_UNLIKELY(!dec)) return NULL;
    if (MAC_LIKELY(mac_decoder_init_core(dec, fmt, err))) {
        if (fmt) {
            dec->submit = mac_decoder_push_submit_blocks_working;
            dec->state = E_DECODER_STATE_WORKING;
            return dec;
        }
        dec->submit = mac_decoder_push_submit_blocks_prepare;
        return dec;
    }
    mac_free(dec);
    return NULL;
}

static mac_decoder_t* mac_decoder_init_pull(mac_decoder_t* dec, const mac_wavefmt_t* fmt, const mac_data_source_t* src, void* usd, mac_error_t** err)
{
    if (MAC_UNLIKELY(!dec)) return NULL;
    if (src->open && !src->open(usd)) {
        mac_set_error(err, MAC_ERROR_OPERATION_FAILED);
        goto out;
    }
    if (MAC_LIKELY(mac_decoder_init_core(dec, fmt, err))) {
        if (fmt) {
            dec->submit = mac_decoder_pull_submit_blocks_working;
            dec->state = E_DECODER_STATE_WORKING;
        }
        else
            dec->submit = mac_decoder_pull_submit_blocks_prepare;
        dec->pull = mac_decoder_pull_new(src, usd);
        return dec;
    }
    if (src->close)
        src->close(usd);
out:
    mac_free(dec);
    return NULL;
}

mac_decoder_t* MAC_API mac_decoder_new_full(const mac_data_source_t* src, const mac_wavefmt_t* fmt, void* usd, mac_error_t** err)
{
    if (src) {
        if (MAC_UNLIKELY(!src->read)) {
            mac_set_error(err, MAC_ERROR_BAD_PARAMETER);
            return NULL;
        }
        return mac_decoder_init_pull(mac_malloc0(sizeof(mac_decoder_t)), fmt, src, usd, err);
    }
    return mac_decoder_init_push(mac_malloc0(sizeof(mac_decoder_t)), fmt, err);
}

mac_decoder_t* MAC_API mac_decoder_new_with_source(const mac_data_source_t* src, void* usd)
{
    return mac_decoder_new_full(src, NULL, usd, NULL);
}
/*
 * 默认 push 模型 decoder：内部装一个 push-source，调用方每次 submit_frames 时把 blob 灌入。
 */
mac_decoder_t* MAC_API mac_decoder_new()
{
    return mac_decoder_new_full(NULL, NULL, NULL, NULL);
}

mac_decoder_t* MAC_API mac_decoder_new_with_config(const mac_wavefmt_t* fmt, mac_error_t** err)
{
    return mac_decoder_new_full(NULL, fmt, NULL, err);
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
    mac_return_error_if_fail(dec && blob && bytes && *bytes, err, MAC_ERROR_BAD_PARAMETER);
    return dec->submit(dec, blob, pcm, bytes, err);
}

bool MAC_API mac_decoder_get_format(mac_decoder_t* dec, mac_wavefmt_t* wfe, mac_error_t** err)
{
    mac_return_error_if_fail(dec && wfe, err, MAC_ERROR_BAD_PARAMETER);
    memcpy(wfe, &dec->wave.pcm_format, sizeof(mac_wavefmt_t));
    return true;
}

/*
 * 解码收尾：
 *   - 若 blob != NULL && *bytes != 0：把尾段 ADPCM 灌进 decoder（截断块会被 working 跳过）；
 *   - output == NULL：仅查询已产 PCM 字节总数（写回 *bytes）；
 *   - output != NULL：从 sink 偷出数据交给调用方，输出弱引用 PCM；
 *                decoder 重置为 PREPARE 状态，等下一次 submit 可重新解析新流（仅 push 模型，
 *                对应 new_full/new_with_config 给的 fmt 不重置——与 encoder 行为对齐）。
 */
bool MAC_API mac_decoder_submit_finish(mac_decoder_t* dec, const uint8_t* blob, uint32_t* bytes, uint8_t** output, mac_error_t** err)
{
    mac_return_error_if_fail(dec && bytes, err, MAC_ERROR_BAD_PARAMETER);
    if (dec->pull) {
        mac_decoder_pull_finish(dec, bytes, output, err);
        return true;
    }
    return mac_decoder_push_finish(dec, blob, bytes, output, err);
}

void MAC_API mac_decoder_reset_cache(mac_decoder_t* dec) {
    mac_free(c_byte_array_steal(dec->sink, NULL));
    if (dec->pull) {
        dec->pull->prev = 0;
    }
    dec->frames = 0;
}

void MAC_API mac_decoder_reset_all(mac_decoder_t* dec) {
    mac_decoder_reset_cache(dec);
    memset(dec, 0, sizeof(wave_info_t));
    dec->state = E_DECODER_STATE_PREPARE;
}


#pragma endregion // decoder
#endif // MAC_TEST_WAV