/*
This implements a data source that decodes Opus streams via libopus + libopusfile

This object can be plugged into any `ma_data_source_*()` API and can also be used as a custom
decoding backend. See the custom_decoder example.

You need to include this file after miniaudio.h.
*/

#include <string.h>
#include "miniaudio.extra.h"

static ma_result fu_opus_read_pcm_frames(void*, void*, ma_uint64, ma_uint64*);
static ma_result fu_opus_seek_to_pcm_frame(void*, ma_uint64);
static ma_result fu_opus_get_data_format(void*, ma_format*, ma_uint32*, ma_uint32*, ma_channel*, size_t);
static ma_result fu_opus_get_cursor_in_pcm_frames(void*, ma_uint64*);
static ma_result fu_opus_get_length_in_pcm_frames(void*, ma_uint64*);

static ma_data_source_vtable def_opus_ds_vtable = {
    fu_opus_read_pcm_frames,
    fu_opus_seek_to_pcm_frame,
    fu_opus_get_data_format,
    fu_opus_get_cursor_in_pcm_frames,
    fu_opus_get_length_in_pcm_frames
};

static int fu_opus_callback__read(void* usd, unsigned char* buff, int bytesToRead)
{
    size_t bytesRead;
    fu_custom_decoder_opus_t* opus = (fu_custom_decoder_opus_t*)usd;
    if (PR_UNLIKELY(opus->onRead(opus->usd, buff, bytesToRead, &bytesRead)))
        return -1;
    return (int)bytesRead;
}

static int fu_opus_callback__seek(void* usd, ogg_int64_t offset, int whence)
{
    ma_seek_origin origin;
    fu_custom_decoder_opus_t* opus = (fu_custom_decoder_opus_t*)usd;
    if (SEEK_SET == whence)
        origin = ma_seek_origin_start;
    else if (SEEK_END == whence)
        origin = ma_seek_origin_end;
    else
        origin = ma_seek_origin_current;

    if (PR_UNLIKELY(opus->onSeek(opus->usd, offset, origin)))
        return -1;
    return 0;
}

static opus_int64 fu_opus_callback__tell(void* usd)
{
    ma_int64 cursor;
    fu_custom_decoder_opus_t* opus = (fu_custom_decoder_opus_t*)usd;
    if (PR_UNLIKELY(opus->onTell(opus->usd, &cursor)))
        return -1;
    return cursor;
}

static ma_result fu_opus_init_internal(const ma_decoding_backend_config* config, fu_custom_decoder_opus_t* opus)
{
    ma_data_source_config dataSourceConfig = ma_data_source_config_init();
    dataSourceConfig.vtable = &def_opus_ds_vtable;
    memset(opus, 0, sizeof(fu_custom_decoder_opus_t));
    if (ma_format_f32 == config->preferredFormat || ma_format_s16 == config->preferredFormat)
        opus->format = config->preferredFormat;
    else
        opus->format = ma_format_f32;

    return ma_data_source_init(&dataSourceConfig, &opus->ds);
}

ma_result fu_decoder_opus_init(ma_read_proc onRead, ma_seek_proc onSeek, ma_tell_proc onTell, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_opus_t* opus, void* usd)
{
    (void)alloc;
    ma_result res;
    if ((res = fu_opus_init_internal(config, opus)))
        return res;
    opus->onRead = onRead;
    opus->onSeek = onSeek;
    opus->onTell = onTell;
    opus->usd = usd;

    OpusFileCallbacks opusCallbacks;
    /* We can now initialize the Opus decoder. This must be done after we've set up the callbacks. */
    opusCallbacks.read = fu_opus_callback__read;
    opusCallbacks.seek = fu_opus_callback__seek;
    opusCallbacks.close = NULL;
    opusCallbacks.tell = fu_opus_callback__tell;

    if (!(opus->file = op_open_callbacks(opus, &opusCallbacks, NULL, 0, NULL))) {
        ma_data_source_uninit(&opus->ds);
        memset(opus, 0, sizeof(fu_custom_decoder_opus_t));
        return MA_INVALID_FILE;
    }
    return MA_SUCCESS;
}

ma_result fu_decoder_opus_init_file(const char* path, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_opus_t* opus)
{
    (void)alloc;
    ma_result res;
    if ((res = fu_opus_init_internal(config, opus)))
        return res;
    if (!(opus->file = op_open_file(path, NULL))) {
        ma_data_source_uninit(&opus->ds);
        memset(opus, 0, sizeof(fu_custom_decoder_opus_t));
        return MA_INVALID_FILE;
    }
    return MA_SUCCESS;
}

void fu_decoder_opus_uninit(fu_custom_decoder_opus_t* opus, const ma_allocation_callbacks* alloc)
{
    (void)alloc;
    op_free(opus->file);
    ma_data_source_uninit(&opus->ds);
}

static ma_result fu_opus_get_data_format(void* usd, ma_format* format, ma_uint32* channels, ma_uint32* sampleRate, ma_channel* channelMap, size_t channelMapCap)
{
    fu_custom_decoder_opus_t* opus = (fu_custom_decoder_opus_t*)usd;
    /* Defaults for safety. */
    if (format)
        *format = opus->format;
    if (channels)
        *channels = 0;
    if (sampleRate)
        *sampleRate = 44100;
    ma_uint32 _channels = op_channel_count(opus->file, -1);
    if (channels)
        *channels = _channels;
    if (channelMap) {
        memset(channelMap, 0, sizeof(ma_channel) * channelMapCap);
        ma_channel_map_init_standard(ma_standard_channel_map_vorbis, channelMap, channelMapCap, _channels);
    }

    return MA_SUCCESS;
}

static ma_result fu_opus_read_pcm_frames(void* usd, void* framesOut, ma_uint64 framesCount, ma_uint64* framesRead)
{
    if (!framesCount)
        return MA_INVALID_ARGS;
    if (framesRead)
        *framesRead = 0;
    fu_custom_decoder_opus_t* opus = (fu_custom_decoder_opus_t*)usd;
    ma_result res = MA_SUCCESS; /* Must be initialized to MA_SUCCESS. */
    ma_uint32 channels;
    ma_uint64 totalFramesRead = 0, framesRemaining;
    ma_format format;
    long opusfileRes;
    uint32_t framesToRead;
    fu_opus_get_data_format(usd, &format, &channels, NULL, NULL, 0);

    while (totalFramesRead < framesCount) {
        framesRemaining = framesCount - totalFramesRead;
        framesToRead = 1024;
        if (framesToRead > framesRemaining)
            framesToRead = framesRemaining;

        if (ma_format_f32 == format)
            opusfileRes = op_read_float(opus->file, ma_offset_pcm_frames_ptr(framesOut, totalFramesRead, format, channels), framesToRead * channels, NULL);
        else
            opusfileRes = op_read(opus->file, ma_offset_pcm_frames_ptr(framesOut, totalFramesRead, format, channels), framesToRead * channels, NULL);

        if (0 > opusfileRes) {
            res = MA_ERROR; /* Error while decoding. */
            break;
        }
        totalFramesRead += opusfileRes;
        if (!opusfileRes) {
            res = MA_AT_END;
            break;
        }
    }

    if (framesRead)
        *framesRead = totalFramesRead;

    if (!res && !totalFramesRead)
        res = MA_AT_END;

    return res;
}

static ma_result fu_opus_seek_to_pcm_frame(void* usd, ma_uint64 frameIndex)
{
    fu_custom_decoder_opus_t* opus = (fu_custom_decoder_opus_t*)usd;
    int opusfileRes = op_pcm_seek(opus->file, (ogg_int64_t)frameIndex);
    if (opusfileRes) {
        if (OP_ENOSEEK == opusfileRes)
            return MA_INVALID_OPERATION; /* Not seekable. */
        if (OP_EINVAL == opusfileRes)
            return MA_INVALID_ARGS;
        return MA_ERROR;
    }
    return MA_SUCCESS;
}

static ma_result fu_opus_get_cursor_in_pcm_frames(void* usd, ma_uint64* cursor)
{
    if (!(cursor && usd))
        return MA_INVALID_ARGS;
    fu_custom_decoder_opus_t* opus = (fu_custom_decoder_opus_t*)usd;
    *cursor = 0; /* Safety. */

    ogg_int64_t offset = op_pcm_tell(opus->file);
    if (0 > offset)
        return MA_INVALID_FILE;
    *cursor = offset;
    return MA_SUCCESS;
}

static ma_result fu_opus_get_length_in_pcm_frames(void* usd, ma_uint64* len)
{
    if (!(len && usd))
        return MA_INVALID_ARGS;
    fu_custom_decoder_opus_t* opus = (fu_custom_decoder_opus_t*)usd;
    *len = 0; /* Safety. */
    ogg_int64_t _len = op_pcm_total(opus->file, -1);
    if (0 > _len)
        return MA_ERROR;
    *len = _len;
    return MA_SUCCESS;
}
