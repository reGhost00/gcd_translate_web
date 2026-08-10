#ifdef MAC_BUILD_WITH_PLAYER_PROCESS
/*
This implements a data source that decodes APE (Monkey's Audio) streams via the
cmac process-mode decoder (mac_decoder_process_frames, push-pull source).

This object can be plugged into any `ma_data_source_*()` API and can also be used as a custom
decoding backend. See the custom_decoder example.

You need to include this file after miniaudio.h.
*/

#include <string.h>
#include <stdlib.h>
#include "miniaudio.extra.h"

static ma_result fu_ape_read_pcm_frames(void*, void*, ma_uint64, ma_uint64*);
static ma_result fu_ape_seek_to_pcm_frame(void*, ma_uint64);
static ma_result fu_ape_get_data_format(void*, ma_format*, ma_uint32*, ma_uint32*, ma_channel*, size_t);
static ma_result fu_ape_get_cursor_in_pcm_frames(void*, ma_uint64*);
static ma_result fu_ape_get_length_in_pcm_frames(void*, ma_uint64*);

static ma_data_source_vtable def_ape_ds_vtable = {
    fu_ape_read_pcm_frames,
    fu_ape_seek_to_pcm_frame,
    fu_ape_get_data_format,
    fu_ape_get_cursor_in_pcm_frames,
    fu_ape_get_length_in_pcm_frames
};

/* ---- cmac pull source: bridge miniaudio read/seek/tell into mac_data_source_t ---- */

static int64_t fu_ape_callback__read(uint8_t* buff, uint64_t bytes, void* usd)
{
    size_t bytesRead;
    fu_custom_decoder_ape_t* ape = (fu_custom_decoder_ape_t*)usd;
    if (PR_UNLIKELY(ape->onRead(ape->usd, buff, (size_t)bytes, &bytesRead)))
        return -1;
    return (int64_t)bytesRead;
}

static int64_t fu_ape_callback__seek(uint64_t offset, mac_file_seek_e whence, void* usd)
{
    ma_seek_origin origin;
    fu_custom_decoder_ape_t* ape = (fu_custom_decoder_ape_t*)usd;
    if (MAC_FILE_SEEK_SET == whence)
        origin = ma_seek_origin_start;
    else if (MAC_FILE_SEEK_END == whence)
        origin = ma_seek_origin_end;
    else
        origin = ma_seek_origin_current;

    if (PR_UNLIKELY(!ape->onSeek || ape->onSeek(ape->usd, (ma_int64)offset, origin)))
        return -1;
    return (int64_t)offset;
}

static int64_t fu_ape_callback__query(void* usd)
{
    ma_int64 curr = 0, size = -1;
    fu_custom_decoder_ape_t* ape = (fu_custom_decoder_ape_t*)usd;
    if (PR_UNLIKELY(!ape->onTell || ape->onTell(ape->usd, &curr)))
        return -1;
    if (ape->onSeek && !ape->onSeek(ape->usd, 0, ma_seek_origin_end)) {
        ape->onTell(ape->usd, &size);
        ape->onSeek(ape->usd, curr, ma_seek_origin_start);
    }
    return size;
}

/* ---- file callbacks used by fu_decoder_ape_init_file ---- */

static ma_result fu_ape_file_read(void* usd, void* buffer, size_t size, size_t* bytesRead)
{
    FILE* f = (FILE*)usd;
    size_t br = fread(buffer, 1, size, f);
    *bytesRead = br;
    return (br == size || feof(f)) ? MA_SUCCESS : MA_IO_ERROR;
}

static ma_result fu_ape_file_seek(void* usd, ma_int64 offset, ma_seek_origin origin)
{
    FILE* f = (FILE*)usd;
    int whence = (ma_seek_origin_start == origin) ? SEEK_SET
                : (ma_seek_origin_end == origin) ? SEEK_END : SEEK_CUR;
    if (fseek(f, (long)offset, whence))
        return MA_ERROR;
    return MA_SUCCESS;
}

static ma_result fu_ape_file_tell(void* usd, ma_int64* position)
{
    long p = ftell((FILE*)usd);
    if (p < 0)
        return MA_ERROR;
    *position = (ma_int64)p;
    return MA_SUCCESS;
}

/* ---- init ---- */

static ma_result fu_ape_init_internal(const ma_decoding_backend_config* config, fu_custom_decoder_ape_t* ape)
{
    ma_data_source_config dataSourceConfig = ma_data_source_config_init();
    dataSourceConfig.vtable = &def_ape_ds_vtable;
    memset(ape, 0, sizeof(fu_custom_decoder_ape_t));
    if (ma_format_f32 == config->preferredFormat || ma_format_s16 == config->preferredFormat)
        ape->format = config->preferredFormat;
    else
        ape->format = ma_format_f32;

    return ma_data_source_init(&dataSourceConfig, &ape->ds);
}

ma_result fu_decoder_ape_init(ma_read_proc onRead, ma_seek_proc onSeek, ma_tell_proc onTell, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_ape_t* ape, void* usd)
{
    (void)alloc;
    ma_result res;
    mac_error_t* err = NULL;

    if ((res = fu_ape_init_internal(config, ape)))
        return res;
    ape->onRead = onRead;
    ape->onSeek = onSeek;
    ape->onTell = onTell;
    ape->usd = usd;

    mac_data_source_t src;
    memset(&src, 0, sizeof(src));
    src.read = fu_ape_callback__read;
    src.seek = fu_ape_callback__seek;
    src.query = fu_ape_callback__query;
    ape->dec = mac_decoder_new_with_source(&src, ape);
    if (!ape->dec)
        goto ape_fail;

    /* First call parses the container header (query mode, no PCM requested). */
    if (PR_UNLIKELY(!mac_decoder_process_frames(ape->dec, NULL, 0, NULL, NULL, &err)))
        goto ape_fail;
    if (PR_UNLIKELY(!mac_decoder_get_format(ape->dec, &ape->wfe, NULL)))
        goto ape_fail;
    ape->total = 0;
    mac_decoder_get_frames(ape->dec, &ape->total, NULL);

    return MA_SUCCESS;

ape_fail:
    if (err) {
        mac_error_print_and_free(err);
        err = NULL;
    }
    if (ape->dec) {
        mac_decoder_free(ape->dec);
        ape->dec = NULL;
    }
    ma_data_source_uninit(&ape->ds);
    memset(ape, 0, sizeof(fu_custom_decoder_ape_t));
    return MA_INVALID_FILE;
}

ma_result fu_decoder_ape_init_file(const char* path, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_ape_t* ape)
{
    FILE* f = fopen(path, "rb");
    if (!f)
        return MA_INVALID_FILE;
    ma_result res = fu_decoder_ape_init(fu_ape_file_read, fu_ape_file_seek, fu_ape_file_tell, config, alloc, ape, f);
    if (res) {
        fclose(f);
        return res;
    }
    ape->file = f;
    return MA_SUCCESS;
}

void fu_decoder_ape_uninit(fu_custom_decoder_ape_t* ape, const ma_allocation_callbacks* alloc)
{
    (void)alloc;
    if (ape->dec)
        mac_decoder_free(ape->dec);
    if (ape->file)
        fclose(ape->file);
    free(ape->sink);
    ma_data_source_uninit(&ape->ds);
}

/* ---- data source hooks ---- */

static ma_result fu_ape_get_data_format(void* usd, ma_format* format, ma_uint32* channels, ma_uint32* sampleRate, ma_channel* channelMap, size_t channelMapCap)
{
    fu_custom_decoder_ape_t* ape = (fu_custom_decoder_ape_t*)usd;
    if (format)
        *format = ape->format;
    if (channels)
        *channels = 0;
    if (sampleRate)
        *sampleRate = 0;
    if (!ape->dec)
        return MA_INVALID_OPERATION;
    if (channels)
        *channels = ape->wfe.channels;
    if (sampleRate)
        *sampleRate = ape->wfe.samples_per_sec;
    if (channelMap) {
        memset(channelMap, 0, sizeof(ma_channel) * channelMapCap);
        ma_channel_map_init_standard(ma_standard_channel_map_default, channelMap, channelMapCap, ape->wfe.channels);
    }
    return MA_SUCCESS;
}

#define APE_REFILL_INIT (64u * 1024u)

/* Private sentinel: the sink was grown, call fu_ape_refill_sink() again. */
#define FU_APE_NEED_MORE_SPACE ((ma_result)-200)

/* Decode into ape->sink until the next container block is available.
 * Returns bytes produced (0 at EOF), or one of MA_NEED_MORE_SPACE / MA_ERROR. */
static ma_result fu_ape_refill_sink(fu_custom_decoder_ape_t* ape, uint32_t* producedOut)
{
    *producedOut = 0;
    if (!ape->sink) {
        ape->sink = (uint8_t*)malloc(APE_REFILL_INIT);
        if (PR_UNLIKELY(!ape->sink))
            return MA_OUT_OF_MEMORY;
        ape->sink_cap = APE_REFILL_INIT;
    }
    /* Callers only refill when nothing is buffered (sink_read == sink_write). */
    if (ape->sink_read == ape->sink_write) {
        ape->sink_read = 0;
        ape->sink_write = 0;
    }
    uint32_t produced = ape->sink_cap - ape->sink_write;
    if (!produced) { /* buffer full (defensive; should be shadowed by NEED_MORE_SPACE) */
        uint8_t* nb = (uint8_t*)realloc(ape->sink, (size_t)ape->sink_cap * 2);
        if (PR_UNLIKELY(!nb))
            return MA_OUT_OF_MEMORY;
        ape->sink = nb;
        ape->sink_cap = (uint32_t)((size_t)ape->sink_cap * 2);
        produced = ape->sink_cap;
    }

    uint32_t out = produced;
    mac_error_t* err = NULL;
    if (mac_decoder_process_frames(ape->dec, NULL, 0, ape->sink + ape->sink_write, &out, &err)) {
        *producedOut = out;
        return MA_SUCCESS;
    }
    if (err && err->code == MAC_NEED_MORE_SPACE) {
        uint32_t need = out; /* required capacity for one container block */
        uint8_t* nb = (uint8_t*)realloc(ape->sink, ape->sink_write + (size_t)need);
        if (PR_UNLIKELY(!nb)) {
            mac_error_free(err);
            return MA_OUT_OF_MEMORY;
        }
        ape->sink = nb;
        ape->sink_cap = ape->sink_write + need;
        mac_error_free(err);
        return FU_APE_NEED_MORE_SPACE;
    }
#ifdef APE_TRACE
    if (err)
        fprintf(stderr, "[refill] non-space err code=%d produced=%u\n", err->code, produced);
    else
        fprintf(stderr, "[refill] decode failed w/o err\n");
#endif
    if (err)
        mac_error_free(err);
    return MA_AT_END;
}

static void fu_ape_deliver(fu_custom_decoder_ape_t* ape, void* framesOut, uint32_t frames, uint32_t channels)
{
    const uint8_t* src = ape->sink + ape->sink_read;
    size_t bytes = (size_t)frames * channels * 2;
    if (ma_format_f32 == ape->format)
        mac_misc_wave_s16_to_f32((const int16_t*)src, (float*)framesOut, frames, channels);
    else
        memcpy(framesOut, src, bytes);
    ape->sink_read += (uint32_t)bytes;
    if (ape->sink_read == ape->sink_write) {
        ape->sink_read = 0;
        ape->sink_write = 0;
    }
}

static ma_result fu_ape_read_pcm_frames(void* usd, void* framesOut, ma_uint64 framesCount, ma_uint64* framesRead)
{
    if (!framesCount)
        return MA_INVALID_ARGS;
    if (framesRead)
        *framesRead = 0;
    fu_custom_decoder_ape_t* ape = (fu_custom_decoder_ape_t*)usd;
    if (!ape->dec)
        return MA_INVALID_OPERATION;

    ma_uint32 channels = ape->wfe.channels;
    if (!channels)
        return MA_INVALID_FILE;
    uint32_t bytesPerFrame = channels * 2u; /* internal process sink is always s16 */

    uint64_t totalRead = 0;
    while (totalRead < framesCount) {
        uint32_t availFrames = (ape->sink_write - ape->sink_read) / bytesPerFrame;
        if (availFrames) {
            uint32_t take = (uint32_t)(framesCount - totalRead);
            if (take > availFrames)
                take = availFrames;
            fu_ape_deliver(ape, ma_offset_pcm_frames_ptr(framesOut, totalRead, ape->format, channels), take, channels);
            totalRead += take;
            continue;
        }

        /* sink exhausted: decode one more container block. */
        uint32_t produced = 0;
        ma_result res = fu_ape_refill_sink(ape, &produced);
        if (FU_APE_NEED_MORE_SPACE == res)
            continue; /* sink grew; retry */
        if (MA_SUCCESS != res && MA_AT_END != res) /* e.g. MA_OUT_OF_MEMORY */
            return res;
        if (!produced) {
            if (!totalRead)
                return MA_AT_END;
            break;
        }
        ape->sink_write += produced;
#ifdef APE_TRACE
        fprintf(stderr, "[read] refill produced=%u sink_read=%u sink_write=%u\n", produced, ape->sink_read, ape->sink_write);
#endif
    }

    if (framesRead)
        *framesRead = totalRead;
    ape->cursor += totalRead;
    return MA_SUCCESS;
}

/* Rewind the source and decode-and-discard until the requested PCM frame is
 * reached, so the next read starts exactly at `frame_number`. */
static ma_result fu_ape_seek_to_pcm_frame(void* usd, ma_uint64 frame_number)
{
    fu_custom_decoder_ape_t* ape = (fu_custom_decoder_ape_t*)usd;
    if (!ape->dec || !ape->onSeek)
        return MA_INVALID_OPERATION;

    if (PR_UNLIKELY(ape->onSeek(ape->usd, 0, ma_seek_origin_start)))
        return MA_ERROR;
    mac_decoder_reset(ape->dec);
    ape->sink_read = 0;
    ape->sink_write = 0;
    uint64_t cursor = 0;

    if (!frame_number)
        return MA_SUCCESS;

    uint32_t channels = ape->wfe.channels;
    if (!channels)
        return MA_INVALID_FILE;
    uint32_t bytesPerFrame = channels * 2u;

    ma_result res = MA_SUCCESS;
    while (cursor < frame_number) {
        uint32_t produced = 0;
        res = fu_ape_refill_sink(ape, &produced);
        if (FU_APE_NEED_MORE_SPACE == res)
            continue;
        if (MA_SUCCESS != res && MA_AT_END != res) /* e.g. MA_OUT_OF_MEMORY */
            return res;
        if (!produced)
            break; /* EOF before target: clamp at stream end */
#ifdef APE_TRACE
        fprintf(stderr, "[seek] refill produced=%u cursor=%llu target=%llu\n", produced, (unsigned long long)cursor, (unsigned long long)frame_number);
#endif
        uint32_t frames = produced / bytesPerFrame;
        ape->sink_write += produced;
        if (cursor + frames > frame_number) {
            uint32_t keep = (uint32_t)(cursor + frames - frame_number);
            ape->sink_read = (produced - (keep * bytesPerFrame));
            cursor = frame_number;
            break;
        }
        ape->sink_read = 0;
        ape->sink_write = 0;
        cursor += frames;
    }
    ape->cursor = (uint64_t)cursor;
    return MA_SUCCESS;
}

static ma_result fu_ape_get_cursor_in_pcm_frames(void* usd, ma_uint64* cursor)
{
    if (!(cursor && usd))
        return MA_INVALID_ARGS;
    fu_custom_decoder_ape_t* ape = (fu_custom_decoder_ape_t*)usd;
    if (!ape->dec)
        return MA_INVALID_OPERATION;
    *cursor = ape->cursor;
    return MA_SUCCESS;
}

static ma_result fu_ape_get_length_in_pcm_frames(void* usd, ma_uint64* length)
{
    if (!(length && usd))
        return MA_INVALID_ARGS;
    fu_custom_decoder_ape_t* ape = (fu_custom_decoder_ape_t*)usd;
    if (!ape->dec)
        return MA_INVALID_OPERATION;
    *length = ape->total;
    return MA_SUCCESS;
}
#endif