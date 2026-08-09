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

#include "cmac.h"
#include "misc.h"

#define FN_CNT 6
#define CHUNK_FIXED 262144u

typedef struct _pcm16 {
    int16_t* data;
    uint64_t frames;
    uint32_t sample_rate;
    uint16_t channels;
    bool owned; /* true = free with mac_misc_free; false = free with p_free */
} pcm16_t;

/* ========================================================================== */
/*                                file helpers                                */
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
/*                                   wav helper                               */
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

/* ========================================================================== */
/*                                   blob source                              */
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

/* ========================================================================== */
/*                                cmac decode drivers                         */
/* ========================================================================== */

/* Query + steal the decoded PCM from finish(); fills out->sample_rate/channels.
 * The query call must come first: the steal call clears the decoded format.
 * get_format / get_frames are DONE-state queries (between the two finishes). */
static bool dec_finish_steal(mac_decoder_t* dec, pcm16_t* out)
{
    mac_error_t* err = NULL;
    uint32_t pcm_bytes = 0;
    if (!mac_decoder_submit_finish(dec, NULL, &pcm_bytes, NULL, &err))
    {
        if (err)
        {
            mac_error_print_and_free(err);
        }
        return false;
    }
    mac_wavefmt_t fmt;
    if (mac_decoder_get_format(dec, &fmt, NULL))
    {
        out->sample_rate = fmt.samples_per_sec;
        out->channels = fmt.channels;
    }
    uint64_t total_frames = 0;
    mac_decoder_get_frames(dec, &total_frames, NULL);
    uint8_t* pcm = NULL;
    if (!mac_decoder_submit_finish(dec, NULL, &pcm_bytes, &pcm, &err))
    {
        if (err)
        {
            mac_error_print_and_free(err);
        }
        return false;
    }
    out->data = (int16_t*)pcm;
    out->frames = out->channels ? pcm_bytes / ((uint32_t)out->channels * 2) : 0;
    out->owned = true;
    return true;
}

/* 1/6: push mode, chunked submit of random sizes, finish steals the PCM. */
static bool dec_push_submit_driver(mac_decoder_t* dec, const uint8_t* ape, uint32_t ape_size, pcm16_t* out)
{
    const uint32_t slack = 64u;
    uint8_t* file_buff = p_malloc((size_t)ape_size + slack);
    if (P_UNLIKELY(!file_buff))
    {
        return false;
    }
    memset(file_buff + ape_size, 0, slack);
    memcpy(file_buff, ape, ape_size);

    size_t consumed = 0;
    uint32_t chunk = 1u + (uint32_t)(rand() % CHUNK_FIXED);
    bool ok = true;
    mac_error_t* err = NULL;
    while (consumed < ape_size)
    {
        // mac_error_t* err = NULL;
        uint8_t* curr = file_buff + consumed;
        uint32_t left = ape_size - (uint32_t)consumed;
        uint32_t bytes = chunk < left ? chunk : left;
        uint8_t* p = curr;
        if (!mac_decoder_submit_frames(dec, &p, NULL, &bytes, &err))
        {
            // printf("err: %p\n", err);
            if (err && err->code == MAC_NEED_MORE_DATA)
            {
                // mac_error_free(err);
                // err = NULL;
                if (chunk < left)
                {
                    chunk = chunk > (left / 2u) ? left : (chunk * 2u);
                    continue;
                }
                break;
            }
            if (err)
            {
                printf("err: %s\n", err->message);
                // mac_error_print_and_free(err);
            }
            ok = false;
            break;
        }
        consumed += (uint32_t)(p - curr);
        chunk = 1u + (uint32_t)(rand() % CHUNK_FIXED);
    }
    mac_error_free(err);
    if (ok)
    {
        uint32_t remain = ape_size - (uint32_t)consumed;
        if (remain)
        {
            memset(file_buff, 0, consumed);
            memmove(file_buff, file_buff + consumed, remain);
        }
        uint32_t pcm_bytes = remain;
        err = NULL;
        if (!mac_decoder_submit_finish(dec, remain ? file_buff : NULL, &pcm_bytes, NULL, &err))
        {
            if (err)
            {
                mac_error_print_and_free(err);
            }
            ok = false;
        }
        else
        {
            ok = dec_finish_steal(dec, out);
        }
    }
    p_free(file_buff);
    return ok;
}

/* 2/6: push mode, single-shot finish of the whole blob. */
static bool dec_push_finish_driver(mac_decoder_t* dec, const uint8_t* ape, uint32_t ape_size, pcm16_t* out)
{
    const uint32_t slack = 64u;
    uint8_t* file_buff = p_malloc((size_t)ape_size + slack);
    if (P_UNLIKELY(!file_buff))
    {
        return false;
    }
    memset(file_buff + ape_size, 0, slack);
    memcpy(file_buff, ape, ape_size);

    uint32_t pcm_bytes = ape_size;
    mac_error_t* err = NULL;
    if (!mac_decoder_submit_finish(dec, file_buff, &pcm_bytes, NULL, &err))
    {
        if (err)
        {
            mac_error_print_and_free(err);
        }
        p_free(file_buff);
        return false;
    }
    bool ok = dec_finish_steal(dec, out);
    p_free(file_buff);
    return ok;
}

/* 3/6: push-pull mode, chunked submit with random *bytes until EOF. */
static bool dec_source_submit_driver(mac_decoder_t* dec, pcm16_t* out)
{
    for (;;)
    {
        uint8_t* dummy = NULL;
        uint32_t want = 1u + (uint32_t)(rand() % CHUNK_FIXED);
        mac_error_t* err = NULL;
        if (!mac_decoder_submit_frames(dec, &dummy, NULL, &want, &err))
        {
            if (!err)
            {
                return false;
            }
            mac_error_code_e code = err->code;
            if (code == MAC_EOF)
            {
                mac_error_free(err);
                break;
            }
            if (code == MAC_NEED_MORE_DATA)
            {
                mac_error_free(err);
                continue;
            }
            mac_error_print_and_free(err);
            return false;
        }
    }
    return dec_finish_steal(dec, out);
}

/* 4/6: push-pull mode, finish() drives src->read() to EOF. */
static bool dec_source_finish_driver(mac_decoder_t* dec, pcm16_t* out)
{
    return dec_finish_steal(dec, out);
}

/* Run a process-mode decode over the whole `ape` in caller-grown buffer.
 * Returns a p_malloc'd PCM buffer (free with p_free) or NULL on failure.
 * Exercises the NEED_MORE_SPACE grow-retry contract. */
static uint8_t* process_decode_all(mac_decoder_t* dec, const uint8_t* ape, uint32_t ape_size, uint32_t* produced_out)
{
    uint8_t* curr = (uint8_t*)ape;
    uint32_t left = ape_size;
    uint32_t capacity = 1u + (uint32_t)(rand() % CHUNK_FIXED);
    uint8_t* pcm = p_malloc(capacity);
    if (P_UNLIKELY(!pcm))
    {
        return NULL;
    }
    uint32_t produced_total = 0;
    while (left)
    {
        uint8_t* base = curr;
        uint32_t room = capacity - produced_total;
        uint32_t n = left;
        mac_error_t* err = NULL;
        if (!mac_decoder_process_frames(dec, &base, n, pcm + produced_total, &room, &err))
        {
            if (err && err->code == MAC_NEED_MORE_SPACE)
            {
                /* room == 下一帧所需最小容量；新容量须容纳已产 + 该帧。 */
                uint32_t need = room + produced_total;
                uint8_t* nb = p_realloc(pcm, need);
                mac_error_free(err);
                if (P_UNLIKELY(!nb))
                {
                    p_free(pcm);
                    return NULL;
                }
                pcm = nb;
                capacity = need;
                continue;
            }
            if (err)
            {
                mac_error_print_and_free(err);
            }
            p_free(pcm);
            return NULL;
        }
        uint32_t consumed = (uint32_t)(base - curr);
        if (!consumed && !room)
        {
            p_free(pcm);
            return NULL;
        }
        curr = base;
        left -= consumed;
        produced_total += room;
    }
    mac_error_t* finish_err = NULL;
    if (!mac_decoder_process_finish(dec, &curr, left, NULL, NULL, &finish_err))
    {
        if (finish_err)
        {
            mac_error_print_and_free(finish_err);
        }
        p_free(pcm);
        return NULL;
    }
    *produced_out = produced_total;
    return pcm;
}

/* 5/6: process mode, direct streaming decode into a caller-owned buffer
 * (mac_decoder_process_frames; dual format). Covers: pcm == NULL header
 * query, NEED_MORE_SPACE grow-retry, and mac_decoder_reset() reuse. */
static bool dec_process_driver(mac_decoder_t* dec, const uint8_t* ape, uint32_t ape_size, pcm16_t* out)
{
    uint8_t* curr = (uint8_t*)ape;
    uint32_t left = ape_size;

    /* pcm == NULL: parse/query only — no input consumed for .ape. */
    mac_error_t* err = NULL;
    if (!mac_decoder_process_frames(dec, &curr, left, NULL, NULL, &err))
    {
        if (err)
        {
            mac_error_print_and_free(err);
        }
        return false;
    }
    mac_wavefmt_t fmt;
    if (mac_decoder_get_format(dec, &fmt, NULL))
    {
        out->sample_rate = fmt.samples_per_sec;
        out->channels = fmt.channels;
    }

    uint32_t produced = 0;
    uint8_t* pcm = process_decode_all(dec, ape, ape_size, &produced);
    if (!pcm)
    {
        return false;
    }

    /* mac_decoder_reset 复用：解码第二遍，两次产物必须逐字节一致。 */
    mac_decoder_reset(dec);
    uint32_t produced2 = 0;
    uint8_t* pcm2 = process_decode_all(dec, ape, ape_size, &produced2);
    if (!pcm2 || produced2 != produced || memcmp(pcm, pcm2, produced) != 0)
    {
        printf("  reset-reuse PCM MISMATCH\n");
        p_free(pcm2);
        p_free(pcm);
        return false;
    }
    p_free(pcm2);

    out->data = (int16_t*)pcm;
    out->frames = out->channels ? produced / ((uint32_t)out->channels * 2) : 0;
    out->owned = false;
    return true;
}

/* 6/6: push-pull + process mode: mac_decoder_process_frames with a pull
 * source. The ape/in_size args are ignored (pass NULL/0); the library
 * reads from dec->pull->src. Covers the pcm == NULL header query and
 * the NEED_MORE_SPACE grow-retry contract in pull mode. */
static bool dec_source_process_driver(mac_decoder_t* dec, pcm16_t* out)
{
    /* pcm == NULL: 仅解析/查询（拉模式：从源解析容器头，不产数据） */
    mac_error_t* err = NULL;
    if (!mac_decoder_process_frames(dec, NULL, 0, NULL, NULL, &err))
    {
        if (err)
        {
            mac_error_print_and_free(err);
        }
        return false;
    }
    mac_wavefmt_t fmt;
    if (mac_decoder_get_format(dec, &fmt, NULL))
    {
        out->sample_rate = fmt.samples_per_sec;
        out->channels = fmt.channels;
    }

    uint32_t capacity = 1u + (uint32_t)(rand() % CHUNK_FIXED);
    uint8_t* pcm = p_malloc(capacity);
    if (P_UNLIKELY(!pcm))
    {
        return false;
    }
    uint32_t produced = 0;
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
                    p_free(pcm);
                    return false;
                }
                pcm = nb;
                capacity = need;
                continue;
            }
            if (e)
            {
                mac_error_print_and_free(e);
            }
            p_free(pcm);
            return false;
        }
        if (!room)
        {
            break; /* 源码读尽（EOF） */
        }
        produced += room;
    }

    out->data = (int16_t*)pcm;
    out->frames = out->channels ? produced / ((uint32_t)out->channels * 2) : 0;
    out->owned = false;
    return true;
}

/* ========================================================================== */
/*                                the 6 test functions                        */
/* ========================================================================== */

typedef struct _decode_ctx {
    const uint8_t* ape;
    uint32_t ape_size;
} decode_ctx_t;

static bool test_decode_push_submit_with_cmac(const decode_ctx_t* c, pcm16_t* out)
{
    mac_decoder_t* dec = mac_decoder_new();
    if (!dec)
    {
        return false;
    }
    bool ok = dec_push_submit_driver(dec, c->ape, c->ape_size, out);
    mac_decoder_free(dec);
    return ok;
}

static bool test_decode_push_finish_with_cmac(const decode_ctx_t* c, pcm16_t* out)
{
    mac_decoder_t* dec = mac_decoder_new();
    if (!dec)
    {
        return false;
    }
    bool ok = dec_push_finish_driver(dec, c->ape, c->ape_size, out);
    mac_decoder_free(dec);
    return ok;
}

static bool test_decode_source_submit_with_cmac(const decode_ctx_t* c, pcm16_t* out)
{
    blob_src_t bs = { c->ape, c->ape_size, 0 };
    mac_data_source_t ds = {0};
    ds.read = blob_src_read;
    ds.close = blob_src_close;
    mac_decoder_t* dec = mac_decoder_new_with_source(&ds, &bs);
    if (!dec)
    {
        return false;
    }
    bool ok = dec_source_submit_driver(dec, out);
    mac_decoder_free(dec);
    return ok;
}

static bool test_decode_source_finish_with_cmac(const decode_ctx_t* c, pcm16_t* out)
{
    blob_src_t bs = { c->ape, c->ape_size, 0 };
    mac_data_source_t ds = {0};
    ds.read = blob_src_read;
    ds.close = blob_src_close;
    mac_decoder_t* dec = mac_decoder_new_with_source(&ds, &bs);
    if (!dec)
    {
        return false;
    }
    bool ok = dec_source_finish_driver(dec, out);
    mac_decoder_free(dec);
    return ok;
}

static bool test_decode_process_with_cmac(const decode_ctx_t* c, pcm16_t* out)
{
    mac_decoder_t* dec = mac_decoder_new();
    if (!dec)
    {
        return false;
    }
    bool ok = dec_process_driver(dec, c->ape, c->ape_size, out);
    mac_decoder_free(dec);
    return ok;
}

static bool test_decode_process_pull_with_cmac(const decode_ctx_t* c, pcm16_t* out)
{
    blob_src_t bs = { c->ape, c->ape_size, 0 };
    mac_data_source_t ds = {0};
    ds.read = blob_src_read;
    ds.close = blob_src_close;
    mac_decoder_t* dec = mac_decoder_new_with_source(&ds, &bs);
    if (!dec)
    {
        return false;
    }
    bool ok = dec_source_process_driver(dec, out);
    if (ok)
    {
        /* mac_decoder_reset 复用：源回卷后解码第二遍，两次产物必须逐字节一致。 */
        pcm16_t second = {0};
        bs.pos = 0;
        mac_decoder_reset(dec);
        if (!dec_source_process_driver(dec, &second) ||
            second.frames != out->frames ||
            (second.frames && memcmp(second.data, out->data, (size_t)(out->frames * out->channels * 2)) != 0))
        {
            printf("  reset-reuse PCM MISMATCH\n");
            ok = false;
        }
        if (second.data)
        {
            p_free(second.data);
        }
        if (!ok)
        {
            p_free(out->data);
            out->data = NULL;
            out->frames = 0;
        }
    }
    mac_decoder_free(dec);
    return ok;
}

static const char* const g_fn_names[FN_CNT] = {
    "test_decode_push_submit_with_cmac",
    "test_decode_push_finish_with_cmac",
    "test_decode_source_submit_with_cmac",
    "test_decode_source_finish_with_cmac",
    "test_decode_process_with_cmac",
    "test_decode_process_pull_with_cmac",
};

typedef bool (*decode_fn)(const decode_ctx_t* c, pcm16_t* out);

static const decode_fn g_fns[FN_CNT] = {
    test_decode_push_submit_with_cmac,
    test_decode_push_finish_with_cmac,
    test_decode_source_submit_with_cmac,
    test_decode_source_finish_with_cmac,
    test_decode_process_with_cmac,
    test_decode_process_pull_with_cmac,
};

/* ========================================================================== */
/*                                  verification                              */
/* ========================================================================== */

/* File case: decode with cmac and ffmpeg, compare the PCM products. */
static void verify_against_ffmpeg(const char* path, const pcm16_t* dec)
{
    pcm16_t ff = {0};
    if (P_UNLIKELY(!ffmpeg_decode_file(path, &ff)))
    {
        printf("  ffmpeg decode FAILED\n");
        return;
    }
    bool same = ff.frames == dec->frames && ff.channels == dec->channels &&
                ff.sample_rate == dec->sample_rate &&
                (dec->frames == 0 ||
                 memcmp(ff.data, dec->data, (size_t)(dec->frames * dec->channels * 2)) == 0);
    printf("  PCM %s  (cmac %llu frames %u Hz %u ch vs ffmpeg %llu frames %u Hz %u ch)\n",
           same ? "MATCH" : "MISMATCH", (unsigned long long)dec->frames, dec->sample_rate, dec->channels,
           (unsigned long long)ff.frames, ff.sample_rate, ff.channels);
    p_free(ff.data);
}

/* Folder case: decode with cmac, wrap the PCM in a WAV, probe with ffmpeg. */
static void probe_decoded_pcm(const pcm16_t* dec)
{
    size_t wav_size = 0;
    uint8_t* wav = build_wav(dec->data, (uint32_t)dec->frames, dec->sample_rate, dec->channels, &wav_size);
    if (P_UNLIKELY(!wav))
    {
        printf("  wav wrap FAILED\n");
        return;
    }
    printf("  decoded %llu frames %u Hz %u ch -> ", (unsigned long long)dec->frames, dec->sample_rate, dec->channels);
    probe_blob(wav, wav_size);
    p_free(wav);
}

static void result_cleanup(pcm16_t* pcm)
{
    if (pcm->owned)
    {
        mac_misc_free(pcm->data);
    }
    else
    {
        p_free(pcm->data);
    }
    memset(pcm, 0, sizeof(*pcm));
}

/* ========================================================================== */
/*                                   dispatch                                 */
/* ========================================================================== */

static void handle_file(const char* path, int type)
{
    size_t size = 0;
    uint8_t* ape = read_file(path, &size);
    if (P_UNLIKELY(!ape))
    {
        printf("  READ FAILED\n");
        return;
    }
    if (size < 4 || (memcmp(ape, "MAC ", 4) != 0 && memcmp(ape, "MACF", 4) != 0))
    {
        printf("  not an APE file\n");
        p_free(ape);
        return;
    }

    const int fn = type ? type : 1 + rand() % FN_CNT;
    decode_ctx_t c = { ape, (uint32_t)size };
    pcm16_t dec = {0};

    printf("\n=== [%d] %s  (input: %s, %zu bytes) ===\n", fn, g_fn_names[fn - 1], path, size);
    if (g_fns[fn - 1](&c, &dec))
    {
        printf("  cmac decode: %llu frames %u Hz %u ch\n",
               (unsigned long long)dec.frames, dec.sample_rate, dec.channels);
        verify_against_ffmpeg(path, &dec);
    }
    else
    {
        printf("  DECODE FAILED\n");
    }

    result_cleanup(&dec);
    p_free(ape);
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

/* Non-recursive directory traversal; only picks up .ape files. */
static bool is_ape_ext(const char* path)
{
    const char* dot = strrchr(path, '.');
    if (!dot || !dot[1])
    {
        return false;
    }
    return app_strcasecmp(dot, ".ape") == 0;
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
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            continue; /* non-recursive */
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
        if (is_ape_ext(full))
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
        if (!is_dir(full) && is_ape_ext(full))
        {
            handle_file(full, type);
        }
        p_free(full);
    }
    closedir(d);
#endif
}

static void usage(const char* prog)
{
    fprintf(stderr,
            "usage: %s [-type 1..6] [path...]\n"
            "  1 test_decode_push_submit_with_cmac   (push mode, mac_decoder_new, chunked submit random sizes)\n"
            "  2 test_decode_push_finish_with_cmac   (push mode, mac_decoder_new, finish all)\n"
            "  3 test_decode_source_submit_with_cmac (push-pull mode, mac_decoder_new_with_source, chunked submit random)\n"
            "  4 test_decode_source_finish_with_cmac (push-pull mode, mac_decoder_new_with_source, finish all)\n"
            "  5 test_decode_process_with_cmac       (process mode, mac_decoder_process_frames, grow-retry + reset reuse)\n"
            "  6 test_decode_process_pull_with_cmac  (push-pull + process, pull source, grow-retry + reset reuse)\n"
            "\n"
            "ape file  -> decode with cmac and ffmpeg, compare the PCM\n"
            "folder    -> decode each .ape with cmac, probe the product with ffmpeg\n"
            "no path   -> print this help and exit\n",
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
        usage(argv[0]);
        return 0;
    }

    for (int i = 0; i < npaths; i++)
    {
        if (is_dir(paths[i]))
        {
            list_dir(paths[i], type);
        }
        else
        {
            handle_file(paths[i], type);
        }
    }

    return 0;
}
