/**
 * @file miniaudio.wavpack.c
 * @brief WavPack decoder implementation using MiniAudio.
 *
 * This file provides functions to initialize, read, and manage WavPack audio files.
 * It uses the MiniAudio library for audio decoding and playback.
 */
/**
 * @todo: 2025-8-9
 * wavpack 在解码初始化时多次调用 seek 且在解码过程中持续调用 seek 和 tell
 * 这种行为是不合理的，需要研究到底是使用方式不对还是库本身的 bug
 */

#include <string.h>
#include <stdlib.h>

#include "miniaudio.extra.h"
#define fu_print_func_name() ((void)0)

static uint32_t fu_wavpack_abs(int32_t n)
{
    uint32_t mask = n >> 31; // 获取符号位：正数为0，负数为-1
    return (n ^ mask) - mask; // 异或取反并加1
}

static int16_t fu_wavpack_clamp_i16(int64_t n)
{
    if (n < -32768)
        return -32768;
    if (n > 32767)
        return 32767;
    return (int16_t)n;
}

static ma_result fu_wavpack_read_pcm_frames(void*, void*, ma_uint64, ma_uint64*);
static ma_result fu_wavpack_seek_to_pcm_frame(void*, ma_uint64);
static ma_result fu_wavpack_get_data_format(void*, ma_format*, ma_uint32*, ma_uint32*, ma_channel*, size_t);
static ma_result fu_wavpack_get_cursor_in_pcm_frames(void*, ma_uint64*);
static ma_result fu_wavpack_get_length_in_pcm_frames(void*, ma_uint64*);

static ma_data_source_vtable def_fu_wavpack_ds_vtable = {
    fu_wavpack_read_pcm_frames,
    fu_wavpack_seek_to_pcm_frame,
    fu_wavpack_get_data_format,
    fu_wavpack_get_cursor_in_pcm_frames,
    fu_wavpack_get_length_in_pcm_frames
};
typedef int (*pfn_wavpack_callback_not_implemented1)(void*);
typedef int (*pfn_wavpack_callback_not_implemented2)(void*, int);
typedef int (*pfn_wavpack_callback_not_implemented3)(void*, void*, int);
static int fu_wavpack_callback_not_implemented() { return 0; }

static int32_t fu_wavpack_callback_read(void* usd, void* buff, int32_t size)
{
    // fu_print_func_name();
    fu_custom_decoder_wavpack_t* wavpack = (fu_custom_decoder_wavpack_t*)usd;
    size_t bytesRead;
    if (wavpack->onRead(wavpack->usd, buff, size, &bytesRead))
        return 0;

    return (int32_t)(bytesRead & 0x7fffffff); // Return the number of bytes read, ensuring it's a positive value.
}

static int fu_wavpack_callback_seek_abs(void* usd, int64_t pos)
{
    fu_print_func_name();
    fu_custom_decoder_wavpack_t* wavpack = (fu_custom_decoder_wavpack_t*)usd;
    return wavpack->onSeek(wavpack->usd, pos, ma_seek_origin_start);
}

static int fu_wavpack_callback_seek_rel(void* usd, int64_t delta, int mode)
{
    fu_print_func_name();
    fu_custom_decoder_wavpack_t* wavpack = (fu_custom_decoder_wavpack_t*)usd;
    return wavpack->onSeek(wavpack->usd, delta, (ma_seek_origin)mode);
}

static int64_t fu_wavpack_callback_tell(void* usd)
{
    fu_print_func_name();
    ma_int64 cursor;
    fu_custom_decoder_wavpack_t* wavpack = (fu_custom_decoder_wavpack_t*)usd;

    if (wavpack->onTell(wavpack->usd, &cursor))
        return -1;

    return cursor;
}

static int64_t fu_wavpack_callback_length(void* usd)
{
    fu_print_func_name();
    fu_custom_decoder_wavpack_t* wavpack = (fu_custom_decoder_wavpack_t*)usd;
    int64_t curr = 0, size = -1;
    if (wavpack->onTell(wavpack->usd, (ma_int64*)&curr))
        return -1; // Error getting current position.
    if (!wavpack->onSeek(wavpack->usd, 0, ma_seek_origin_end)) {
        wavpack->onTell(wavpack->usd, (ma_int64*)&size);
        wavpack->onSeek(wavpack->usd, curr, ma_seek_origin_start);
    }
    return size;
}

static int fu_wavpack_callback_can_seek(void* usd)
{
    fu_print_func_name();
    fu_custom_decoder_wavpack_t* wavpack = (fu_custom_decoder_wavpack_t*)usd;
    return wavpack->onSeek ? 1 : 0; // If onSeek is set, we can seek.
}

static ma_result fu_wavpack_init_internal(const ma_decoding_backend_config* config, fu_custom_decoder_wavpack_t* wavpack)
{
    ma_data_source_config dataSourceConfig = ma_data_source_config_init();
    dataSourceConfig.vtable = &def_fu_wavpack_ds_vtable;
    memset(wavpack, 0, sizeof(fu_custom_decoder_wavpack_t));

    if (ma_format_f32 == config->preferredFormat || ma_format_s16 == config->preferredFormat)
        wavpack->format = config->preferredFormat;
    else
        wavpack->format = ma_format_f32;

    return ma_data_source_init(&dataSourceConfig, &wavpack->ds);
}

ma_result fu_decoder_wavpack_init(ma_read_proc onRead, ma_seek_proc onSeek, ma_tell_proc onTell, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_wavpack_t* wavpack, void* usd)
{
    fu_print_func_name();
    (void)alloc;
    static WavpackStreamReader64 fns = {
        fu_wavpack_callback_read,
        (pfn_wavpack_callback_not_implemented3)fu_wavpack_callback_not_implemented,
        fu_wavpack_callback_tell,
        fu_wavpack_callback_seek_abs,
        fu_wavpack_callback_seek_rel,
        (pfn_wavpack_callback_not_implemented2)fu_wavpack_callback_not_implemented,
        fu_wavpack_callback_length,
        fu_wavpack_callback_can_seek,
        (pfn_wavpack_callback_not_implemented1)fu_wavpack_callback_not_implemented
    };
    char error[1620];
    ma_result res;
    if ((res = fu_wavpack_init_internal(config, wavpack)))
        return res;
    // WavpackStreamReader64* steam;
    wavpack->onRead = onRead;
    wavpack->onSeek = onSeek;
    wavpack->onTell = onTell;
    wavpack->usd = usd;
    wavpack->ctx = WavpackOpenFileInputEx64(&fns, wavpack, NULL, error, OPEN_NORMALIZE | OPEN_2CH_MAX | OPEN_FILE_UTF8, 0);
    if (!wavpack->ctx) {
        ma_data_source_uninit(&wavpack->ds);
        memset(wavpack, 0, sizeof(fu_custom_decoder_wavpack_t));
        return MA_INVALID_FILE;
    }
    return MA_SUCCESS;
}

ma_result fu_decoder_wavpack_init_file(const char* path, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_wavpack_t* wavpack)
{
    (void)alloc;
    ma_result res;
    char err[80] = { 0 };
    fu_print_func_name();
    if ((res = fu_wavpack_init_internal(config, wavpack)))
        return res;
    if ((wavpack->ctx = WavpackOpenFileInput(path, err, OPEN_WVC | OPEN_NORMALIZE | OPEN_2CH_MAX | OPEN_FILE_UTF8, 0)))
        return MA_SUCCESS;

    ma_data_source_uninit(&wavpack->ds);
    memset(wavpack, 0, sizeof(fu_custom_decoder_wavpack_t));
    return MA_INVALID_FILE;
}

void fu_decoder_wavpack_uninit(fu_custom_decoder_wavpack_t* wavpack, const ma_allocation_callbacks* alloc)
{
    (void)alloc;
    free(wavpack->buff);
    if (wavpack->ctx)
        WavpackCloseFile(wavpack->ctx);
    ma_data_source_uninit(&wavpack->ds);
}

static ma_result fu_wavpack_get_data_format(void* usd, ma_format* format, ma_uint32* channels, ma_uint32* sampleRate, ma_channel* channelMap, size_t channelMapCap)
{
    fu_custom_decoder_wavpack_t* wavpack = (fu_custom_decoder_wavpack_t*)usd;
    if (format)
        *format = wavpack->format;
    if (channels)
        *channels = 0;
    if (sampleRate)
        *sampleRate = 44100;
    if (wavpack->ctx) {
        uint8_t channelCnt = fu_wavpack_abs(WavpackGetReducedChannels(wavpack->ctx));
        if (channels)
            *channels = channelCnt;
        if (sampleRate)
            *sampleRate = WavpackGetSampleRate(wavpack->ctx);
        if (channelMap) {
            memset(channelMap, 0, sizeof(ma_channel) * channelMapCap);
            ma_channel_map_init_standard(ma_standard_channel_map_default, channelMap, channelMapCap, channelCnt);
        }
        return MA_SUCCESS;
    }
    return MA_INVALID_OPERATION;
}

static ma_result fu_wavpack_read_pcm_frames(void* usd, void* framesOut, ma_uint64 framesCount, ma_uint64* framesRead)
{
    if (!framesCount)
        return MA_INVALID_ARGS;
    if (framesRead)
        *framesRead = 0;
    fu_custom_decoder_wavpack_t* wavpack = (fu_custom_decoder_wavpack_t*)usd;
    if (!wavpack->ctx)
        return MA_INVALID_OPERATION;

    ma_format format;
    uint32_t channels;
    if (fu_wavpack_get_data_format(usd, &format, &channels, NULL, NULL, 0))
        return MA_ERROR;
    if (!channels)
        return MA_INVALID_FILE;

    ma_uint64 sampleCount = framesCount * channels;
    size_t buffSize = (size_t)sampleCount * sizeof(int32_t);
    if (wavpack->buffSize < buffSize) {
        int32_t* buff = (int32_t*)realloc(wavpack->buff, buffSize);
        if (!buff)
            return MA_OUT_OF_MEMORY;
        wavpack->buff = buff;
        wavpack->buffSize = (uint32_t)buffSize;
    }

    uint32_t framesDecoded = WavpackUnpackSamples(wavpack->ctx, wavpack->buff, (uint32_t)framesCount);
    if (framesRead)
        *framesRead = framesDecoded;
    if (!framesDecoded)
        return MA_AT_END;
    if (!framesOut)
        return framesDecoded < framesCount ? MA_AT_END : MA_SUCCESS;

    ma_uint64 sampleCountDecoded = (ma_uint64)framesDecoded * channels;
    if (WavpackGetMode(wavpack->ctx) & MODE_FLOAT) {
        if (ma_format_f32 == format)
            memcpy(framesOut, wavpack->buff, (size_t)sampleCountDecoded * sizeof(float));
        else
            ma_pcm_f32_to_s16(framesOut, wavpack->buff, sampleCountDecoded, ma_dither_mode_none);
        return framesDecoded < framesCount ? MA_AT_END : MA_SUCCESS;
    }

    int bitsPerSample = WavpackGetBitsPerSample(wavpack->ctx);
    int paddingBits = (WavpackGetBytesPerSample(wavpack->ctx) - ((bitsPerSample + 7) / 8)) * 8;
    if (bitsPerSample < 1)
        return MA_INVALID_FILE;
    if (paddingBits < 0)
        paddingBits = 0;

    if (ma_format_f32 == format) {
        float* pOut = (float*)framesOut;
        double scale = (double)(1ULL << (bitsPerSample - 1));
        for (ma_uint64 i = 0; i < sampleCountDecoded; ++i) {
            int32_t sample = wavpack->buff[i];
            if (paddingBits)
                sample >>= paddingBits;
            pOut[i] = (float)((double)sample / scale);
        }
    } else {
        int16_t* pOut = (int16_t*)framesOut;
        int shift = bitsPerSample - 16;
        for (ma_uint64 i = 0; i < sampleCountDecoded; ++i) {
            int64_t sample = wavpack->buff[i];
            if (paddingBits)
                sample >>= paddingBits;
            if (shift > 0)
                sample >>= shift;
            else if (shift < 0)
                sample <<= -shift;
            pOut[i] = fu_wavpack_clamp_i16(sample);
        }
    }

    return framesDecoded < framesCount ? MA_AT_END : MA_SUCCESS;
}

static ma_result fu_wavpack_seek_to_pcm_frame(void* usd, ma_uint64 frameIndex)
{
    fu_custom_decoder_wavpack_t* wavpack = (fu_custom_decoder_wavpack_t*)usd;
    if (!wavpack->ctx)
        return MA_INVALID_OPERATION;

    if (!WavpackSeekSample64(wavpack->ctx, (int64_t)frameIndex))
        return MA_ERROR;
    return MA_SUCCESS;
}

static ma_result fu_wavpack_get_cursor_in_pcm_frames(void* usd, ma_uint64* cursor)
{
    if (!(cursor && usd))
        return MA_INVALID_ARGS;

    fu_custom_decoder_wavpack_t* wavpack = (fu_custom_decoder_wavpack_t*)usd;
    if (!wavpack->ctx)
        return MA_INVALID_OPERATION;

    *cursor = WavpackGetSampleIndex64(wavpack->ctx);
    return MA_SUCCESS;
}

static ma_result fu_wavpack_get_length_in_pcm_frames(void* usd, ma_uint64* len)
{
    if (!(len && usd))
        return MA_INVALID_ARGS;

    fu_custom_decoder_wavpack_t* wavpack = (fu_custom_decoder_wavpack_t*)usd;
    if (!wavpack->ctx)
        return MA_INVALID_OPERATION;

    int64_t frames = WavpackGetNumSamples64(wavpack->ctx);
    *len = 0;
    if (0 > frames)
        return MA_ERROR;
    *len = frames;
    return MA_SUCCESS;
}
