#ifdef MAC_BUILD_WITH_PLAYER_PUSH_PULL
/*
This implements a data source that decodes APE (Monkey's Audio) streams via the
cmac push-pull decoder (mac_decoder_new_with_source + mac_decoder_submit_frames).

Init drives submit_frames until MAC_EOF (the library pulls the whole stream
from the source on its own), then steals the complete PCM buffer. Reads are
O(1) slices of that buffer and seek is a plain cursor move.

This object can be plugged into any `ma_data_source_*()` API and can also be used as a custom
decoding backend. See the custom_decoder example.

You need to include this file after miniaudio.h.
*/

#include <string.h>
#include <stdlib.h>
#include "miniaudio.extra.h"

static ma_result fu_ape_pull_read_pcm_frames(void*, void*, ma_uint64, ma_uint64*);
static ma_result fu_ape_pull_seek_to_pcm_frame(void*, ma_uint64);
static ma_result fu_ape_pull_get_data_format(void*, ma_format*, ma_uint32*, ma_uint32*, ma_channel*, size_t);
static ma_result fu_ape_pull_get_cursor_in_pcm_frames(void*, ma_uint64*);
static ma_result fu_ape_pull_get_length_in_pcm_frames(void*, ma_uint64*);

static ma_data_source_vtable def_ape_pull_ds_vtable = {
    fu_ape_pull_read_pcm_frames,
    fu_ape_pull_seek_to_pcm_frame,
    fu_ape_pull_get_data_format,
    fu_ape_pull_get_cursor_in_pcm_frames,
    fu_ape_pull_get_length_in_pcm_frames
};

/* ---- cmac pull source: bridge miniaudio read/seek/tell into mac_data_source_t ---- */

static int64_t fu_ape_pull_callback__read(uint8_t* buff, uint64_t bytes, void* usd)
{
    size_t bytesRead;
    fu_custom_decoder_ape_pull_t* ape = (fu_custom_decoder_ape_pull_t*)usd;
    if (PR_UNLIKELY(ape->onRead(ape->usd, buff, (size_t)bytes, &bytesRead)))
        return -1;
    return (int64_t)bytesRead;
}

static int64_t fu_ape_pull_callback__seek(uint64_t offset, mac_file_seek_e whence, void* usd)
{
    ma_seek_origin origin;
    fu_custom_decoder_ape_pull_t* ape = (fu_custom_decoder_ape_pull_t*)usd;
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

static int64_t fu_ape_pull_callback__query(void* usd)
{
    ma_int64 curr = 0, size = -1;
    fu_custom_decoder_ape_pull_t* ape = (fu_custom_decoder_ape_pull_t*)usd;
    if (PR_UNLIKELY(!ape->onTell || ape->onTell(ape->usd, &curr)))
        return -1;
    if (ape->onSeek && !ape->onSeek(ape->usd, 0, ma_seek_origin_end)) {
        ape->onTell(ape->usd, &size);
        ape->onSeek(ape->usd, curr, ma_seek_origin_start);
    }
    return size;
}

/* ---- file callbacks used by fu_decoder_ape_pull_init_file ---- */

static ma_result fu_ape_pull_file_read(void* usd, void* buffer, size_t size, size_t* bytesRead)
{
    FILE* f = (FILE*)usd;
    size_t br = fread(buffer, 1, size, f);
    *bytesRead = br;
    return (br == size || feof(f)) ? MA_SUCCESS : MA_IO_ERROR;
}

static ma_result fu_ape_pull_file_seek(void* usd, ma_int64 offset, ma_seek_origin origin)
{
    FILE* f = (FILE*)usd;
    int whence = (ma_seek_origin_start == origin) ? SEEK_SET
                : (ma_seek_origin_end == origin) ? SEEK_END : SEEK_CUR;
    if (fseek(f, (long)offset, whence))
        return MA_ERROR;
    return MA_SUCCESS;
}

static ma_result fu_ape_pull_file_tell(void* usd, ma_int64* position)
{
    long p = ftell((FILE*)usd);
    if (p < 0)
        return MA_ERROR;
    *position = (ma_int64)p;
    return MA_SUCCESS;
}

/* ---- init ---- */

ma_result fu_decoder_ape_pull_init(ma_read_proc onRead, ma_seek_proc onSeek, ma_tell_proc onTell, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_ape_pull_t* ape, void* usd)
{
    (void)alloc;
    ma_result res;
    mac_error_t* err = NULL;

    ma_data_source_config dataSourceConfig = ma_data_source_config_init();
    dataSourceConfig.vtable = &def_ape_pull_ds_vtable;
    memset(ape, 0, sizeof(fu_custom_decoder_ape_pull_t));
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

    mac_data_source_t src;
    memset(&src, 0, sizeof(src));
    src.read = fu_ape_pull_callback__read;
    src.seek = fu_ape_pull_callback__seek;
    src.query = fu_ape_pull_callback__query;
    ape->dec = mac_decoder_new_with_source(&src, ape);
    if (!ape->dec)
        goto ape_fail;

    /* Drive the pull source to EOF; the library reads the bytes itself. */
    for (;;) {
        uint8_t* dummy = NULL;
        uint32_t want = 1u;
        if (!mac_decoder_submit_frames(ape->dec, &dummy, NULL, &want, &err)) {
            if (!err)
                goto ape_fail;
            if (err->code == MAC_EOF) {
                mac_error_free(err);
                err = NULL;
                break;
            }
            if (err->code == MAC_NEED_MORE_DATA) {
                mac_error_free(err);
                err = NULL;
                continue;
            }
            mac_error_print_and_free(err);
            goto ape_fail;
        }
    }

    mac_wavefmt_t wfe;
    if (PR_UNLIKELY(!mac_decoder_get_format(ape->dec, &wfe, NULL)) || !wfe.channels || !wfe.samples_per_sec)
        goto ape_fail;
    uint64_t frames = 0;
    if (PR_UNLIKELY(!mac_decoder_get_frames(ape->dec, &frames, NULL)))
        goto ape_fail;

    /* Steal the complete PCM buffer (owned; release with mac_misc_free). */
    uint32_t n = 0;
    uint8_t* out = NULL;
    if (PR_UNLIKELY(!mac_decoder_submit_finish(ape->dec, NULL, &n, &out, &err) || !out || !n))
        goto ape_fail;
    ape->pcm = out;
    ape->pcm_bytes = n;
    ape->channels = wfe.channels;
    ape->sample_rate = wfe.samples_per_sec;
    {
        uint64_t capFrames = n / ((uint64_t)wfe.channels * 2u);
        ape->total = frames < capFrames ? frames : capFrames;
    }
    mac_decoder_free(ape->dec);
    ape->dec = NULL;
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
    if (ape->pcm)
        mac_misc_free(ape->pcm);
    ma_data_source_uninit(&ape->ds);
    memset(ape, 0, sizeof(fu_custom_decoder_ape_pull_t));
    return MA_INVALID_FILE;
}

ma_result fu_decoder_ape_pull_init_file(const char* path, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_ape_pull_t* ape)
{
    FILE* f = fopen(path, "rb");
    if (!f)
        return MA_INVALID_FILE;
    ma_result res = fu_decoder_ape_pull_init(fu_ape_pull_file_read, fu_ape_pull_file_seek, fu_ape_pull_file_tell, config, alloc, ape, f);
    if (res) {
        fclose(f);
        return res;
    }
    ape->file = f;
    return MA_SUCCESS;
}

void fu_decoder_ape_pull_uninit(fu_custom_decoder_ape_pull_t* ape, const ma_allocation_callbacks* alloc)
{
    (void)alloc;
    if (ape->file)
        fclose(ape->file);
    if (ape->dec)
        mac_decoder_free(ape->dec);
    if (ape->pcm)
        mac_misc_free(ape->pcm);
    ma_data_source_uninit(&ape->ds);
}

/* ---- data source hooks ---- */

static ma_result fu_ape_pull_get_data_format(void* usd, ma_format* format, ma_uint32* channels, ma_uint32* sampleRate, ma_channel* channelMap, size_t channelMapCap)
{
    fu_custom_decoder_ape_pull_t* ape = (fu_custom_decoder_ape_pull_t*)usd;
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

static ma_result fu_ape_pull_read_pcm_frames(void* usd, void* framesOut, ma_uint64 framesCount, ma_uint64* framesRead)
{
    if (!framesCount)
        return MA_INVALID_ARGS;
    if (framesRead)
        *framesRead = 0;
    fu_custom_decoder_ape_pull_t* ape = (fu_custom_decoder_ape_pull_t*)usd;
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

static ma_result fu_ape_pull_seek_to_pcm_frame(void* usd, ma_uint64 frame_number)
{
    fu_custom_decoder_ape_pull_t* ape = (fu_custom_decoder_ape_pull_t*)usd;
    if (frame_number > ape->total)
        frame_number = ape->total;
    ape->cursor = frame_number;
    return MA_SUCCESS;
}

static ma_result fu_ape_pull_get_cursor_in_pcm_frames(void* usd, ma_uint64* cursor)
{
    if (!(cursor && usd))
        return MA_INVALID_ARGS;
    fu_custom_decoder_ape_pull_t* ape = (fu_custom_decoder_ape_pull_t*)usd;
    *cursor = ape->cursor;
    return MA_SUCCESS;
}

static ma_result fu_ape_pull_get_length_in_pcm_frames(void* usd, ma_uint64* length)
{
    if (!(length && usd))
        return MA_INVALID_ARGS;
    fu_custom_decoder_ape_pull_t* ape = (fu_custom_decoder_ape_pull_t*)usd;
    *length = ape->total;
    return MA_SUCCESS;
}
#endif