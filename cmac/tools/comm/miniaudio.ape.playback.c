/*
 * Thin miniaudio data-source backend for APE via cmac playback API:
 *   mac_decoder_read_frames_s16/f32, mac_decoder_seek_to_frame,
 *   mac_decoder_get_prev_frame, mac_decoder_get_frames/get_format.
 *
 * Include after miniaudio.h.
 */
#include <string.h>
#include <stdlib.h>
#include "miniaudio.extra.h"

static ma_result fu_ape_read_pcm_frames(void*, void*, ma_uint64, ma_uint64*);
static ma_result fu_ape_seek_to_pcm_frame(void*, ma_uint64);
static ma_result fu_ape_get_data_format(void*, ma_format*, ma_uint32*, ma_uint32*, ma_channel*, size_t);
static ma_result fu_ape_get_cursor_in_pcm_frames(void*, ma_uint64*);
static ma_result fu_ape_get_length_in_pcm_frames(void*, ma_uint64*);

static ma_data_source_vtable def_ape_pb_ds_vtable = {
    fu_ape_read_pcm_frames,
    fu_ape_seek_to_pcm_frame,
    fu_ape_get_data_format,
    fu_ape_get_cursor_in_pcm_frames,
    fu_ape_get_length_in_pcm_frames
};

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

static ma_result fu_ape_init_internal(const ma_decoding_backend_config* config, fu_custom_decoder_ape_t* ape)
{
    ma_data_source_config dataSourceConfig = ma_data_source_config_init();
    dataSourceConfig.vtable = &def_ape_pb_ds_vtable;
    memset(ape, 0, sizeof(*ape));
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
        goto fail;

    /* First zero-length-style ensure: read 0 frames is invalid; use seek(0)
     * path which runs playback_prepare / header parse. */
    mac_decoder_seek_to_frame(ape->dec, 0, &err);
    if (err) {
        mac_error_free(err);
        err = NULL;
    }
    if (PR_UNLIKELY(!mac_decoder_get_format(ape->dec, &ape->wfe, &err)))
        goto fail;
    ape->total = 0;
    mac_decoder_get_frames(ape->dec, &ape->total, NULL);
    return MA_SUCCESS;

fail:
    if (err) {
        mac_error_print_and_free(err);
        err = NULL;
    }
    if (ape->dec) {
        mac_decoder_free(ape->dec);
        ape->dec = NULL;
    }
    ma_data_source_uninit(&ape->ds);
    memset(ape, 0, sizeof(*ape));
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
    ma_data_source_uninit(&ape->ds);
}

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

static ma_result fu_ape_read_pcm_frames(void* usd, void* framesOut, ma_uint64 framesCount, ma_uint64* framesRead)
{
    if (!framesCount)
        return MA_INVALID_ARGS;
    if (framesRead)
        *framesRead = 0;
    fu_custom_decoder_ape_t* ape = (fu_custom_decoder_ape_t*)usd;
    if (!ape->dec)
        return MA_INVALID_OPERATION;

    uint64_t n = framesCount;
    mac_error_t* err = NULL;
    bool ok;
    if (ma_format_s16 == ape->format)
        ok = mac_decoder_read_frames_s16(ape->dec, (int16_t*)framesOut, &n, &err);
    else
        ok = mac_decoder_read_frames_f32(ape->dec, (float*)framesOut, &n, &err);

    if (err) {
        mac_error_free(err);
        err = NULL;
    }
    if (framesRead)
        *framesRead = n;
    if (!ok && !n)
        return MA_AT_END;
    if (!n)
        return MA_AT_END;
    return MA_SUCCESS;
}

static ma_result fu_ape_seek_to_pcm_frame(void* usd, ma_uint64 frame_number)
{
    fu_custom_decoder_ape_t* ape = (fu_custom_decoder_ape_t*)usd;
    if (!ape->dec || !ape->onSeek)
        return MA_INVALID_OPERATION;
    mac_error_t* err = NULL;
    mac_decoder_seek_to_frame(ape->dec, frame_number, &err);
    if (err) {
        mac_error_free(err);
        return MA_ERROR;
    }
    return MA_SUCCESS;
}

static ma_result fu_ape_get_cursor_in_pcm_frames(void* usd, ma_uint64* cursor)
{
    if (!(cursor && usd))
        return MA_INVALID_ARGS;
    fu_custom_decoder_ape_t* ape = (fu_custom_decoder_ape_t*)usd;
    if (!ape->dec)
        return MA_INVALID_OPERATION;
    *cursor = mac_decoder_get_prev_frame(ape->dec, NULL);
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