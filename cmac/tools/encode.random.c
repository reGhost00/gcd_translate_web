#include <locale.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <wchar.h>
#include <windows.h>
#include <shellapi.h>
#define app_strcasecmp(s1, s2) _stricmp((s1), (s2))
#else
#include <dirent.h>
#include <sys/stat.h>
#include <strings.h>
#define app_strcasecmp(s1, s2) strcasecmp((s1), (s2))
#endif

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>

#define MA_ENABLE_ONLY_SPECIFIC_BACKENDS
#define MA_ENABLE_NULL
#define MA_NO_DEVICE_IO
#define MA_NO_NODE_GRAPH
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

#include "cmac.h"
#include "misc.h"

#define FN_CNT 9
#define CHUNK_FIXED 262144u

typedef struct _pcm16 {
    int16_t* data;
    uint64_t frames;
    uint32_t sample_rate;
    uint16_t channels;
    bool owned;
} pcm16_t;

typedef struct _convert_result {
    uint8_t* ape;        /* owned by caller; free with mac_misc_free or p_free */
    uint32_t ape_size;
    bool ape_mac_owned;
    pcm16_t pcm;         /* source PCM for verification; free data if pcm.owned */
    uint8_t* hold;       /* auxiliary buffer keeping pcm view alive; free with p_free */
} convert_result_t;

/* ========================================================================== */
/*                                file / wav helpers                          */
/* ========================================================================== */

static FILE* open_file_utf8(const char* path, const char* mode)
{
#ifdef _WIN32
    wchar_t* wpath = p_utf8_to_utf16(path, NULL);
    if (P_UNLIKELY(!wpath))
    {
        return NULL;
    }
    wchar_t wmode[8] = {0};
    mbstowcs(wmode, mode, 7);
    FILE* f = _wfopen(wpath, wmode);
    p_free(wpath);
    return f;
#else
    return fopen(path, mode);
#endif
}

static uint8_t* read_file(const char* path, size_t* out_size)
{
    FILE* f = open_file_utf8(path, "rb");
    if (P_UNLIKELY(!f))
    {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0)
    {
        fclose(f);
        return NULL;
    }
    uint8_t* buf = p_malloc((size_t)sz + 1);
    if (P_UNLIKELY(!buf))
    {
        fclose(f);
        return NULL;
    }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    *out_size = n;
    return buf;
}

static bool file_is_wav(const char* path)
{
    uint8_t hdr[12];
    FILE* f = open_file_utf8(path, "rb");
    if (P_UNLIKELY(!f))
    {
        return false;
    }
    size_t n = fread(hdr, 1, sizeof(hdr), f);
    fclose(f);
    return n == sizeof(hdr) && memcmp(hdr, "RIFF", 4) == 0 && memcmp(hdr + 8, "WAVE", 4) == 0;
}

static uint16_t wav_rd16(const uint8_t* p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t wav_rd32(const uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Parse a PCM16 WAV blob; the returned pcm->data is a view into the blob. */
static bool wav_parse(const uint8_t* wav, size_t size, pcm16_t* pcm)
{
    if (P_UNLIKELY(size < 44 || memcmp(wav, "RIFF", 4) || memcmp(wav + 8, "WAVE", 4)))
    {
        return false;
    }
    if (wav_rd16(wav + 20) != 1 || wav_rd16(wav + 34) != 16)
    {
        return false;
    }
    pcm->channels = wav_rd16(wav + 22);
    pcm->sample_rate = wav_rd32(wav + 24);
    if (P_UNLIKELY(!pcm->channels || !pcm->sample_rate))
    {
        return false;
    }

    uint32_t pos = 12;
    const uint8_t* data = NULL;
    uint32_t data_size = 0;
    while (pos + 8 <= size)
    {
        uint32_t csz = wav_rd32(wav + pos + 4);
        if (memcmp(wav + pos, "data", 4) == 0)
        {
            data = wav + pos + 8;
            data_size = csz;
            break;
        }
        pos += 8 + csz + (csz & 1);
    }
    if (P_UNLIKELY(!data))
    {
        return false;
    }
    if (data_size > size - (size_t)(data - wav))
    {
        data_size = (uint32_t)(size - (size_t)(data - wav));
    }
    pcm->data = (int16_t*)data;
    pcm->frames = data_size / ((uint32_t)pcm->channels * 2);
    pcm->owned = false;
    return true;
}

/* ========================================================================== */
/*                                ffmpeg decode to PCM16                       */
/* ========================================================================== */

typedef struct _ffmpeg_dec {
    AVFormatContext* fmt;
    AVCodecContext* dec;
    SwrContext* swr;
    int stream_idx;
    uint32_t sample_rate;
    uint16_t channels;
    bool custom_opaque; /* fmt->opaque was p_malloc'd by avformat_open_blob */
} ffmpeg_dec_t;

static bool ffmpeg_dec_open(AVFormatContext* fmt, ffmpeg_dec_t* d)
{
    memset(d, 0, sizeof(*d));
    d->fmt = fmt;
    if (P_UNLIKELY(avformat_find_stream_info(fmt, NULL) < 0))
    {
        return false;
    }
    d->stream_idx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (P_UNLIKELY(d->stream_idx < 0))
    {
        return false;
    }
    d->dec = avcodec_alloc_context3(NULL);
    if (P_UNLIKELY(!d->dec))
    {
        return false;
    }
    if (P_UNLIKELY(avcodec_parameters_to_context(d->dec, fmt->streams[d->stream_idx]->codecpar) < 0))
    {
        return false;
    }
    const AVCodec* codec = avcodec_find_decoder(d->dec->codec_id);
    if (P_UNLIKELY(!codec || avcodec_open2(d->dec, codec, NULL) < 0))
    {
        return false;
    }
    d->sample_rate = (uint32_t)d->dec->sample_rate;
    d->channels = (uint16_t)d->dec->ch_layout.nb_channels;
    if (P_UNLIKELY(!d->sample_rate || !d->channels))
    {
        return false;
    }
    int rc = swr_alloc_set_opts2(&d->swr, &d->dec->ch_layout, AV_SAMPLE_FMT_S16, d->dec->sample_rate,
                                 &d->dec->ch_layout, d->dec->sample_fmt, d->dec->sample_rate, 0, NULL);
    if (P_UNLIKELY(rc < 0 || !d->swr || swr_init(d->swr) < 0))
    {
        return false;
    }
    return true;
}

static void ffmpeg_dec_close(ffmpeg_dec_t* d)
{
    if (d->swr)
    {
        swr_free(&d->swr);
    }
    if (d->dec)
    {
        avcodec_free_context(&d->dec);
    }
    if (d->fmt)
    {
        if (d->custom_opaque)
        {
            p_free(d->fmt->opaque);
        }
        avformat_close_input(&d->fmt);
    }
}

static bool ffmpeg_dec_read_all(ffmpeg_dec_t* d, pcm16_t* out)
{
    const uint32_t ch = d->channels;
    size_t cap = 1u << 20;
    int16_t* buf = p_malloc(cap);
    if (P_UNLIKELY(!buf))
    {
        return false;
    }
    uint64_t frames = 0;
    bool ok = true;

    AVPacket* pkt = av_packet_alloc();
    AVFrame* fr = av_frame_alloc();
    if (P_UNLIKELY(!pkt || !fr))
    {
        av_packet_free(&pkt);
        av_frame_free(&fr);
        p_free(buf);
        return false;
    }

#define CONVERT_FRAME                                                               \
    do {                                                                            \
        int ns = swr_get_out_samples(d->swr, fr->nb_samples);                       \
        if (ns < 0) {                                                               \
            ok = false;                                                             \
            break;                                                                  \
        }                                                                           \
        uint64_t need = (frames + (uint64_t)ns) * ch;                               \
        if (need * 2 > cap) {                                                       \
            while (need * 2 > cap) {                                                \
                cap *= 2;                                                           \
            }                                                                       \
            buf = p_realloc(buf, cap);                                              \
            if (P_UNLIKELY(!buf)) {                                                 \
                ok = false;                                                         \
                break;                                                              \
            }                                                                       \
        }                                                                           \
        uint8_t* outp = (uint8_t*)(buf + frames * ch);                              \
        int got = swr_convert(d->swr, &outp, ns, (const uint8_t**)fr->extended_data, fr->nb_samples); \
        if (got < 0) {                                                              \
            ok = false;                                                             \
            break;                                                                  \
        }                                                                           \
        frames += (uint64_t)got;                                                    \
    } while (0)

    while (ok)
    {
        int rc = av_read_frame(d->fmt, pkt);
        if (rc == AVERROR_EOF)
        {
            break;
        }
        if (rc < 0)
        {
            ok = false;
            av_packet_unref(pkt);
            break;
        }
        if (pkt->stream_index != d->stream_idx)
        {
            av_packet_unref(pkt);
            continue;
        }
        if (avcodec_send_packet(d->dec, pkt) < 0)
        {
            av_packet_unref(pkt);
            break;
        }
        av_packet_unref(pkt);
        while (avcodec_receive_frame(d->dec, fr) >= 0)
        {
            CONVERT_FRAME;
            av_frame_unref(fr);
            if (!ok)
            {
                break;
            }
        }
    }

    if (ok)
    {
        avcodec_send_packet(d->dec, NULL);
        while (avcodec_receive_frame(d->dec, fr) >= 0)
        {
            CONVERT_FRAME;
            av_frame_unref(fr);
            if (!ok)
            {
                break;
            }
        }
    }

#undef CONVERT_FRAME

    av_packet_free(&pkt);
    av_frame_free(&fr);
    out->data = buf;
    out->frames = frames;
    out->sample_rate = d->sample_rate;
    out->channels = ch;
    out->owned = ok;
    return ok;
}

static bool ffmpeg_decode_file(const char* path, pcm16_t* pcm)
{
    AVFormatContext* fmt = NULL;
    if (P_UNLIKELY(avformat_open_input(&fmt, path, NULL, NULL) != 0))
    {
        return false;
    }
    ffmpeg_dec_t d;
    if (P_UNLIKELY(!ffmpeg_dec_open(fmt, &d)))
    {
        avformat_close_input(&fmt);
        return false;
    }
    bool ok = ffmpeg_dec_read_all(&d, pcm);
    ffmpeg_dec_close(&d);
    return ok;
}

typedef struct _ffmpeg_blob {
    const uint8_t* data;
    size_t size;
    size_t pos;
} ffmpeg_blob_t;

static int ffmpeg_blob_read(void* opaque, uint8_t* buf, int buf_size)
{
    ffmpeg_blob_t* fb = (ffmpeg_blob_t*)opaque;
    size_t n = fb->size - fb->pos;
    if (n > (size_t)buf_size)
    {
        n = (size_t)buf_size;
    }
    if (n == 0)
    {
        return 0;
    }
    memcpy(buf, fb->data + fb->pos, n);
    fb->pos += n;
    return (int)n;
}

static int64_t ffmpeg_blob_seek(void* opaque, int64_t offset, int whence)
{
    ffmpeg_blob_t* fb = (ffmpeg_blob_t*)opaque;
    int64_t pos;
    switch (whence)
    {
    case SEEK_SET:
        pos = offset;
        break;
    case SEEK_CUR:
        pos = (int64_t)fb->pos + offset;
        break;
    case SEEK_END:
        pos = (int64_t)fb->size + offset;
        break;
    case AVSEEK_SIZE:
        return (int64_t)fb->size;
    default:
        return -1;
    }
    if (pos < 0)
    {
        return -1;
    }
    fb->pos = (size_t)pos;
    return pos;
}

/* Open an AVFormatContext over an in-memory blob (ownership: pb freed on close). */
static AVFormatContext* avformat_open_blob(const uint8_t* data, size_t size)
{
    AVFormatContext* fmt = avformat_alloc_context();
    if (P_UNLIKELY(!fmt))
    {
        return NULL;
    }
    uint8_t* avio_buf = (uint8_t*)av_malloc(4096);
    if (P_UNLIKELY(!avio_buf))
    {
        avformat_free_context(fmt);
        return NULL;
    }
    ffmpeg_blob_t* fb = p_malloc(sizeof(ffmpeg_blob_t));
    if (P_UNLIKELY(!fb))
    {
        av_free(avio_buf);
        avformat_free_context(fmt);
        return NULL;
    }
    fb->data = data;
    fb->size = size;
    fb->pos = 0;
    AVIOContext* pb = avio_alloc_context(avio_buf, 4096, 0, fb, ffmpeg_blob_read, NULL, ffmpeg_blob_seek);
    if (P_UNLIKELY(!pb))
    {
        p_free(fb);
        av_free(avio_buf);
        avformat_free_context(fmt);
        return NULL;
    }
    fmt->pb = pb;
    fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    fmt->opaque = fb;
    if (P_UNLIKELY(avformat_open_input(&fmt, "blob", NULL, NULL) != 0))
    {
        p_free(fb);
        av_freep(&pb->buffer);
        avio_context_free(&pb);
        return NULL;
    }
    return fmt;
}

static void avformat_close_blob(AVFormatContext* fmt)
{
    p_free(fmt->opaque);
    avformat_close_input(&fmt);
}

static bool ffmpeg_decode_blob_to_pcm(const uint8_t* data, size_t size, pcm16_t* pcm)
{
    AVFormatContext* fmt = avformat_open_blob(data, size);
    if (P_UNLIKELY(!fmt))
    {
        return false;
    }
    ffmpeg_dec_t d;
    if (P_UNLIKELY(!ffmpeg_dec_open(fmt, &d)))
    {
        avformat_close_blob(fmt);
        return false;
    }
    d.custom_opaque = true;
    bool ok = ffmpeg_dec_read_all(&d, pcm);
    ffmpeg_dec_close(&d);
    return ok;
}

/* ========================================================================== */
/*                                    probing                                 */
/* ========================================================================== */

static void print_format_info(AVFormatContext* fmt_ctx)
{
    const char* fmt_name = fmt_ctx->iformat->long_name ? fmt_ctx->iformat->long_name : fmt_ctx->iformat->name;
    printf("%s (%s)\n", fmt_name, fmt_ctx->iformat->name);

    for (unsigned int i = 0; i < fmt_ctx->nb_streams; i++)
    {
        AVStream* st = fmt_ctx->streams[i];
        const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
        printf("  stream %u: %s (%s)\n", i,
               av_get_media_type_string(st->codecpar->codec_type),
               codec ? codec->name : "unknown");
    }
}

static void probe_blob(const uint8_t* data, size_t size)
{
    AVFormatContext* fmt_ctx = avformat_open_blob(data, size);
    if (P_UNLIKELY(!fmt_ctx))
    {
        printf("probe failed\n");
        return;
    }
    avformat_find_stream_info(fmt_ctx, NULL);
    printf("blob (%zu bytes) -> ", size);
    print_format_info(fmt_ctx);
    avformat_close_blob(fmt_ctx);
}

/* ========================================================================== */
/*                                  wav generators                            */
/* ========================================================================== */

static void put_le16(uint8_t* p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}

static void put_le32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static uint8_t* build_wav(const int16_t* samples, uint32_t frame_count, uint32_t sample_rate, uint16_t channels, size_t* out_size)
{
    size_t data_size = (size_t)frame_count * channels * sizeof(int16_t);
    size_t total = 44 + data_size;
    uint8_t* wav = p_malloc(total);
    if (P_UNLIKELY(!wav))
    {
        return NULL;
    }

    memcpy(wav + 0, "RIFF", 4);
    put_le32(wav + 4, (uint32_t)(36 + data_size));
    memcpy(wav + 8, "WAVE", 4);
    memcpy(wav + 12, "fmt ", 4);
    put_le32(wav + 16, 16);
    put_le16(wav + 20, 1);
    put_le16(wav + 22, channels);
    put_le32(wav + 24, sample_rate);
    put_le32(wav + 28, sample_rate * channels * sizeof(int16_t));
    put_le16(wav + 32, (uint16_t)(channels * sizeof(int16_t)));
    put_le16(wav + 34, 16);
    memcpy(wav + 36, "data", 4);
    put_le32(wav + 40, (uint32_t)data_size);
    memcpy(wav + 44, samples, data_size);

    *out_size = total;
    return wav;
}

static uint32_t random_duration_frames(uint32_t sample_rate)
{
    const float duration = 9.0f + (float)(rand() % 4001) / 1000.0f;
    return (uint32_t)(duration * sample_rate);
}

static uint8_t* gen_noise_wav(size_t* out_size)
{
    const uint32_t sample_rate = 44100;
    const uint32_t frame_count = random_duration_frames(sample_rate);

    ma_noise_type type;
    switch (rand() % 3)
    {
    case 0:
        type = ma_noise_type_white;
        break;
    case 1:
        type = ma_noise_type_pink;
        break;
    default:
        type = ma_noise_type_brownian;
        break;
    }

    ma_noise_config config = ma_noise_config_init(ma_format_f32, 1, type, rand(), 0.9);
    ma_noise noise;
    if (ma_noise_init(&config, NULL, &noise) != MA_SUCCESS)
    {
        return NULL;
    }

    float* samples = p_malloc((size_t)frame_count * sizeof(float));
    if (P_UNLIKELY(!samples))
    {
        ma_noise_uninit(&noise, NULL);
        return NULL;
    }

    ma_uint64 frames_read = 0;
    if (ma_noise_read_pcm_frames(&noise, samples, frame_count, &frames_read) != MA_SUCCESS || frames_read != frame_count)
    {
        p_free(samples);
        ma_noise_uninit(&noise, NULL);
        return NULL;
    }
    ma_noise_uninit(&noise, NULL);

    int16_t* s16 = p_malloc((size_t)frame_count * sizeof(int16_t));
    if (P_UNLIKELY(!s16))
    {
        p_free(samples);
        return NULL;
    }
    for (uint32_t i = 0; i < frame_count; i++)
    {
        float v = samples[i] * 32767.0f;
        if (v > 32767.0f)
        {
            v = 32767.0f;
        }
        else if (v < -32768.0f)
        {
            v = -32768.0f;
        }
        s16[i] = (int16_t)v;
    }
    p_free(samples);

    uint8_t* wav = build_wav(s16, frame_count, sample_rate, 1, out_size);
    p_free(s16);
    return wav;
}

static uint8_t* gen_sine_wav(size_t* out_size)
{
    const uint32_t sample_rate = 44100;
    const uint32_t frame_count = random_duration_frames(sample_rate);
    const int wave_cnt = 6 + rand() % 4;
    const float pi = 3.14159265358979323846f;

    float* mix = p_malloc((size_t)frame_count * sizeof(float));
    if (P_UNLIKELY(!mix))
    {
        return NULL;
    }
    memset(mix, 0, (size_t)frame_count * sizeof(float));

    for (int w = 0; w < wave_cnt; w++)
    {
        const float freq = 100.0f + (float)(rand() % 1900);
        const float amp = 0.1f + (float)(rand() % 900) / 1000.0f;
        const float phase = (float)(rand() % 6284) / 1000.0f;
        for (uint32_t i = 0; i < frame_count; i++)
        {
            mix[i] += amp * sinf(2.0f * pi * freq * (float)i / sample_rate + phase);
        }
    }

    float peak = 0.0f;
    for (uint32_t i = 0; i < frame_count; i++)
    {
        const float a = fabsf(mix[i]);
        if (a > peak)
        {
            peak = a;
        }
    }
    const float scale = peak > 0.0f ? 0.95f / peak : 1.0f;

    int16_t* s16 = p_malloc((size_t)frame_count * sizeof(int16_t));
    if (P_UNLIKELY(!s16))
    {
        p_free(mix);
        return NULL;
    }
    for (uint32_t i = 0; i < frame_count; i++)
    {
        float v = mix[i] * scale * 32767.0f;
        if (v > 32767.0f)
        {
            v = 32767.0f;
        }
        else if (v < -32768.0f)
        {
            v = -32768.0f;
        }
        s16[i] = (int16_t)v;
    }
    p_free(mix);

    uint8_t* wav = build_wav(s16, frame_count, sample_rate, 1, out_size);
    p_free(s16);
    return wav;
}

/* ========================================================================== */
/*                                   cmac encoder                              */
/* ========================================================================== */

typedef struct _blob_src {
    const uint8_t* data;
    size_t size;
    size_t pos;
} blob_src_t;

static int64_t blob_src_read(uint8_t* buf, uint64_t bytes, void* usd)
{
    blob_src_t* s = (blob_src_t*)usd;
    uint64_t n = s->size - s->pos;
    if (n > bytes)
    {
        n = bytes;
    }
    if (n == 0)
    {
        return 0;
    }
    memcpy(buf, s->data + s->pos, n);
    s->pos += n;
    return (int64_t)n;
}

static void blob_src_close(void* usd)
{
    (void)usd;
}

static void build_encoder_cfg(const pcm16_t* pcm, mac_encoder_config_t* cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->pcm_format.format = MAC_WAVE_TYPE_PCM;
    cfg->pcm_format.samples_per_sec = pcm->sample_rate;
    cfg->pcm_format.channels = pcm->channels;
    cfg->pcm_format.bits_per_sample = MAC_WAVE_16BIT_PER_SAMPLE;
    cfg->pcm_format.block_align = (uint16_t)(pcm->channels * 2);
    cfg->pcm_format.avg_bytes_per_sec = pcm->sample_rate * pcm->channels * 2;
    cfg->total_pcm_frames = pcm->frames;
}

static bool append_result_bytes(convert_result_t* r, const uint8_t* data, uint32_t size)
{
    uint8_t* next = p_realloc(r->ape, (size_t)r->ape_size + size);
    if (P_UNLIKELY(!next))
    {
        return false;
    }
    memcpy(next + r->ape_size, data, size);
    r->ape = next;
    r->ape_size += size;
    r->ape_mac_owned = false;
    return true;
}

/* Pure-push chunked submit driver: feeds `data` in chunks (fixed or random),
 * retries on NEED_MORE, then finishes with the leftover tail. */
static bool push_chunked_driver(mac_encoder_t* enc, const uint8_t* data, size_t size, bool random_chunk, convert_result_t* r)
{
    size_t cap = 1u << 20;
    uint8_t* stage = p_malloc(cap);
    if (P_UNLIKELY(!stage))
    {
        return false;
    }
    size_t pos = 0;
    uint32_t avail = 0;
    bool ok = true;

    for (;;)
    {
        if (pos < size)
        {
            uint32_t take = random_chunk ? (1u + (uint32_t)(rand() % CHUNK_FIXED)) : CHUNK_FIXED;
            if ((uint64_t)take > size - pos)
            {
                take = (uint32_t)(size - pos);
            }
            if (cap - avail < take)
            {
                while (cap - avail < take)
                {
                    cap *= 2;
                }
                stage = p_realloc(stage, cap);
                if (P_UNLIKELY(!stage))
                {
                    return false;
                }
            }
            memcpy(stage + avail, data + pos, take);
            pos += take;
            avail += take;
        }

        if (avail == 0)
        {
            break;
        }

        uint8_t* p = stage;
        uint32_t n = avail;
        mac_error_t* e = NULL;
        if (!mac_encoder_submit_frames(enc, &p, NULL, &n, &e))
        {
            mac_error_code_e code = e ? e->code : MAC_ERROR_UNDEFINED;
            mac_error_free(e);
            if (code != MAC_NEED_MORE_DATA)
            {
                ok = false;
                break;
            }
            if (pos >= size)
            {
                break; /* can't complete a frame; pass the leftover to finish */
            }
            continue;
        }
        uint32_t consumed = (uint32_t)(p - stage);
        avail -= consumed;
        memmove(stage, p, avail);
    }

    if (ok)
    {
        mac_error_t* e = NULL;
        uint32_t tail = avail;
        if (!mac_encoder_finish(enc, avail ? stage : NULL, &tail, NULL, &e))
        {
            ok = false;
        }
        else if (!mac_encoder_finish(enc, NULL, &r->ape_size, &r->ape, &e))
        {
            ok = false;
        }
        else
        {
            r->ape_mac_owned = true;
        }
        if (!ok && e)
        {
            mac_error_print_and_free(e);
        }
    }
    p_free(stage);
    return ok;
}

/* Pure-push single-shot driver: hands all bytes to finish() at once. */
static bool push_finish_driver(mac_encoder_t* enc, const uint8_t* data, size_t size, convert_result_t* r)
{
    mac_error_t* e = NULL;
    uint32_t sz = (uint32_t)size;
    if (!mac_encoder_finish(enc, size ? data : NULL, &sz, NULL, &e))
    {
        if (e)
        {
            mac_error_print_and_free(e);
        }
        return false;
    }
    if (!mac_encoder_finish(enc, NULL, &r->ape_size, &r->ape, &e))
    {
        if (e)
        {
            mac_error_print_and_free(e);
        }
        return false;
    }
    r->ape_mac_owned = true;
    return true;
}

/* Push-pull chunked submit driver: loop submit (random *bytes) until EOF,
 * then let finish() handle the leftover tail and steal the product. */
static bool pull_chunked_driver(mac_encoder_t* enc, convert_result_t* r)
{
    for (;;)
    {
        uint8_t* dummy = NULL;
        uint32_t want = (uint32_t)rand(); /* random bytes (requirement) */
        mac_error_t* e = NULL;
        if (!mac_encoder_submit_frames(enc, &dummy, NULL, &want, &e))
        {
            if (!e)
            {
                return false;
            }
            mac_error_code_e code = e->code;
            if (code == MAC_EOF)
            {
                mac_error_free(e);
                break;
            }
            if (code == MAC_NEED_MORE_DATA)
            {
                mac_error_free(e);
                continue;
            }
            mac_error_print_and_free(e);
            return false;
        }
    }
    mac_error_t* e = NULL;
    if (!mac_encoder_finish(enc, NULL, &r->ape_size, &r->ape, &e))
    {
        if (e)
        {
            mac_error_print_and_free(e);
        }
        return false;
    }
    r->ape_mac_owned = true;
    return true;
}

/* Push-pull single-shot driver: finish() drives src->read() to EOF. */
static bool pull_finish_driver(mac_encoder_t* enc, convert_result_t* r)
{
    mac_error_t* e = NULL;
    if (!mac_encoder_finish(enc, NULL, &r->ape_size, &r->ape, &e))
    {
        if (e)
        {
            mac_error_print_and_free(e);
        }
        return false;
    }
    r->ape_mac_owned = true;
    return true;
}

static bool process_driver(mac_encoder_t* enc, const uint8_t* data, size_t size, bool random_chunk, convert_result_t* r)
{
    size_t stage_cap = 1u << 20;
    uint8_t* stage = p_malloc(stage_cap);
    if (P_UNLIKELY(!stage))
    {
        return false;
    }
    size_t pos = 0;
    uint32_t avail = 0;
    bool ok = true;

    while (pos < size || avail)
    {
        if (pos < size)
        {
            uint32_t take = random_chunk ? (1u + (uint32_t)(rand() % CHUNK_FIXED)) : CHUNK_FIXED;
            if ((uint64_t)take > size - pos)
            {
                take = (uint32_t)(size - pos);
            }
            if (stage_cap - avail < take)
            {
                while (stage_cap - avail < take)
                {
                    stage_cap *= 2;
                }
                stage = p_realloc(stage, stage_cap);
                if (P_UNLIKELY(!stage))
                {
                    return false;
                }
            }
            memcpy(stage + avail, data + pos, take);
            pos += take;
            avail += take;
        }

        if (!avail)
        {
            break;
        }

        uint32_t out_cap = avail * 2u + 64u;
        uint8_t* out = p_malloc(out_cap);
        if (P_UNLIKELY(!out))
        {
            ok = false;
            break;
        }
        uint8_t* p = stage;
        uint8_t* outp = out;
        uint32_t n = avail;
        mac_error_t* e = NULL;
        if (!mac_encoder_process_frames(enc, &p, &outp, &n, &e))
        {
            mac_error_code_e code = e ? e->code : MAC_ERROR_UNDEFINED;
            mac_error_free(e);
            p_free(out);
            if (code == MAC_NEED_MORE_DATA)
            {
                if (pos >= size)
                {
                    ok = false;
                    break;
                }
                continue;
            }
            ok = false;
            break;
        }
        if (n && !append_result_bytes(r, out, n))
        {
            p_free(out);
            ok = false;
            break;
        }
        p_free(out);
        uint32_t consumed = (uint32_t)(p - stage);
        if (!consumed && !n)
        {
            ok = false;
            break;
        }
        avail -= consumed;
        memmove(stage, p, avail);
    }

    p_free(stage);
    return ok;
}

/* ========================================================================== */
/*                                the 9 test functions                        */
/* ========================================================================== */

typedef struct _input {
    const uint8_t* data; /* wav bytes (is_wav) or raw PCM16 (else) */
    size_t size;
    bool is_wav;
    pcm16_t pcm;  /* view into data, or owned decode */
    uint8_t* hold; /* keeps the wav view alive; free with p_free */
} input_t;

static bool load_input(const char* path, input_t* in)
{
    memset(in, 0, sizeof(*in));
    uint8_t* file = read_file(path, &in->size);
    if (P_UNLIKELY(!file))
    {
        return false;
    }
    pcm16_t pv = {0};
    if (wav_parse(file, in->size, &pv))
    {
        in->data = file;
        in->is_wav = true;
        in->pcm = pv;
        in->hold = file;
        return true;
    }
    p_free(file);
    if (P_UNLIKELY(!ffmpeg_decode_file(path, &in->pcm)))
    {
        return false;
    }
    in->data = (const uint8_t*)in->pcm.data;
    in->size = (size_t)in->pcm.frames * in->pcm.channels * 2;
    return true;
}

/* 1: push, chunked submit, fixed chunks */
static bool core_push_submit(const input_t* in, convert_result_t* r)
{
    mac_error_t* e = NULL;
    mac_encoder_t* enc = in->is_wav ? mac_encoder_new() : (mac_encoder_t*)NULL;
    if (!enc)
    {
        mac_encoder_config_t cfg;
        build_encoder_cfg(&in->pcm, &cfg);
        enc = mac_encoder_new_with_config(&cfg, &e);
    }
    if (P_UNLIKELY(!enc))
    {
        if (e)
        {
            mac_error_print_and_free(e);
        }
        return false;
    }
    bool ok = push_chunked_driver(enc, in->data, in->size, false, r);
    mac_encoder_free(enc);
    return ok;
}

/* 2: push, single-shot finish */
static bool core_push_finish(const input_t* in, convert_result_t* r)
{
    mac_error_t* e = NULL;
    mac_encoder_t* enc = in->is_wav ? mac_encoder_new() : (mac_encoder_t*)NULL;
    if (!enc)
    {
        mac_encoder_config_t cfg;
        build_encoder_cfg(&in->pcm, &cfg);
        enc = mac_encoder_new_with_config(&cfg, &e);
    }
    if (P_UNLIKELY(!enc))
    {
        if (e)
        {
            mac_error_print_and_free(e);
        }
        return false;
    }
    bool ok = push_finish_driver(enc, in->data, in->size, r);
    mac_encoder_free(enc);
    return ok;
}

/* 3: push-pull source, chunked submit with random *bytes */
static bool core_source_submit(const input_t* in, convert_result_t* r)
{
    blob_src_t bs = { in->data, in->size, 0 };
    mac_data_source_t ds = {0};
    ds.read = blob_src_read;
    ds.close = blob_src_close;

    mac_error_t* e = NULL;
    mac_encoder_t* enc = in->is_wav ? mac_encoder_new_with_source(&ds, &bs) : (mac_encoder_t*)NULL;
    if (!enc)
    {
        mac_encoder_config_t cfg;
        build_encoder_cfg(&in->pcm, &cfg);
        enc = mac_encoder_new_full(&ds, &cfg, &bs, &e);
    }
    if (P_UNLIKELY(!enc))
    {
        if (e)
        {
            mac_error_print_and_free(e);
        }
        return false;
    }
    bool ok = pull_chunked_driver(enc, r);
    mac_encoder_free(enc);
    return ok;
}

/* 4: push-pull source, single-shot finish */
static bool core_source_finish(const input_t* in, convert_result_t* r)
{
    blob_src_t bs = { in->data, in->size, 0 };
    mac_data_source_t ds = {0};
    ds.read = blob_src_read;
    ds.close = blob_src_close;

    mac_error_t* e = NULL;
    mac_encoder_t* enc = in->is_wav ? mac_encoder_new_with_source(&ds, &bs) : (mac_encoder_t*)NULL;
    if (!enc)
    {
        mac_encoder_config_t cfg;
        build_encoder_cfg(&in->pcm, &cfg);
        enc = mac_encoder_new_full(&ds, &cfg, &bs, &e);
    }
    if (P_UNLIKELY(!enc))
    {
        if (e)
        {
            mac_error_print_and_free(e);
        }
        return false;
    }
    bool ok = pull_finish_driver(enc, r);
    mac_encoder_free(enc);
    return ok;
}

static bool test_convert_push_submit_with_cmac(const char* path, convert_result_t* r)
{
    input_t in = {0};
    if (P_UNLIKELY(!load_input(path, &in)))
    {
        return false;
    }
    bool ok = core_push_submit(&in, r);
    r->pcm = in.pcm;
    r->hold = in.hold;
    return ok;
}

static bool test_convert_push_finish_with_cmac(const char* path, convert_result_t* r)
{
    input_t in = {0};
    if (P_UNLIKELY(!load_input(path, &in)))
    {
        return false;
    }
    bool ok = core_push_finish(&in, r);
    r->pcm = in.pcm;
    r->hold = in.hold;
    return ok;
}

static bool test_convert_source_submit_with_cmac(const char* path, convert_result_t* r)
{
    input_t in = {0};
    if (P_UNLIKELY(!load_input(path, &in)))
    {
        return false;
    }
    bool ok = core_source_submit(&in, r);
    r->pcm = in.pcm;
    r->hold = in.hold;
    return ok;
}

static bool test_convert_source_finish_with_cmac(const char* path, convert_result_t* r)
{
    input_t in = {0};
    if (P_UNLIKELY(!load_input(path, &in)))
    {
        return false;
    }
    bool ok = core_source_finish(&in, r);
    r->pcm = in.pcm;
    r->hold = in.hold;
    return ok;
}

static bool test_convert_wav_push_submit_with_cmac(const uint8_t* wav, size_t size, convert_result_t* r)
{
    if (P_UNLIKELY(!wav_parse(wav, size, &r->pcm)))
    {
        return false;
    }
    mac_encoder_t* enc = mac_encoder_new();
    if (P_UNLIKELY(!enc))
    {
        return false;
    }
    bool ok = push_chunked_driver(enc, wav, size, false, r);
    mac_encoder_free(enc);
    return ok;
}

static bool test_convert_wav_push_finish_with_cmac(const uint8_t* wav, size_t size, convert_result_t* r)
{
    if (P_UNLIKELY(!wav_parse(wav, size, &r->pcm)))
    {
        return false;
    }
    mac_encoder_t* enc = mac_encoder_new();
    if (P_UNLIKELY(!enc))
    {
        return false;
    }
    bool ok = push_finish_driver(enc, wav, size, r);
    mac_encoder_free(enc);
    return ok;
}

static bool test_convert_wav_source_submit_with_cmac(const uint8_t* wav, size_t size, convert_result_t* r)
{
    if (P_UNLIKELY(!wav_parse(wav, size, &r->pcm)))
    {
        return false;
    }
    mac_encoder_t* enc = mac_encoder_new();
    if (P_UNLIKELY(!enc))
    {
        return false;
    }
    bool ok = push_chunked_driver(enc, wav, size, true, r);
    mac_encoder_free(enc);
    return ok;
}

static bool test_convert_wav_source_finish_with_cmac(const uint8_t* wav, size_t size, convert_result_t* r)
{
    if (P_UNLIKELY(!wav_parse(wav, size, &r->pcm)))
    {
        return false;
    }
    mac_encoder_t* enc = mac_encoder_new();
    if (P_UNLIKELY(!enc))
    {
        return false;
    }
    bool ok = push_finish_driver(enc, wav, size, r);
    mac_encoder_free(enc);
    return ok;
}

static bool core_process(const input_t* in, convert_result_t* r)
{
    mac_error_t* e = NULL;
    mac_encoder_t* enc = in->is_wav ? mac_encoder_new() : (mac_encoder_t*)NULL;
    if (!enc)
    {
        mac_encoder_config_t cfg;
        build_encoder_cfg(&in->pcm, &cfg);
        enc = mac_encoder_new_with_config(&cfg, &e);
    }
    if (P_UNLIKELY(!enc))
    {
        if (e)
        {
            mac_error_print_and_free(e);
        }
        return false;
    }
    bool ok = process_driver(enc, in->data, in->size, true, r);
    mac_encoder_free(enc);
    return ok;
}

static bool test_convert_process_with_cmac(const char* path, convert_result_t* r)
{
    input_t in = {0};
    if (P_UNLIKELY(!load_input(path, &in)))
    {
        return false;
    }
    bool ok = core_process(&in, r);
    r->pcm = in.pcm;
    r->hold = in.hold;
    return ok;
}

static const char* const g_fn_names[FN_CNT] = {
    "test_convert_push_submit_with_cmac",
    "test_convert_push_finish_with_cmac",
    "test_convert_source_submit_with_cmac",
    "test_convert_source_finish_with_cmac",
    "test_convert_wav_push_submit_with_cmac",
    "test_convert_wav_push_finish_with_cmac",
    "test_convert_wav_source_submit_with_cmac",
    "test_convert_wav_source_finish_with_cmac",
    "test_convert_process_with_cmac",
};

typedef bool (*convert_file_fn)(const char* path, convert_result_t* r);
typedef bool (*convert_wav_fn)(const uint8_t* wav, size_t size, convert_result_t* r);

static const convert_file_fn g_file_fns[4] = {
    test_convert_push_submit_with_cmac,
    test_convert_push_finish_with_cmac,
    test_convert_source_submit_with_cmac,
    test_convert_source_finish_with_cmac,
};

static const convert_wav_fn g_wav_fns[4] = {
    test_convert_wav_push_submit_with_cmac,
    test_convert_wav_push_finish_with_cmac,
    test_convert_wav_source_submit_with_cmac,
    test_convert_wav_source_finish_with_cmac,
};

static bool decode_process_stream(const uint8_t* data, uint32_t size, const pcm16_t* src, pcm16_t* out)
{
    mac_decoder_t* dec = mac_decoder_new();
    if (P_UNLIKELY(!dec))
    {
        return false;
    }
    uint64_t total_pcm_bytes = src->frames * src->channels * 2u;
    uint8_t* pcm = p_malloc(total_pcm_bytes ? (size_t)total_pcm_bytes : 1u);
    if (P_UNLIKELY(!pcm))
    {
        mac_decoder_free(dec);
        return false;
    }

    uint8_t* curr = (uint8_t*)data;
    uint32_t left = size;
    uint32_t produced_total = 0;
    bool ok = true;
    while (left)
    {
        uint8_t* ape_cur = curr;
        uint32_t n = left;
        uint32_t room = (uint32_t)(total_pcm_bytes - produced_total);
        mac_error_t* e = NULL;
        if (!mac_decoder_process_frames(dec, &ape_cur, n, pcm + produced_total, &room, &e))
        {
            if (e)
            {
                mac_error_print_and_free(e);
            }
            ok = false;
            break;
        }
        uint32_t consumed = (uint32_t)(ape_cur - curr);
        if (!consumed && !room)
        {
            ok = false;
            break;
        }
        curr = ape_cur;
        left -= consumed;
        produced_total += room;
    }

    mac_decoder_free(dec);
    if (!ok)
    {
        p_free(pcm);
        return false;
    }
    out->data = (int16_t*)pcm;
    out->frames = src->channels ? produced_total / (src->channels * 2u) : 0;
    out->sample_rate = src->sample_rate;
    out->channels = src->channels;
    out->owned = true;
    return true;
}

/* Same as decode_process_stream but with a pull source
 * (mac_decoder_new_with_source): the library reads the APEF stream from
 * src->read() itself; ape/in_size args are ignored. */
static bool decode_process_stream_pull(const uint8_t* data, uint32_t size, const pcm16_t* src, pcm16_t* out)
{
    blob_src_t bs = { data, size, 0 };
    mac_data_source_t ds = {0};
    ds.read = blob_src_read;
    ds.close = blob_src_close;
    mac_decoder_t* dec = mac_decoder_new_with_source(&ds, &bs);
    if (P_UNLIKELY(!dec))
    {
        return false;
    }
    uint64_t total_pcm_bytes = src->frames * src->channels * 2u;
    uint32_t capacity = 1u + (uint32_t)(rand() % 64u);
    uint8_t* pcm = p_malloc(capacity);
    if (P_UNLIKELY(!pcm))
    {
        mac_decoder_free(dec);
        return false;
    }

    uint32_t produced = 0;
    bool ok = true;
    for (;;)
    {
        uint32_t room = capacity - produced;
        mac_error_t* e = NULL;
        if (!mac_decoder_process_frames(dec, NULL, 0, pcm + produced, &room, &e))
        {
            if (e && e->code == MAC_NEED_MORE_SPACE)
            {
                uint32_t need = room + produced;
                uint8_t* nb = p_realloc(pcm, need);
                mac_error_free(e);
                if (P_UNLIKELY(!nb))
                {
                    ok = false;
                    break;
                }
                pcm = nb;
                capacity = need;
                continue;
            }
            if (e)
            {
                mac_error_print_and_free(e);
            }
            ok = false;
            break;
        }
        if (!room)
        {
            break; /* 源码读尽（EOF） */
        }
        produced += room;
    }

    mac_decoder_free(dec);
    if (!ok)
    {
        p_free(pcm);
        return false;
    }
    out->data = (int16_t*)pcm;
    out->frames = src->channels ? produced / (src->channels * 2u) : 0;
    out->sample_rate = src->sample_rate;
    out->channels = src->channels;
    out->owned = true;
    return true;
}

/* ========================================================================== */
/*                                  verification                              */
/* ========================================================================== */

static void verify_ape(const convert_result_t* r, const char* tag)
{
    if (P_UNLIKELY(!r->ape || !r->ape_size))
    {
        printf("  %s: no ape produced\n", tag);
        return;
    }
    printf("  %s: ape %u bytes\n", tag, r->ape_size);
    probe_blob(r->ape, r->ape_size);

    pcm16_t dec = {0};
    if (ffmpeg_decode_blob_to_pcm(r->ape, r->ape_size, &dec))
    {
        bool same = dec.frames == r->pcm.frames && dec.channels == r->pcm.channels &&
                    dec.sample_rate == r->pcm.sample_rate &&
                    (dec.frames == 0 ||
                     memcmp(dec.data, r->pcm.data, (size_t)(dec.frames * dec.channels * 2)) == 0);
        printf("  %s: PCM roundtrip %s  (decoded %llu frames %u Hz %u ch vs source %llu frames %u Hz %u ch)\n",
               tag, same ? "MATCH" : "MISMATCH", (unsigned long long)dec.frames, dec.sample_rate, dec.channels,
               (unsigned long long)r->pcm.frames, r->pcm.sample_rate, r->pcm.channels);
        p_free(dec.data);
    }
    else
    {
        printf("  %s: ffmpeg decode FAILED\n", tag);
    }
}

static void verify_process_stream(const convert_result_t* r, const char* tag)
{
    if (P_UNLIKELY(!r->ape || !r->ape_size))
    {
        printf("  %s: no process stream produced\n", tag);
        return;
    }
    pcm16_t dec = {0};
    if (!decode_process_stream(r->ape, r->ape_size, &r->pcm, &dec))
    {
        printf("  %s: process decode FAILED\n", tag);
        return;
    }
    bool same = dec.frames == r->pcm.frames && dec.channels == r->pcm.channels &&
                dec.sample_rate == r->pcm.sample_rate &&
                (dec.frames == 0 ||
                 memcmp(dec.data, r->pcm.data, (size_t)(dec.frames * dec.channels * 2)) == 0);
    printf("  %s: process PCM roundtrip %s  (decoded %llu frames %u Hz %u ch vs source %llu frames %u Hz %u ch)\n",
           tag, same ? "MATCH" : "MISMATCH", (unsigned long long)dec.frames, dec.sample_rate, dec.channels,
           (unsigned long long)r->pcm.frames, r->pcm.sample_rate, r->pcm.channels);
    p_free(dec.data);

    /* 同一条 APEF 流走拉模式（pull source）再解一遍。 */
    pcm16_t decp = {0};
    if (!decode_process_stream_pull(r->ape, r->ape_size, &r->pcm, &decp))
    {
        printf("  %s: process pull roundtrip FAILED\n", tag);
        return;
    }
    bool samep = decp.frames == r->pcm.frames && decp.channels == r->pcm.channels &&
                 decp.sample_rate == r->pcm.sample_rate &&
                 (decp.frames == 0 ||
                  memcmp(decp.data, r->pcm.data, (size_t)(decp.frames * decp.channels * 2)) == 0);
    printf("  %s: process pull PCM roundtrip %s  (decoded %llu frames %u Hz %u ch vs source %llu frames %u Hz %u ch)\n",
           tag, samep ? "MATCH" : "MISMATCH", (unsigned long long)decp.frames, decp.sample_rate, decp.channels,
           (unsigned long long)r->pcm.frames, r->pcm.sample_rate, r->pcm.channels);
    p_free(decp.data);
}

static void result_cleanup(convert_result_t* r)
{
    p_free(r->hold);
    if (r->pcm.owned)
    {
        p_free((void*)r->pcm.data);
    }
    if (r->ape)
    {
        if (r->ape_mac_owned)
        {
            mac_misc_free(r->ape);
        }
        else
        {
            p_free(r->ape);
        }
    }
    memset(r, 0, sizeof(*r));
}

/* ========================================================================== */
/*                                   dispatch                                 */
/* ========================================================================== */

static int pick_function(int type, bool wav_input)
{
    if (type >= 1 && type <= FN_CNT)
    {
        return type;
    }
    return wav_input ? 1 + rand() % FN_CNT : 1 + rand() % 4;
}

static void handle_file(const char* path, int type)
{
    const bool wav_input = file_is_wav(path);
    const int fn = pick_function(type, wav_input);
    convert_result_t r = {0};
    uint8_t* wav = NULL;
    size_t wav_size = 0;
    bool ok = false;

    printf("\n=== [%d] %s  (input: %s) ===\n", fn, g_fn_names[fn - 1], path);

    if (fn <= 4)
    {
        ok = g_file_fns[fn - 1](path, &r);
    }
    else if (fn == 9)
    {
        ok = test_convert_process_with_cmac(path, &r);
    }
    else if (wav_input)
    {
        wav = read_file(path, &wav_size);
        ok = wav && g_wav_fns[fn - 5](wav, wav_size, &r);
    }
    else
    {
        pcm16_t pcm = {0};
        if (ffmpeg_decode_file(path, &pcm))
        {
            wav = build_wav(pcm.data, (uint32_t)pcm.frames, pcm.sample_rate, pcm.channels, &wav_size);
            ok = wav && g_wav_fns[fn - 5](wav, wav_size, &r);
            p_free(pcm.data);
        }
    }

    if (ok)
    {
        if (fn == 9)
        {
            verify_process_stream(&r, g_fn_names[fn - 1]);
        }
        else
        {
            verify_ape(&r, g_fn_names[fn - 1]);
        }
    }
    else
    {
        printf("  CONVERT FAILED\n");
    }

    p_free(wav);
    result_cleanup(&r);
}

static bool is_dir(const char* path)
{
#ifdef _WIN32
    wchar_t* wpath = p_utf8_to_utf16(path, NULL);
    if (P_UNLIKELY(!wpath))
    {
        return false;
    }
    DWORD attrs = GetFileAttributesW(wpath);
    p_free(wpath);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

/* Directory traversal only picks up wav / flac / mp3 files. */
static bool is_audio_ext(const char* path)
{
    const char* dot = strrchr(path, '.');
    if (!dot || !dot[1])
    {
        return false;
    }
    return app_strcasecmp(dot, ".wav") == 0
        || app_strcasecmp(dot, ".flac") == 0
        || app_strcasecmp(dot, ".mp3") == 0;
}

static void list_dir(const char* dir, int type)
{
#ifdef _WIN32
    wchar_t* wdir = p_utf8_to_utf16(dir, NULL);
    if (P_UNLIKELY(!wdir))
    {
        return;
    }
    const size_t dlen = wcslen(wdir);
    wchar_t* pattern = p_malloc((dlen + 3) * sizeof(wchar_t));
    if (P_UNLIKELY(!pattern))
    {
        p_free(wdir);
        return;
    }
    wcscpy(pattern, wdir);
    size_t k = dlen;
    if (k && pattern[k - 1] != L'\\' && pattern[k - 1] != L'/')
    {
        pattern[k++] = L'\\';
    }
    pattern[k] = L'*';
    pattern[k + 1] = L'\0';

    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE)
    {
        p_free(pattern);
        p_free(wdir);
        return;
    }
    do
    {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
        {
            continue;
        }
        const size_t nlen = wcslen(fd.cFileName);
        wchar_t* wfull = p_malloc((dlen + nlen + 2) * sizeof(wchar_t));
        if (P_UNLIKELY(!wfull))
        {
            continue;
        }
        wcscpy(wfull, wdir);
        k = dlen;
        if (k && wfull[k - 1] != L'\\' && wfull[k - 1] != L'/')
        {
            wfull[k++] = L'\\';
        }
        wcscpy(wfull + k, fd.cFileName);
        char* full = p_utf16_to_utf8(wfull, NULL);
        p_free(wfull);
        if (P_UNLIKELY(!full))
        {
            continue;
        }
        if (is_audio_ext(full))
        {
            handle_file(full, type);
        }
        p_free(full);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    p_free(pattern);
    p_free(wdir);
#else
    DIR* d = opendir(dir);
    if (P_UNLIKELY(!d))
    {
        return;
    }
    const size_t dlen = strlen(dir);
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL)
    {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
        {
            continue;
        }
        const size_t nlen = strlen(ent->d_name);
        char* full = p_malloc(dlen + nlen + 2);
        if (P_UNLIKELY(!full))
        {
            continue;
        }
        strcpy(full, dir);
        size_t k = dlen;
        if (k && full[k - 1] != '/')
        {
            full[k++] = '/';
        }
        strcpy(full + k, ent->d_name);
        if (is_audio_ext(full))
        {
            handle_file(full, type);
        }
        p_free(full);
    }
    closedir(d);
#endif
}

static bool blob_to_input(const uint8_t* data, size_t size, input_t* in)
{
    memset(in, 0, sizeof(*in));
    if (P_UNLIKELY(!wav_parse(data, size, &in->pcm)))
    {
        return false;
    }
    in->data = data;
    in->size = size;
    in->is_wav = true;
    return true;
}

static void test_from_args(int type, char** paths, int npaths)
{
    for (int i = 0; i < npaths; i++)
    {
        const char* path = paths[i];
        if (is_dir(path))
        {
            list_dir(path, type);
        }
        else
        {
            handle_file(path, type);
        }
    }
}

static void test_from_blob(int type)
{
    size_t wav_size = 0;
    uint8_t* wav = NULL;
    const char* kind;

    if (rand() % 2 == 0)
    {
        wav = gen_noise_wav(&wav_size);
        kind = "noise";
    }
    else
    {
        wav = gen_sine_wav(&wav_size);
        kind = "sine";
    }
    if (P_UNLIKELY(!wav))
    {
        fprintf(stderr, "blob generation failed\n");
        return;
    }

    pcm16_t pv = {0};
    if (P_UNLIKELY(!wav_parse(wav, wav_size, &pv)))
    {
        p_free(wav);
        return;
    }

    const int fn = type ? type : 1 + rand() % FN_CNT;
    convert_result_t r = {0};
    r.pcm = pv;
    bool ok = false;

    printf("\n=== [%d] %s  (generated %s wav, %zu bytes, %llu frames %u Hz %u ch) ===\n",
           fn, g_fn_names[fn - 1], kind, wav_size,
           (unsigned long long)pv.frames, pv.sample_rate, pv.channels);

    if (fn <= 4)
    {
        input_t in = {0};
        if (blob_to_input(wav, wav_size, &in))
        {
            switch (fn)
            {
            case 1:
                ok = core_push_submit(&in, &r);
                break;
            case 2:
                ok = core_push_finish(&in, &r);
                break;
            case 3:
                ok = core_source_submit(&in, &r);
                break;
            default:
                ok = core_source_finish(&in, &r);
                break;
            }
        }
    }
    else if (fn == 9)
    {
        input_t in = {0};
        if (blob_to_input(wav, wav_size, &in))
        {
            ok = core_process(&in, &r);
        }
    }
    else
    {
        ok = g_wav_fns[fn - 5](wav, wav_size, &r);
    }

    if (ok)
    {
        if (fn == 9)
        {
            verify_process_stream(&r, g_fn_names[fn - 1]);
        }
        else
        {
            verify_ape(&r, g_fn_names[fn - 1]);
        }
    }
    else
    {
        printf("  CONVERT FAILED\n");
    }

    p_free(wav);
    result_cleanup(&r);
}

static void usage(const char* prog)
{
    fprintf(stderr,
            "usage: %s [-type 1..9] [path...]\n"
            "  1 test_convert_push_submit_with_cmac   (file -> pcm, config/WORKING, chunked submit)\n"
            "  2 test_convert_push_finish_with_cmac   (file -> pcm, config/WORKING, finish all)\n"
            "  3 test_convert_source_submit_with_cmac (file -> source, chunked submit, random bytes)\n"
            "  4 test_convert_source_finish_with_cmac (file -> source, finish all)\n"
            "  5 test_convert_wav_push_submit_with_cmac   (wav bytes, mac_encoder_new, chunked submit)\n"
            "  6 test_convert_wav_push_finish_with_cmac   (wav bytes, mac_encoder_new, finish all)\n"
            "  7 test_convert_wav_source_submit_with_cmac (wav bytes, mac_encoder_new, chunked submit random bytes)\n"
            "  8 test_convert_wav_source_finish_with_cmac (wav bytes, mac_encoder_new, finish all)\n"
            "  9 test_convert_process_with_cmac           (process stream, no sink/finish, roundtrip via decoder_process)\n"
            "\n"
            "wav input -> mac_encoder_new (PREPARE, probes the WAV header)\n"
            "other input -> decoded to PCM16, mac_encoder_new_with_config (WORKING)\n"
            "no path -> generate a random wav and convert it\n",
            prog);
}

int main(int argc, char** argv)
{
#ifdef _WIN32
    setlocale(LC_ALL, ".utf8");
#endif
    srand((unsigned int)time(NULL));

    int type = 0;
    const char* paths[64];
    int npaths = 0;

    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "-type") == 0 && i + 1 < argc)
        {
            type = atoi(argv[++i]);
        }
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0)
        {
            usage(argv[0]);
            return 0;
        }
        else if (npaths < 64)
        {
            paths[npaths++] = argv[i];
        }
    }

    if (type < 0 || type > FN_CNT)
    {
        usage(argv[0]);
        return 1;
    }

    if (npaths == 0)
    {
        test_from_blob(type);
    }
    else
    {
        test_from_args(type, (char**)paths, npaths);
    }

    return 0;
}
