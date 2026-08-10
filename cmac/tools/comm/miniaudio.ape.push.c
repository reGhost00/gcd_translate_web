#ifdef MAC_BUILD_WITH_PLAYER_PUSH
/*
This implements a data source that decodes APE (Monkey's Audio) streams via the
cmac push-mode decoder (mac_decoder_new + mac_decoder_submit_finish).

Init slurps the whole source stream and finishes it in one submit_finish call,
stealing the complete PCM buffer. Reads are O(1) slices of that buffer and
seek is a plain cursor move (no backend re-decode).

This object can be plugged into any `ma_data_source_*()` API and can also be used as a custom
decoding backend. See the custom_decoder example.

You need to include this file after miniaudio.h.
*/

#include <string.h>
#include <stdlib.h>
#include "miniaudio.extra.h"

static ma_result fu_ape_push_read_pcm_frames(void*, void*, ma_uint64, ma_uint64*);
static ma_result fu_ape_push_seek_to_pcm_frame(void*, ma_uint64);
static ma_result fu_ape_push_get_data_format(void*, ma_format*, ma_uint32*, ma_uint32*, ma_channel*, size_t);
static ma_result fu_ape_push_get_cursor_in_pcm_frames(void*, ma_uint64*);
static ma_result fu_ape_push_get_length_in_pcm_frames(void*, ma_uint64*);

static ma_data_source_vtable def_ape_push_ds_vtable = {
    fu_ape_push_read_pcm_frames,
    fu_ape_push_seek_to_pcm_frame,
    fu_ape_push_get_data_format,
    fu_ape_push_get_cursor_in_pcm_frames,
    fu_ape_push_get_length_in_pcm_frames
};

/* ---- file callbacks used by fu_decoder_ape_push_init_file ---- */

static ma_result fu_ape_push_file_read(void* usd, void* buffer, size_t size, size_t* bytesRead)
{
    FILE* f = (FILE*)usd;
    size_t br = fread(buffer, 1, size, f);
    *bytesRead = br;
    return (br == size || feof(f)) ? MA_SUCCESS : MA_IO_ERROR;
}

static ma_result fu_ape_push_file_seek(void* usd, ma_int64 offset, ma_seek_origin origin)
{
    FILE* f = (FILE*)usd;
    int whence = (ma_seek_origin_start == origin) ? SEEK_SET
                : (ma_seek_origin_end == origin) ? SEEK_END : SEEK_CUR;
    if (fseek(f, (long)offset, whence))
        return MA_ERROR;
    return MA_SUCCESS;
}

static ma_result fu_ape_push_file_tell(void* usd, ma_int64* position)
{
    long p = ftell((FILE*)usd);
    if (p < 0)
        return MA_ERROR;
    *position = (ma_int64)p;
    return MA_SUCCESS;
}

/* ---- init ---- */

#define FU_APE_PUSH_SLACK (64u)
#define FU_APE_PUSH_CHUNK (65536u)

/* Slurp the whole source stream into a malloc'd buffer (caller frees with
 * free()). Trailing slack bytes past EOF are zeroed so submit_finish's
 * read-ahead window never touches uninitialized memory. */
static ma_result fu_ape_push_slurp(ma_read_proc onRead, void* usd, uint8_t** out, uint32_t* outSize)
{
    uint32_t cap = FU_APE_PUSH_CHUNK;
    uint8_t* buff = (uint8_t*)malloc((size_t)cap + FU_APE_PUSH_SLACK);
    if (PR_UNLIKELY(!buff))
        return MA_OUT_OF_MEMORY;
    uint32_t fill = 0;
    for (;;) {
        size_t br = 0;
        if (PR_UNLIKELY(onRead(usd, buff + fill, cap - fill, &br))) {
            free(buff);
            return MA_IO_ERROR;
        }
        fill += (uint32_t)br;
        if (!br)
            break;
        if (fill == cap) {
            uint32_t ncap = cap * 2u;
            uint8_t* nb = (uint8_t*)realloc(buff, (size_t)ncap + FU_APE_PUSH_SLACK);
            if (PR_UNLIKELY(!nb)) {
                free(buff);
                return MA_OUT_OF_MEMORY;
            }
            buff = nb;
            cap = ncap;
        }
    }
    memset(buff + fill, 0, FU_APE_PUSH_SLACK);
    *out = buff;
    *outSize = fill;
    return MA_SUCCESS;
}

ma_result fu_decoder_ape_push_init(ma_read_proc onRead, ma_seek_proc onSeek, ma_tell_proc onTell, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_ape_push_t* ape, void* usd)
{
    (void)alloc;
    ma_result res;
    mac_error_t* err = NULL;

    ma_data_source_config dataSourceConfig = ma_data_source_config_init();
    dataSourceConfig.vtable = &def_ape_push_ds_vtable;
    memset(ape, 0, sizeof(fu_custom_decoder_ape_push_t));
    if (ma_format_f32 == config->preferredFormat || ma_format_s16 == config->preferredFormat)
        ape->format = config->preferredFormat;
    else
        ape->format = ma_format_f32;

    if ((res = ma_data_source_init(&dataSourceConfig, &ape->ds)))
        return res;
    ape->onRead = onRead;
    ape->onSeek = onSeek;
    ape->onTell = onTell;
    ape->usd = usd;

    uint8_t* buff = NULL;
    uint32_t buffSize = 0;
    if (PR_UNLIKELY((res = fu_ape_push_slurp(onRead, usd, &buff, &buffSize))))
        goto ape_fail;

    mac_decoder_t* dec = mac_decoder_new();
    if (PR_UNLIKELY(!dec)) {
        free(buff);
        goto ape_fail;
    }

    /* Single-shot batch: parses the header and decodes the whole stream. */
    uint32_t n = buffSize;
    if (PR_UNLIKELY(!mac_decoder_submit_finish(dec, buff, &n, NULL, &err)))
        goto ape_fail2;

    mac_wavefmt_t wfe;
    if (PR_UNLIKELY(!mac_decoder_get_format(dec, &wfe, NULL)) || !wfe.channels || !wfe.samples_per_sec)
        goto ape_fail2;
    uint64_t frames = 0;
    if (PR_UNLIKELY(!mac_decoder_get_frames(dec, &frames, NULL)))
        goto ape_fail2;

    /* Steal the complete PCM buffer (owned; release with mac_misc_free). */
    n = 0;
    uint8_t* out = NULL;
    if (PR_UNLIKELY(!mac_decoder_submit_finish(dec, NULL, &n, &out, &err) || !out || !n))
        goto ape_fail2;
    ape->pcm = out;
    ape->pcm_bytes = n;
    ape->channels = wfe.channels;
    ape->sample_rate = wfe.samples_per_sec;
    {
        uint64_t capFrames = n / ((uint64_t)wfe.channels * 2u);
        ape->total = frames < capFrames ? frames : capFrames;
    }
    mac_decoder_free(dec);
    free(buff);
    return MA_SUCCESS;

ape_fail2:
    if (err) {
        mac_error_print_and_free(err);
        err = NULL;
    }
    mac_decoder_free(dec);
    free(buff);
ape_fail:
    if (ape->pcm)
        mac_misc_free(ape->pcm);
    ma_data_source_uninit(&ape->ds);
    memset(ape, 0, sizeof(fu_custom_decoder_ape_push_t));
    return MA_INVALID_FILE;
}

ma_result fu_decoder_ape_push_init_file(const char* path, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_ape_push_t* ape)
{
    FILE* f = fopen(path, "rb");
    if (!f)
        return MA_INVALID_FILE;
    ma_result res = fu_decoder_ape_push_init(fu_ape_push_file_read, fu_ape_push_file_seek, fu_ape_push_file_tell, config, alloc, ape, f);
    if (res) {
        fclose(f);
        return res;
    }
    ape->file = f;
    return MA_SUCCESS;
}

void fu_decoder_ape_push_uninit(fu_custom_decoder_ape_push_t* ape, const ma_allocation_callbacks* alloc)
{
    (void)alloc;
    if (ape->file)
        fclose(ape->file);
    if (ape->pcm)
        mac_misc_free(ape->pcm);
    ma_data_source_uninit(&ape->ds);
}

/* ---- data source hooks ---- */

static ma_result fu_ape_push_get_data_format(void* usd, ma_format* format, ma_uint32* channels, ma_uint32* sampleRate, ma_channel* channelMap, size_t channelMapCap)
{
    fu_custom_decoder_ape_push_t* ape = (fu_custom_decoder_ape_push_t*)usd;
    if (format)
        *format = ape->format;
    if (channels)
        *channels = ape->channels;
    if (sampleRate)
        *sampleRate = ape->sample_rate;
    if (channelMap) {
        memset(channelMap, 0, sizeof(ma_channel) * channelMapCap);
        ma_channel_map_init_standard(ma_standard_channel_map_default, channelMap, channelMapCap, ape->channels);
    }
    return MA_SUCCESS;
}

static ma_result fu_ape_push_read_pcm_frames(void* usd, void* framesOut, ma_uint64 framesCount, ma_uint64* framesRead)
{
    if (!framesCount)
        return MA_INVALID_ARGS;
    if (framesRead)
        *framesRead = 0;
    fu_custom_decoder_ape_push_t* ape = (fu_custom_decoder_ape_push_t*)usd;
    if (!ape->pcm_bytes || !ape->channels)
        return MA_INVALID_OPERATION;

    uint32_t bytesPerFrame = ape->channels * 2u;
    if (ape->cursor >= ape->total)
        return MA_AT_END;

    ma_uint64 avail = ape->total - ape->cursor;
    ma_uint64 take = framesCount < avail ? framesCount : avail;
    const uint8_t* src = ape->pcm + (size_t)(ape->cursor * bytesPerFrame);
    if (ma_format_f32 == ape->format)
        mac_misc_wave_s16_to_f32((const int16_t*)src, (float*)framesOut, take, ape->channels);
    else
        memcpy(framesOut, src, (size_t)(take * bytesPerFrame));
    ape->cursor += take;

    if (framesRead)
        *framesRead = take;
    return MA_SUCCESS;
}

static ma_result fu_ape_push_seek_to_pcm_frame(void* usd, ma_uint64 frame_number)
{
    fu_custom_decoder_ape_push_t* ape = (fu_custom_decoder_ape_push_t*)usd;
    if (frame_number > ape->total)
        frame_number = ape->total;
    ape->cursor = frame_number;
    return MA_SUCCESS;
}

static ma_result fu_ape_push_get_cursor_in_pcm_frames(void* usd, ma_uint64* cursor)
{
    if (!(cursor && usd))
        return MA_INVALID_ARGS;
    fu_custom_decoder_ape_push_t* ape = (fu_custom_decoder_ape_push_t*)usd;
    *cursor = ape->cursor;
    return MA_SUCCESS;
}

static ma_result fu_ape_push_get_length_in_pcm_frames(void* usd, ma_uint64* length)
{
    if (!(length && usd))
        return MA_INVALID_ARGS;
    fu_custom_decoder_ape_push_t* ape = (fu_custom_decoder_ape_push_t*)usd;
    *length = ape->total;
    return MA_SUCCESS;
}
#endif