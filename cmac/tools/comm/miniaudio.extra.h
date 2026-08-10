#pragma once
#include <stdio.h>
#include <opusfile.h>
#include <vorbis/vorbisfile.h>
#include <wavpack/wavpack.h>

#include "cmac.h"
#include "miniaudio.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef PR_UNLIKELY
#define PR_UNLIKELY(x) (__builtin_expect(!!(x), 0))
#endif

typedef struct _fu_custom_decoder_opus {
    ma_data_source_base ds; /* The libopus decoder can be used independently as a data source. */
    ma_read_proc onRead;
    ma_seek_proc onSeek;
    ma_tell_proc onTell;
    ma_format format; /* Will be either f32 or s16. */
    OggOpusFile* file;
    void* usd;
} fu_custom_decoder_opus_t;
ma_result fu_decoder_opus_init(ma_read_proc onRead, ma_seek_proc onSeek, ma_tell_proc onTell, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_opus_t* opus, void* usd);
ma_result fu_decoder_opus_init_file(const char* path, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_opus_t* opus);
void fu_decoder_opus_uninit(fu_custom_decoder_opus_t* opus, const ma_allocation_callbacks* alloc);

typedef struct _fu_custom_decoder_vorbis {
    ma_data_source_base ds; /* The libvorbis decoder can be used independently as a data source. */
    ma_read_proc onRead;
    ma_seek_proc onSeek;
    ma_tell_proc onTell;
    ma_format format; /* Will be either f32 or s16. */
    OggVorbis_File file;
    void* usd;
} fu_custom_decoder_vorbis_t;
ma_result fu_decoder_vorbis_init(ma_read_proc onRead, ma_seek_proc onSeek, ma_tell_proc onTell, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_vorbis_t* vorbis, void* usd);
ma_result fu_decoder_vorbis_init_file(const char* path, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_vorbis_t* vorbis);
void fu_decoder_vorbis_uninit(fu_custom_decoder_vorbis_t* vorbis, const ma_allocation_callbacks* alloc);

typedef struct _fu_custom_decoder_wavpack {
    ma_data_source_base ds; /* The libwavpack decoder can be used independently as a data source. */
    ma_read_proc onRead;
    ma_seek_proc onSeek;
    ma_tell_proc onTell;
    ma_format format; /* Will be either f32 or s16. */
    WavpackContext* ctx;
    int32_t* buff;
    uint32_t buffSize;
    void* usd;
} fu_custom_decoder_wavpack_t;
ma_result fu_decoder_wavpack_init(ma_read_proc onRead, ma_seek_proc onSeek, ma_tell_proc onTell, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_wavpack_t* wavpack, void* usd);
ma_result fu_decoder_wavpack_init_file(const char* path, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_wavpack_t* wavpack);
void fu_decoder_wavpack_uninit(fu_custom_decoder_wavpack_t* wavpack, const ma_allocation_callbacks* alloc);

typedef struct _fu_custom_decoder_ape {
    ma_data_source_base ds; /* The cmac decoder can be used independently as a data source. */
    ma_read_proc onRead;
    ma_seek_proc onSeek;
    ma_tell_proc onTell;
    ma_format format; /* Will be either f32 or s16. */
    mac_decoder_t* dec;
    mac_wavefmt_t wfe;
    uint64_t total;      /* total pcm frames, 0 if unknown */
    uint64_t cursor;     /* pcm frames served so far */
    uint8_t* sink;       /* raw s16 pcm staging buffer */
    uint32_t sink_cap;   /* allocated bytes */
    uint32_t sink_write; /* bytes decoded but not yet served */
    uint32_t sink_read;  /* served offset inside sink */
    FILE* file;          /* non-NULL when opened via fu_decoder_ape_init_file */
    void* usd;
} fu_custom_decoder_ape_t;
ma_result fu_decoder_ape_init(ma_read_proc onRead, ma_seek_proc onSeek, ma_tell_proc onTell, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_ape_t* ape, void* usd);
ma_result fu_decoder_ape_init_file(const char* path, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_ape_t* ape);
void fu_decoder_ape_uninit(fu_custom_decoder_ape_t* ape, const ma_allocation_callbacks* alloc);

typedef struct _fu_custom_decoder_ape_push {
    ma_data_source_base ds; /* The cmac push-mode decoder can be used independently as a data source. */
    ma_read_proc onRead;
    ma_seek_proc onSeek;
    ma_tell_proc onTell;
    ma_format format; /* Will be either f32 or s16. */
    uint8_t* pcm;         /* owned interleaved s16 PCM, release with mac_misc_free() */
    uint32_t pcm_bytes;   /* total bytes of pcm */
    uint32_t channels;
    uint32_t sample_rate;
    uint64_t total;       /* total pcm frames */
    uint64_t cursor;      /* next pcm frame to serve */
    FILE* file;           /* non-NULL when opened via fu_decoder_ape_push_init_file */
    void* usd;
} fu_custom_decoder_ape_push_t;
ma_result fu_decoder_ape_push_init(ma_read_proc onRead, ma_seek_proc onSeek, ma_tell_proc onTell, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_ape_push_t* ape, void* usd);
ma_result fu_decoder_ape_push_init_file(const char* path, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_ape_push_t* ape);
void fu_decoder_ape_push_uninit(fu_custom_decoder_ape_push_t* ape, const ma_allocation_callbacks* alloc);

typedef struct _fu_custom_decoder_ape_pull {
    ma_data_source_base ds; /* The cmac push-pull decoder can be used independently as a data source. */
    ma_read_proc onRead;
    ma_seek_proc onSeek;
    ma_tell_proc onTell;
    ma_format format; /* Will be either f32 or s16. */
    mac_decoder_t* dec;       /* decoder kept while driving at init */
    uint8_t* pcm;         /* owned interleaved s16 PCM, release with mac_misc_free() */
    uint32_t pcm_bytes;   /* total bytes of pcm */
    uint32_t channels;
    uint32_t sample_rate;
    uint64_t total;       /* total pcm frames */
    uint64_t cursor;      /* next pcm frame to serve */
    FILE* file;           /* non-NULL when opened via fu_decoder_ape_pull_init_file */
    void* usd;
} fu_custom_decoder_ape_pull_t;
ma_result fu_decoder_ape_pull_init(ma_read_proc onRead, ma_seek_proc onSeek, ma_tell_proc onTell, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_ape_pull_t* ape, void* usd);
ma_result fu_decoder_ape_pull_init_file(const char* path, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, fu_custom_decoder_ape_pull_t* ape);
void fu_decoder_ape_pull_uninit(fu_custom_decoder_ape_pull_t* ape, const ma_allocation_callbacks* alloc);

#ifdef __cplusplus
}
#endif
