#ifdef MAC_TEST_WAV
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "adpcm-lib.h"
#include "cter.h"
#include "inner.h"

#pragma region encoder
#pragma region encoder_private
#define mac_return_error_if_fail(expr, err, code) do { if (MAC_UNLIKELY(!(expr))) { mac_error_init((err), MAC_ERROR_DOMAIN_ENCODE, code, __func__); return false; } } while (0)
#define mac_return_error_if_true(expr, err, code) do { if (MAC_UNLIKELY(expr))    { mac_error_init((err), MAC_ERROR_DOMAIN_ENCODE, code, __func__); return false; } } while (0)
#define mac_set_error_and_return(err, code, val)  do { mac_error_init((err), MAC_ERROR_DOMAIN_ENCODE, code, __func__); return (val); } while (0)
#define mac_set_error(err, code)                   do { mac_error_init((err), MAC_ERROR_DOMAIN_ENCODE, code, __func__); } while (0)

#define MAC_ENCODE_DEFAULT_ADPCM_BPS 4u
#define MAC_ENCODE_DEFAULT_SAMPLES_PER_BLOCK 505u
#define DEF_ENCODE_BUFF_SIZE 4096u

typedef enum _mac_encoder_state {
    // E_ENCODER_STATE_NONE,
    E_ENCODER_STATE_PREPARE,
    E_ENCODER_STATE_WORKING,
    E_ENCODER_STATE_DONE
} mac_encoder_state_e;

typedef struct _mac_encoder_pull {
    mac_data_source_t src;  // 用户的数据源
    uint8_t* buff;
    uint32_t alloc; // buff 容量
    uint32_t prev;
    void* usd;
    
} mac_encoder_pull_t;

typedef struct _mac_encoder {
    mac_encoder_config_t cfg;
    typeof(&mac_encoder_submit_frames) submit;
    c_byte_array_t* sink;
    void* adpcm;
    mac_encoder_pull_t* pull;
    
    uint8_t* buff;
    uint64_t frames;
    uint32_t allocated;
    mac_encoder_state_e state;
    atomic_uint_fast32_t ref;
} mac_encoder_t;

#pragma region encoder_init

typedef struct _mac_pcm_wave_info {
    mac_wavefmt_t fmt;
    uint32_t data_offset;
    uint64_t total_pcm_frames;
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

#pragma region encoder_submit
#pragma region encoder_submit_push

static bool mac_encoder_push_submit_blocks_working(mac_encoder_t* enc, uint8_t** pcm, const uint8_t** blob, uint32_t* bytes, mac_error_t** err) {
    uint32_t available = *bytes / (uint32_t)enc->cfg.pcm_format.block_align;
    uint32_t blocks = available / enc->cfg.samples_per_block;
    uint32_t prev = enc->sink->len;
    const int16_t* curr = (const int16_t*)(*pcm);
    for (uint32_t i = 0; i < blocks; i++) {
        size_t wrote = enc->cfg.storage_block_align;
        if (MAC_UNLIKELY(!adpcm_encode_block_ex(enc->adpcm, enc->buff, &wrote, curr, (int)enc->cfg.samples_per_block, (int)enc->cfg.adpcm_bps))) {
            mac_set_error_and_return(err, MAC_ERROR_ENCODER_FRAME, false);
        }

        if (MAC_UNLIKELY(!c_byte_array_append(enc->sink, enc->buff, (uint32_t)wrote))) {
            mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, false);
        }

        enc->frames += enc->cfg.samples_per_block;
        curr += enc->cfg.samples_per_block * enc->cfg.pcm_format.channels;
    }
    *pcm = (uint8_t*)curr;
    *bytes = enc->sink->len - prev;
    if (blob && blocks)
        *blob = enc->sink->data + prev;
    return true;
}

static bool mac_encoder_push_submit_blocks_prepare(mac_encoder_t* enc, uint8_t** pcm, const uint8_t** blob, uint32_t* bytes, mac_error_t** err)
{
    mac_return_error_if_fail(enc && pcm && *pcm && bytes && *bytes, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(12 > *bytes, err, MAC_NEED_MORE_DATA);

    mac_pcm_wave_info_t info = {0};
    if (MAC_UNLIKELY(!misc_encoder_try_parse_header(*pcm, *bytes, &info, err))) return false;
    if (MAC_UNLIKELY(!mac_encoder_init_from_wave(enc, &info, err))) return false;

    if (enc->cfg.storage_block_align * info.fmt.channels > enc->allocated) {
        enc->allocated = enc->cfg.storage_block_align * info.fmt.channels;
        enc->buff = mac_realloc(enc->buff, enc->allocated);
    }

    uint32_t produced = 0;
    if (*bytes > info.data_offset) {
        uint8_t* curr = *pcm + info.data_offset;
        produced = *bytes - info.data_offset;
        if (!mac_encoder_push_submit_blocks_working(enc, &curr, blob, &produced, err)) return false;
        *pcm = curr;
    }

    *bytes = produced;
    enc->state = E_ENCODER_STATE_WORKING;
    enc->submit = mac_encoder_push_submit_blocks_working;
    return true;
}

static bool mac_encoder_push_finish(mac_encoder_t* enc, const uint8_t* blob, uint32_t* bytes, uint8_t** output, mac_error_t** err) {
    if (E_ENCODER_STATE_DONE != enc->state && blob && *bytes) {
        if (E_ENCODER_STATE_WORKING != enc->state) {
            mac_pcm_wave_info_t info = {0};
            if (MAC_LIKELY(misc_encoder_try_parse_header(blob, *bytes, &info, err))) {
                uint32_t align = (uint32_t)info.fmt.block_align;
                if (!align) align = (uint32_t)info.fmt.channels * sizeof(int16_t);
                uint32_t available = ceilf((float)(*bytes - info.data_offset) / (float)align) * align;
                uint8_t* curr = (uint8_t*)blob + info.data_offset;
                if (MAC_LIKELY(mac_encoder_push_submit_blocks_working(enc, &curr, NULL, &available, err)))
                    goto out;
            }
            return false;
        }
        uint32_t align = enc->cfg.pcm_format.block_align;
        if (MAC_UNLIKELY(!align)) align = enc->cfg.pcm_format.channels * sizeof(int16_t);
        uint32_t available = ceilf((float)*bytes / (float)align) * align;
        uint8_t* curr = (uint8_t*)blob;
        if (MAC_UNLIKELY(!mac_encoder_push_submit_blocks_working(enc, &curr, NULL, &available, err)))
            return false;
    }
out:
    if (!output) {
        *bytes = enc->sink->len;
        enc->state = E_ENCODER_STATE_DONE;
        return true;
    }
    *output = c_byte_array_steal(enc->sink, bytes);
    enc->submit = mac_encoder_push_submit_blocks_prepare;
    enc->state = E_ENCODER_STATE_PREPARE;
    enc->frames = 0;
    return true;
}

#pragma endregion // encoder_submit_push
#pragma region encoder_submit_pull

static bool mac_encoder_pull_ensure_capacity(mac_encoder_pull_t* pull, uint32_t bytes, mac_error_t** err)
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

static void mac_encoder_pull_compact(mac_encoder_pull_t* pull, uint8_t* curr, uint32_t available)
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

static bool mac_encoder_pull_submit_blocks_working(mac_encoder_t* enc, uint8_t** unused, const uint8_t** blob, uint32_t* bytes, mac_error_t** err) {
    (void)unused;
    mac_encoder_pull_t* pull = enc->pull;
    if (MAC_UNLIKELY(!mac_encoder_pull_ensure_capacity(pull, *bytes + pull->prev, err)))
        return false;
    uint8_t* curr = pull->buff;
    int64_t read = pull->src.read(curr + pull->prev, *bytes, enc->pull->usd);
    if (MAC_LIKELY(read > 0)) {
        uint32_t available = (uint32_t)read + pull->prev;
        uint32_t produced = available;
        if (MAC_LIKELY(mac_encoder_push_submit_blocks_working(enc, &curr, blob, &produced, err))) {
            mac_encoder_pull_compact(pull, curr, available);
            *bytes = produced;
            return true;
        }
    }
    
    return false;
}

static bool mac_encoder_pull_submit_blocks_prepare(mac_encoder_t* enc, uint8_t** unused, const uint8_t** blob, uint32_t* bytes, mac_error_t** err) {
    (void)unused;
    mac_encoder_pull_t* pull = enc->pull;
    if (MAC_UNLIKELY(!mac_encoder_pull_ensure_capacity(pull, *bytes, err)))
        return false;
    uint8_t* curr = pull->buff;
    int64_t read = pull->src.read(curr, *bytes, pull->usd);
    if (MAC_LIKELY(read > 0)) {
        uint32_t available = (uint32_t)read;
        uint32_t produced = available;
        if (MAC_LIKELY(mac_encoder_push_submit_blocks_prepare(enc, &curr, blob, &produced, err))) {
            mac_encoder_pull_compact(pull, curr, available);
            *bytes = produced;
            enc->submit = mac_encoder_pull_submit_blocks_working;
            return true;
        }
    }
    return false;
}

static void mac_encoder_pull_finish(mac_encoder_t* enc, uint32_t* bytes, uint8_t** output, mac_error_t** err) {
    while (E_ENCODER_STATE_DONE != enc->state) {
        uint32_t size = DEF_ENCODE_BUFF_SIZE;
        if (!enc->submit(enc, NULL, NULL, &size, err)) break;
    }

    if (!output) {
        *bytes = enc->sink->len;
        enc->state = E_ENCODER_STATE_DONE;
        return;
    }
    
    *output = c_byte_array_steal(enc->sink, bytes);
    enc->submit = mac_encoder_pull_submit_blocks_prepare;
    enc->state = E_ENCODER_STATE_PREPARE;
    enc->pull->prev = 0;
    enc->frames = 0;
}

static void mac_encoder_pull_free(mac_encoder_pull_t* pull) {
    if (MAC_UNLIKELY(!pull)) return;
    if (pull->src.close) pull->src.close(pull->usd);
    mac_free(pull->buff);
    mac_free(pull);
}

static mac_encoder_pull_t* mac_encoder_pull_new(const mac_data_source_t* src, void* usd) {
    mac_encoder_pull_t* pull = mac_malloc0(sizeof(mac_encoder_pull_t));
    memcpy(pull, src, sizeof(mac_data_source_t));
    pull->buff = mac_malloc(DEF_ENCODE_BUFF_SIZE);
    pull->alloc = DEF_ENCODE_BUFF_SIZE;
    pull->usd = usd;
    return pull;
}

#pragma endregion // encoder_submit_pull
#pragma endregion // encoder_submit
static bool mac_encoder_init_config(mac_encoder_t* enc, const mac_wavefmt_t* fmt, mac_error_t** err)
{
    mac_return_error_if_fail(enc && fmt, err, MAC_ERROR_BAD_PARAMETER);
    mac_return_error_if_true(MAC_WAVE_TYPE_PCM != fmt->format, err, MAC_ERROR_INVALID_INPUT_FILE);
    mac_return_error_if_fail(fmt->channels && fmt->samples_per_sec, err, MAC_ERROR_BAD_PARAMETER);

    memcpy(&enc->cfg.pcm_format, fmt, sizeof(mac_wavefmt_t));

    uint16_t align = (uint16_t)(fmt->channels * sizeof(int16_t));
    if (!enc->cfg.pcm_format.block_align)
        enc->cfg.pcm_format.block_align = align;
    mac_return_error_if_true(enc->cfg.pcm_format.block_align != align, err, MAC_ERROR_INVALID_INPUT_FILE);

    uint32_t rate = (uint32_t)fmt->samples_per_sec * align;
    if (!enc->cfg.pcm_format.avg_bytes_per_sec)
        enc->cfg.pcm_format.avg_bytes_per_sec = rate;
    mac_return_error_if_true(enc->cfg.pcm_format.avg_bytes_per_sec != rate, err, MAC_ERROR_INVALID_INPUT_FILE);

    if (!enc->cfg.samples_per_block)
        enc->cfg.samples_per_block = MAC_ENCODE_DEFAULT_SAMPLES_PER_BLOCK;
    if (!enc->cfg.adpcm_bps)
        enc->cfg.adpcm_bps = MAC_ENCODE_DEFAULT_ADPCM_BPS;
    mac_return_error_if_true(2 > enc->cfg.adpcm_bps || 5 < enc->cfg.adpcm_bps, err, MAC_ERROR_INVALID_INPUT_FILE);

    uint32_t storage = (uint32_t)adpcm_sample_count_to_block_size((int)enc->cfg.samples_per_block, (int)fmt->channels, (int)enc->cfg.adpcm_bps);
    mac_return_error_if_true(!storage || UINT16_MAX < storage, err, MAC_ERROR_INVALID_INPUT_FILE);

    if (!enc->cfg.storage_block_align)
        enc->cfg.storage_block_align = (uint16_t)storage;
    mac_return_error_if_true(enc->cfg.storage_block_align != storage, err, MAC_ERROR_BAD_PARAMETER);

    return true;
}

static bool mac_encoder_init_from_wave(mac_encoder_t* enc, const mac_pcm_wave_info_t* info, mac_error_t** err)
{
    mac_return_error_if_fail(enc && info, err, MAC_ERROR_BAD_PARAMETER);
    if (MAC_UNLIKELY(!mac_encoder_init_config(enc, &info->fmt, err))) return false;
    if (!enc->cfg.total_pcm_frames)
        enc->cfg.total_pcm_frames = info->total_pcm_frames;

    if (!enc->adpcm) {
        enc->adpcm = adpcm_create_context((int)enc->cfg.pcm_format.channels, (int)enc->cfg.pcm_format.samples_per_sec, 0, NOISE_SHAPING_STATIC);
        mac_return_error_if_fail(enc->adpcm, err, MAC_ERROR_INSUFFICIENT_MEMORY);
    }
    return true;
}

static bool mac_encoder_init_core(mac_encoder_t* enc, const mac_encoder_config_t* cfg, mac_error_t** err) {
    if (cfg) {
        memcpy(&enc->cfg, cfg, sizeof(mac_encoder_config_t));
        if (MAC_UNLIKELY(!mac_encoder_init_config(enc, &cfg->pcm_format, err)))
            return false;
        enc->adpcm = adpcm_create_context((int)enc->cfg.pcm_format.channels, (int)enc->cfg.pcm_format.samples_per_sec, 0, NOISE_SHAPING_STATIC);
        if (MAC_UNLIKELY(!enc->adpcm)) {
            mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, false);
        }
        enc->allocated = misc_maxu(DEF_ENCODE_BUFF_SIZE, enc->cfg.storage_block_align);
        
        // enc->encode = mac_encoder_encode_blocks_working;
    }
    else {
        enc->cfg.samples_per_block = MAC_ENCODE_DEFAULT_SAMPLES_PER_BLOCK;
        enc->cfg.adpcm_bps = MAC_ENCODE_DEFAULT_ADPCM_BPS;
        enc->allocated = DEF_ENCODE_BUFF_SIZE;
    }

    enc->buff = mac_malloc(enc->allocated);
    mac_return_error_if_fail(enc->buff, err, MAC_ERROR_INSUFFICIENT_MEMORY);

    enc->sink = c_byte_array_new();
    if (MAC_UNLIKELY(!enc->sink)) {
        mac_free(enc->buff);
        mac_set_error_and_return(err, MAC_ERROR_INSUFFICIENT_MEMORY, false);
    }
    atomic_init(&enc->ref, 1u);
    return true;
}

static mac_encoder_t* mac_encoder_init_push(mac_encoder_t* enc, const mac_encoder_config_t* cfg, mac_error_t** err) {
    if (MAC_UNLIKELY(!enc)) return NULL;
    if (MAC_LIKELY(mac_encoder_init_core(enc, cfg, err))) {
        if (cfg)
            enc->submit = mac_encoder_push_submit_blocks_working;
        else
            enc->submit = mac_encoder_push_submit_blocks_prepare;
        return enc;
    }
    mac_free(enc);
    return NULL;
}

static mac_encoder_t* mac_encoder_init_pull(mac_encoder_t* enc, const mac_encoder_config_t* cfg, const mac_data_source_t* src, void* usd, mac_error_t** err) {
    if (MAC_UNLIKELY(!enc)) return NULL;
    if (src->open && !src->open(usd)) {
        mac_set_error(err, MAC_ERROR_OPERATION_FAILED);
        goto out;
    }
    if (MAC_LIKELY(mac_encoder_init_core(enc, cfg, err))) {
        if (cfg)
            enc->submit = mac_encoder_pull_submit_blocks_working;
        else
            enc->submit = mac_encoder_pull_submit_blocks_prepare;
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
    c_byte_array_unref(enc->sink);
    mac_free(enc->buff);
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
//  默认 push 模型
//  用户通过 mac_encoder_submit_frames 提供 PCM 数据源
//  首次调用 mac_encoder_submit_frames 时将探测 PCM 格式
mac_encoder_t* MAC_API mac_encoder_new()
{
    return mac_encoder_new_full(NULL, NULL, NULL, NULL);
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
    memcpy(wfe, &enc->cfg.pcm_format, sizeof(mac_wavefmt_t));
    return true;
}

//
//  推
//  prepare:
//  尝试从 *pcm 中大小为 *bytes 的数据中解释 pcm 头。成功进入 working，失败返回 false
//  working:
//  将 *pcm 中大小为 *bytes 的数据编码为 adpcm，保存到 sink 中，修改 *bytes 的值为本次产物大小并移动 *pcm 本次消费的大小。如果 bolb 存在，修改此指针指向 sink 中本次产物
//
//  推挽
//  prepare:
//  使用用户注册的 read 读取 *bytes 大小的数据并尝试解析 pcm 头。成功进入 working，失败返回 false
//  working:
//  使用用户注册的 read 读取 *bytes 大小的数据缓存并编码为 adpcm，保存到 sink 中
//  pcm 参数将忽略，不足 1 帧大小的数据将保留，其它同上
bool MAC_API mac_encoder_submit_frames(mac_encoder_t* enc, uint8_t** pcm, const uint8_t** blob, uint32_t* bytes, mac_error_t** err)
{
    mac_return_error_if_fail(enc && pcm && bytes && *bytes, err, MAC_ERROR_BAD_PARAMETER);
    return enc->submit(enc, pcm, blob, bytes, err);
}

//
//  推
//  如果 blob 存在，将此指针指向的大小至少为 *bytes 的数据编码附加到缓存数据中。注意：会读取超过 *bytes 的大小以凑满 1 帧
//  移动所有缓存数据到 *output，修改 *bytes 的值为缓存数据的大小，然后重置状态
//
//  推挽
//  循环调用用户注册的 read 读取数据块直到此函数返回 <=0
//  将忽略 blob 参数和 *bytes 的值
//  其它行为同上
bool MAC_API mac_encoder_finish(mac_encoder_t* enc, const uint8_t* blob, uint32_t* bytes, uint8_t** output, mac_error_t** err)
{
    mac_return_error_if_fail(enc && bytes, err, MAC_ERROR_BAD_PARAMETER);
    // mac_return_error_if_fail(enc->state, err, MAC_ERROR_OPERATION_FAILED);
    if (enc->pull) 
        mac_encoder_pull_finish(enc, bytes, output, err);
    else if (!mac_encoder_push_finish(enc, blob, bytes, output, err))
        return false;

    adpcm_free_context(enc->adpcm); // 例外：adpcm 保存了特定 pcm 格式，在此释放
    enc->adpcm = NULL;
    return true;
}

void MAC_API mac_encoder_reset_cache(mac_encoder_t* enc) {
    mac_free(c_byte_array_steal(enc->sink, NULL));
    if (enc->pull) {
        enc->pull->prev = 0;
    }
    enc->frames = 0;
}

void MAC_API mac_encoder_reset_all(mac_encoder_t* enc) {
    mac_encoder_reset_cache(enc);
    memset(enc, 0, sizeof(mac_encoder_config_t));
    enc->state = E_ENCODER_STATE_PREPARE;
}

#pragma endregion // encoder

#endif // MAC_TEST_WAV