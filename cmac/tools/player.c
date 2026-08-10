#include <locale.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdatomic.h>
#include <pthread.h>
#include <time.h>
#include <stdbool.h>
#include <stddef.h>

#include <uv.h>

#include "cter.h"
#include "misc.h"
#define MA_ENABLE_ONLY_SPECIFIC_BACKENDS
#ifdef _WIN32
#define MA_ENABLE_WASAPI
#else
#define MA_ENABLE_ALSA
#endif
#define MA_NO_GENERATION
#define MA_NO_NODE_GRAPH
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"
#include "miniaudio.extra.h"
#include "tinyfiledialogs.h"

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

#define DEF_SAMPLE_RATE      44100
#define DEF_CHANNELS         2
#define DEF_SEEK_STEP        5
#define DEF_UI_TIMER_MS      500
#define DEF_ESC_WAIT_MS      80
#define DEF_RING_NODE_COUNT  13
#define DEF_RING_NODE_FRAMES DEF_SAMPLE_RATE
#define DEF_RING_NODE_SIZE   (DEF_RING_NODE_FRAMES * DEF_CHANNELS)
#define DEF_PROD_SLEEP_MS    5000
#define DEF_SEEK_FRAMES     (DEF_SEEK_STEP * DEF_SAMPLE_RATE)


#pragma region extra_decoders
#pragma region extra_decoders_opus
static ma_result ma_decoding_backend_init__opus(void* usd, ma_read_proc onRead, ma_seek_proc onSeek, ma_tell_proc onTell, void* cbUsd, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, ma_data_source** backend)
{
    (void)usd;
    fu_custom_decoder_opus_t* opus = (fu_custom_decoder_opus_t*)ma_malloc(sizeof(fu_custom_decoder_opus_t), alloc);
    ma_result res = fu_decoder_opus_init(onRead, onSeek, onTell, config, alloc, opus, cbUsd);
    if (!res) {
        *backend = opus;
        return MA_SUCCESS;
    }
    ma_free(opus, alloc);
    return res;
}

static ma_result ma_decoding_backend_init_file__opus(void* usd, const char* path, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, ma_data_source** backend)
{
    (void)usd;
    fu_custom_decoder_opus_t* opus = (fu_custom_decoder_opus_t*)ma_malloc(sizeof(fu_custom_decoder_opus_t), alloc);
    ma_result res = fu_decoder_opus_init_file(path, config, alloc, opus);
    if (!res) {
        *backend = opus;
        return MA_SUCCESS;
    }
    ma_free(opus, alloc);
    return res;
}

static void ma_decoding_backend_uninit__opus(void* usd, ma_data_source* backend, const ma_allocation_callbacks* alloc)
{
    (void)usd;
    fu_decoder_opus_uninit((fu_custom_decoder_opus_t*)backend, alloc);
    ma_free(backend, alloc);
}

static ma_decoding_backend_vtable def_ma_decoding_backend_vtable_opus = {
    .onInit = ma_decoding_backend_init__opus,
    .onInitFile = ma_decoding_backend_init_file__opus,
    .onUninit = ma_decoding_backend_uninit__opus
};

#pragma endregion
#pragma region extra_decoders_vorbis
static ma_result ma_decoding_backend_init__vorbis(void* usd, ma_read_proc onRead, ma_seek_proc onSeek, ma_tell_proc onTell, void* cbUsd, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, ma_data_source** backend)
{
    (void)usd;
    fu_custom_decoder_vorbis_t* vorbis = (fu_custom_decoder_vorbis_t*)ma_malloc(sizeof(fu_custom_decoder_vorbis_t), alloc);
    ma_result res = fu_decoder_vorbis_init(onRead, onSeek, onTell, config, alloc, vorbis, cbUsd);
    if (!res) {
        *backend = vorbis;
        return MA_SUCCESS;
    }
    ma_free(vorbis, alloc);
    return res;
}

static ma_result ma_decoding_backend_init_file__vorbis(void* usd, const char* path, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, ma_data_source** backend)
{
    (void)usd;
    fu_custom_decoder_vorbis_t* vorbis = (fu_custom_decoder_vorbis_t*)ma_malloc(sizeof(fu_custom_decoder_vorbis_t), alloc);
    ma_result res = fu_decoder_vorbis_init_file(path, config, alloc, vorbis);
    if (!res) {
        *backend = vorbis;
        return MA_SUCCESS;
    }
    ma_free(vorbis, alloc);
    return res;
}

static void ma_decoding_backend_uninit__vorbis(void* usd, ma_data_source* backend, const ma_allocation_callbacks* alloc)
{
    (void)usd;
    fu_decoder_vorbis_uninit((fu_custom_decoder_vorbis_t*)backend, alloc);
    ma_free(backend, alloc);
}

static ma_decoding_backend_vtable def_ma_decoding_backend_vtable_vorbis = {
    .onInit = ma_decoding_backend_init__vorbis,
    .onInitFile = ma_decoding_backend_init_file__vorbis,
    .onUninit = ma_decoding_backend_uninit__vorbis
};
#pragma endregion
#pragma region extra_decoders_wavpack
static ma_result ma_decoding_backend_init__wavpack(void* usd, ma_read_proc onRead, ma_seek_proc onSeek, ma_tell_proc onTell, void* cbUsd, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, ma_data_source** backend)
{
    (void)usd;
    fu_custom_decoder_wavpack_t* wavpack = (fu_custom_decoder_wavpack_t*)ma_malloc(sizeof(fu_custom_decoder_wavpack_t), alloc);
    ma_result res = fu_decoder_wavpack_init(onRead, onSeek, onTell, config, alloc, wavpack, cbUsd);
    if (!res) {
        *backend = wavpack;
        return MA_SUCCESS;
    }
    ma_free(wavpack, alloc);
    return res;
}

static ma_result ma_decoding_backend_init_file__wavpack(void* usd, const char* path, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, ma_data_source** backend)
{
    (void)usd;
    fu_custom_decoder_wavpack_t* wavpack = (fu_custom_decoder_wavpack_t*)ma_malloc(sizeof(fu_custom_decoder_wavpack_t), alloc);
    ma_result res = fu_decoder_wavpack_init_file(path, config, alloc, wavpack);
    if (!res) {
        *backend = wavpack;
        return MA_SUCCESS;
    }
    ma_free(wavpack, alloc);
    return res;
}

static void ma_decoding_backend_uninit__wavpack(void* usd, ma_data_source* backend, const ma_allocation_callbacks* alloc)
{
    (void)usd;
    fu_decoder_wavpack_uninit((fu_custom_decoder_wavpack_t*)backend, alloc);
    ma_free(backend, alloc);
}

static ma_decoding_backend_vtable def_ma_decoding_backend_vtable_wavpack = {
    .onInit = ma_decoding_backend_init__wavpack,
    .onInitFile = ma_decoding_backend_init_file__wavpack,
    .onUninit = ma_decoding_backend_uninit__wavpack
};
#pragma endregion
#pragma region extra_decoders_ape
#if defined(MAC_BUILD_WITH_PLAYER_PUSH)
static ma_result ma_decoding_backend_init__ape(void* usd, ma_read_proc onRead, ma_seek_proc onSeek, ma_tell_proc onTell, void* cbUsd, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, ma_data_source** backend)
{
    (void)usd;
    fu_custom_decoder_ape_push_t* ape = (fu_custom_decoder_ape_push_t*)ma_malloc(sizeof(fu_custom_decoder_ape_push_t), alloc);
    ma_result res = fu_decoder_ape_push_init(onRead, onSeek, onTell, config, alloc, ape, cbUsd);
    if (!res) {
        *backend = ape;
        return MA_SUCCESS;
    }
    ma_free(ape, alloc);
    return res;
}

static ma_result ma_decoding_backend_init_file__ape(void* usd, const char* path, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, ma_data_source** backend)
{
    (void)usd;
    fu_custom_decoder_ape_push_t* ape = (fu_custom_decoder_ape_push_t*)ma_malloc(sizeof(fu_custom_decoder_ape_push_t), alloc);
    ma_result res = fu_decoder_ape_push_init_file(path, config, alloc, ape);
    if (!res) {
        *backend = ape;
        return MA_SUCCESS;
    }
    ma_free(ape, alloc);
    return res;
}

static void ma_decoding_backend_uninit__ape(void* usd, ma_data_source* backend, const ma_allocation_callbacks* alloc)
{
    (void)usd;
    fu_decoder_ape_push_uninit((fu_custom_decoder_ape_push_t*)backend, alloc);
    ma_free(backend, alloc);
}
#elif defined(MAC_BUILD_WITH_PLAYER_PUSH_PULL)
static ma_result ma_decoding_backend_init__ape(void* usd, ma_read_proc onRead, ma_seek_proc onSeek, ma_tell_proc onTell, void* cbUsd, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, ma_data_source** backend)
{
    (void)usd;
    fu_custom_decoder_ape_pull_t* ape = (fu_custom_decoder_ape_pull_t*)ma_malloc(sizeof(fu_custom_decoder_ape_pull_t), alloc);
    ma_result res = fu_decoder_ape_pull_init(onRead, onSeek, onTell, config, alloc, ape, cbUsd);
    if (!res) {
        *backend = ape;
        return MA_SUCCESS;
    }
    ma_free(ape, alloc);
    return res;
}

static ma_result ma_decoding_backend_init_file__ape(void* usd, const char* path, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, ma_data_source** backend)
{
    (void)usd;
    fu_custom_decoder_ape_pull_t* ape = (fu_custom_decoder_ape_pull_t*)ma_malloc(sizeof(fu_custom_decoder_ape_pull_t), alloc);
    ma_result res = fu_decoder_ape_pull_init_file(path, config, alloc, ape);
    if (!res) {
        *backend = ape;
        return MA_SUCCESS;
    }
    ma_free(ape, alloc);
    return res;
}

static void ma_decoding_backend_uninit__ape(void* usd, ma_data_source* backend, const ma_allocation_callbacks* alloc)
{
    (void)usd;
    fu_decoder_ape_pull_uninit((fu_custom_decoder_ape_pull_t*)backend, alloc);
    ma_free(backend, alloc);
}
#elif defined(MAC_BUILD_WITH_PLAYER_PROCESS)
static ma_result ma_decoding_backend_init__ape(void* usd, ma_read_proc onRead, ma_seek_proc onSeek, ma_tell_proc onTell, void* cbUsd, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, ma_data_source** backend)
{
    (void)usd;
    fu_custom_decoder_ape_t* ape = (fu_custom_decoder_ape_t*)ma_malloc(sizeof(fu_custom_decoder_ape_t), alloc);
    ma_result res = fu_decoder_ape_init(onRead, onSeek, onTell, config, alloc, ape, cbUsd);
    if (!res) {
        *backend = ape;
        return MA_SUCCESS;
    }
    ma_free(ape, alloc);
    return res;
}

static ma_result ma_decoding_backend_init_file__ape(void* usd, const char* path, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, ma_data_source** backend)
{
    (void)usd;
    fu_custom_decoder_ape_t* ape = (fu_custom_decoder_ape_t*)ma_malloc(sizeof(fu_custom_decoder_ape_t), alloc);
    ma_result res = fu_decoder_ape_init_file(path, config, alloc, ape);
    if (!res) {
        *backend = ape;
        return MA_SUCCESS;
    }
    ma_free(ape, alloc);
    return res;
}

static void ma_decoding_backend_uninit__ape(void* usd, ma_data_source* backend, const ma_allocation_callbacks* alloc)
{
    (void)usd;
    fu_decoder_ape_uninit((fu_custom_decoder_ape_t*)backend, alloc);
    ma_free(backend, alloc);
}
#else
static ma_result ma_decoding_backend_init__ape(void* usd, ma_read_proc onRead, ma_seek_proc onSeek, ma_tell_proc onTell, void* cbUsd, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, ma_data_source** backend)
{
    (void)usd; (void)onRead; (void)onSeek; (void)onTell; (void)cbUsd; (void)config; (void)alloc; (void)backend;
    return MA_NO_BACKEND;
}

static ma_result ma_decoding_backend_init_file__ape(void* usd, const char* path, const ma_decoding_backend_config* config, const ma_allocation_callbacks* alloc, ma_data_source** backend)
{
    (void)usd; (void)path; (void)config; (void)alloc; (void)backend;
    return MA_NO_BACKEND;
}

static void ma_decoding_backend_uninit__ape(void* usd, ma_data_source* backend, const ma_allocation_callbacks* alloc)
{
    (void)usd; (void)backend; (void)alloc;
}
#endif

static ma_decoding_backend_vtable def_ma_decoding_backend_vtable_ape = {
    .onInit = ma_decoding_backend_init__ape,
    .onInitFile = ma_decoding_backend_init_file__ape,
    .onUninit = ma_decoding_backend_uninit__ape
};
#pragma endregion
#pragma endregion
#pragma region misc

typedef struct _general_payload {
    struct _general_payload* next;
    uint32_t size;
    uint8_t data[];
} general_payload_t;

static void misc_time_format(uint32_t sec, char* out, uint32_t length) {
    uint32_t hour = sec / 3600;
    uint32_t min = (sec / 60) % 60;
    uint32_t s = sec % 60;
    if (hour)
        snprintf(out, length, "%02u:%02u:%02u", hour, min, s);
    else
        snprintf(out, length, "%02u:%02u", min, s);
}

static void misc_general_payload_free(general_payload_t* payload) {
    while (payload) {
        general_payload_t* next = payload->next;
        free(payload);
        payload = next;
    }
}

static general_payload_t* misc_general_payload_new(general_payload_t* next, uint32_t size) {
    general_payload_t* payload = (general_payload_t*)calloc(1, sizeof(general_payload_t) + size);
    payload->next = next;
    payload->size = size;
    return payload;
}

static const char* misc_get_path_ext(const char* path) {
    const char* name = path;
    const char* sep = strrchr(path, '\\');
    const char* sep2 = strrchr(path, '/');
    if (!sep || (sep2 && sep2 > sep)) sep = sep2;
    if (sep) name = sep + 1;
    const char* dot = strrchr(name, '.');
    return dot;
}

static void misc_get_abstime_from_ms(struct timespec* ts, uint32_t ms) {
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += ms / 1000;
    ts->tv_nsec += (ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

#pragma endregion
#pragma region player
#pragma region player_source
typedef struct _player_source {
    ma_decoder decoder;
    const char* name;
    char* path;
    uint64_t total;
    uint32_t rate, idx;
} player_source_t;

static void player_source_free(player_source_t* src) {
    if (!src) return;
    ma_decoder_uninit((ma_decoder*)src);
    free(src->path);
    free(src);
}

static void player_source_free_wrap(void* data, void* usd) {
    (void)usd;
    player_source_free((player_source_t*)data);
}


static player_source_t* player_source_new(const char* path) {
    static ma_decoding_backend_vtable* customBackendVTable[] = {
        &def_ma_decoding_backend_vtable_opus,
        &def_ma_decoding_backend_vtable_vorbis,
        &def_ma_decoding_backend_vtable_wavpack,
        &def_ma_decoding_backend_vtable_ape
    };
    player_source_t* src = (player_source_t*)calloc(1, sizeof(player_source_t));
    ma_decoder_config cfg = ma_decoder_config_init(ma_format_f32, DEF_CHANNELS, DEF_SAMPLE_RATE);

    const char* dot = misc_get_path_ext(path);
    if (dot) {
        char ext[16];
        size_t i;
        for (i = 0; dot[i] && i < sizeof(ext) - 1; i++)
            ext[i] = (char)tolower((unsigned char)dot[i]);
        ext[i] = '\0';
        if (!strcmp(".opus", ext))
            cfg.ppCustomBackendVTables = customBackendVTable;
        else if (!strcmp(".ogg", ext))
            cfg.ppCustomBackendVTables = customBackendVTable + 1;
        else if (!strcmp(".wv", ext))
            cfg.ppCustomBackendVTables = customBackendVTable + 2;
        else if (!strcmp(".ape", ext))
            cfg.ppCustomBackendVTables = customBackendVTable + 3;
        cfg.customBackendCount = 1;
    }

    if (ma_decoder_init_file(path, &cfg, (ma_decoder*)src)) {
        fprintf(stderr, "Failed to open %s\n", path);
        free(src);
        return NULL;
    }

    uint32_t len = (uint32_t)strlen(path);
    src->path = (char*)malloc(len + 1);
    memcpy(src->path, path, len);
    src->path[len] = '\0';

    const char* name = strrchr(src->path, '\\');
    if (!name) name = strrchr(src->path, '/');
    src->name = name ? name + 1 : src->path;

    src->rate = DEF_SAMPLE_RATE;
    src->idx = 0;
    if (ma_decoder_get_length_in_pcm_frames((ma_decoder*)src, &src->total))
        src->total = 0;
    return src;
}
#pragma endregion
typedef enum _ring_node_state {
    E_RING_NODE_STATE_NONE,
    E_RING_NODE_STATE_READY,
    E_RING_NODE_STATE_EOF,
} ring_node_state_e;

typedef struct _ring_node {
    struct _ring_node* next;
    uint64_t gen;
    _Atomic(ring_node_state_e) state;
    uint32_t frames, cursor;
    float data[DEF_RING_NODE_SIZE];
} ring_node_t;

typedef enum _player_state {
    E_PLAYER_STATE_NONE,
    E_PLAYER_STATE_PAUSED,
    E_PLAYER_STATE_PLAYING,
    E_PLAYER_STATE_ACTION_SEEK,
    E_PLAYER_STATE_ACTION_JUMP,
    E_PLAYER_STATE_ACTION_ACK,
    E_PLAYER_STATE_ACTION_RDY,
    E_PLAYER_STATE_ACTION_RST,
    E_PLAYER_STATE_CNT
} player_state_e;

typedef enum _player_audio_state {
    E_PLAYER_AUDIO_STATE_IDLE,
    E_PLAYER_AUDIO_STATE_ACK,
    E_PLAYER_AUDIO_STATE_WORKING,
    E_PLAYER_AUDIO_STATE_CNT
} player_audio_state_e;

typedef enum _player_actions {
    E_PLAYER_ACTION_EXIT,
    E_PLAYER_ACTION_BACKWARD,
    E_PLAYER_ACTION_FORWARD,
    E_PLAYER_ACTION_PREV,
    E_PLAYER_ACTION_NEXT,
    E_PLAYER_ACTION_TOGGLE,
    E_PLAYER_ACTION_CNT
} player_actions_e;

typedef struct _player {
    c_ptr_array_t* playlist;
    general_payload_t* payload;

    ring_node_t head[DEF_RING_NODE_COUNT];
    ring_node_t *prod, *cons;

    uv_loop_t* loop;
    uv_tty_t tty;
    uv_timer_t timer;
    ma_device device;

    pthread_mutex_t mtx;
    pthread_cond_t cond;

    atomic_uint_fast32_t idx, track;
    _Atomic(player_state_e) pst;
    _Atomic(player_audio_state_e) cst;

    atomic_uint_fast64_t fprod, fcons, seek, generation;
} player_t;

#pragma region playlist
static bool playlist_check_audio_ext(const char* p) {
    static const char* exts[] = { ".flac", ".mp3", ".ogg", ".opus", ".wav", ".wv", ".ape", NULL };
    const char* dot = misc_get_path_ext(p);
    if (!dot) return false;
    char e[16];
    size_t i;
    for (i = 0; dot[i] && i < sizeof(e) - 1; i++)
        e[i] = (char)tolower((unsigned char)dot[i]);
    e[i] = '\0';
    for (uint32_t j = 0; exts[j]; j++)
        if (0 == strcmp(e, exts[j])) return true;
    return false;
}

typedef struct {
    char* path;
    char* name;
} dir_entry_t;

static int dir_entry_cmp(const void* a, const void* b) {
    const dir_entry_t* ea = (const dir_entry_t*)a;
    const dir_entry_t* eb = (const dir_entry_t*)b;
    int c = strcmp(ea->name, eb->name);
    if (c) return c;
    return strcmp(ea->path, eb->path);
}

static void playlist_push_file(const char* path, c_ptr_array_t* pl) {
    player_source_t* src = player_source_new(path);
    if (!src) return;
    src->idx = pl->len;
    c_ptr_array_push(pl, src);
}

static void playlist_reindex(c_ptr_array_t* pl) {
    for (uint32_t i = 0; i < pl->len; i++)
        ((player_source_t*)pl->pdata[i])->idx = i;
}

static bool playlist_init_from_folder(const char* dir, c_ptr_array_t* pl) {
#ifdef _WIN32
    wchar_t* wdir = p_utf8_to_utf16(dir, NULL);
    // wchar_t* wdir = utf8_to_wide(dir);
    // if (!wdir) return false;

    wchar_t pattern[1024];
    _snwprintf(pattern, sizeof(pattern) / sizeof(wchar_t), L"%s\\*", wdir);
    p_free(wdir);

    WIN32_FIND_DATAW ffd;
    HANDLE hFind = FindFirstFileW(pattern, &ffd);
    if (hFind == INVALID_HANDLE_VALUE) return false;

    dir_entry_t* entries = NULL;
    uint32_t entry_count = 0;
    uint32_t entry_cap = 0;

    do {
        if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;

        char* name_utf8 = p_utf16_to_utf8(ffd.cFileName, NULL);
        if (!name_utf8) continue;

        bool valid = playlist_check_audio_ext(name_utf8);
        if (!valid) { free(name_utf8); continue; }

        char full[1024];
        snprintf(full, sizeof(full), "%s\\%s", dir, name_utf8);

        if (entry_count >= entry_cap) {
            entry_cap = entry_cap ? entry_cap * 2 : 16;
            dir_entry_t* tmp = (dir_entry_t*)realloc(entries, entry_cap * sizeof(dir_entry_t));
            if (!tmp) {
                for (uint32_t k = 0; k < entry_count; k++) {
                    free(entries[k].path);
                    free(entries[k].name);
                }
                free(entries);
                free(name_utf8);
                FindClose(hFind);
                return false;
            }
            entries = tmp;
        }
        entries[entry_count].path = strdup(full);
        entries[entry_count].name = name_utf8;
        entry_count++;
    } while (FindNextFileW(hFind, &ffd) != 0);

    FindClose(hFind);

    if (!entry_count) {
        free(entries);
        return pl->len > 0;
    }

    qsort(entries, entry_count, sizeof(dir_entry_t), dir_entry_cmp);

    for (uint32_t i = 0; i < entry_count; i++) {
        playlist_push_file(entries[i].path, pl);
        free(entries[i].path);
        free(entries[i].name);
    }
    free(entries);

    playlist_reindex(pl);
    return pl->len > 0;
#else
    (void)dir; (void)pl;
    return false;
#endif
}

static bool playlist_init_from_args(int argc, char** argv, c_ptr_array_t* pl) {
    if (2 > argc) return false;

    for (int i = 1; i < argc; i++) {
        const char* p = argv[i];
#ifdef _WIN32
        wchar_t* wp = p_utf8_to_utf16(p, NULL);
        if (!wp) continue;
        DWORD attr = GetFileAttributesW(wp);
        free(wp);
        if (attr == INVALID_FILE_ATTRIBUTES) continue;
        if (attr & FILE_ATTRIBUTE_DIRECTORY) {
            playlist_init_from_folder(p, pl);
            continue;
        }
#else
        (void)p;
#endif
        if (playlist_check_audio_ext(p))
            playlist_push_file(p, pl);
    }

    playlist_reindex(pl);
    return pl->len > 0;
}

static bool playlist_init_from_dialog(c_ptr_array_t* pl) {
    const char* filter[] = { "*.flac", "*.mp3", "*.ogg", "*.opus", "*.wav", "*.wv", "*.ape" };
    const char* path = tinyfd_openFileDialog("Open audio", NULL, ARRAY_LEN(filter), filter, "Audio files", 1);
    if (!path) return false;

    const char* s = path;
    while (*s) {
        const char* end = strchr(s, '|');
        if (!end) end = s + strlen(s);
        size_t len = (size_t)(end - s);
        if (len > 0) {
            char* entry = (char*)malloc(len + 1);
            if (entry) {
                memcpy(entry, s, len);
                entry[len] = '\0';
                playlist_push_file(entry, pl);
                free(entry);
            }
        }
        s = *end ? end + 1 : end;
    }

    playlist_reindex(pl);
    return pl->len > 0;
}
#pragma endregion
#pragma region player_init
static void player_audio_cb(ma_device* dev, void* out, const void* in, ma_uint32 frames);
static void player_tty_read_cb(uv_stream_t* stream, ssize_t nread, const uv_buf_t* buf);
static void player_timer_cb(uv_timer_t* tm);

static void player_free(player_t* pr) {
    if (!pr) return;

    uv_tty_reset_mode();
    if (pr->timer.data) uv_close((uv_handle_t*)&pr->timer, NULL);
    if (pr->tty.data) uv_close((uv_handle_t*)&pr->tty, NULL);
    while(uv_run(pr->loop, UV_RUN_NOWAIT));
    uv_loop_close(pr->loop);
    if (pr->device.pContext)
        ma_device_uninit(&pr->device);
    misc_general_payload_free(pr->payload);
    c_ptr_array_unref(pr->playlist);
    pthread_mutex_destroy(&pr->mtx);
    pthread_cond_destroy(&pr->cond);
    free(pr);
}

static void player_reset_ring_node(ring_node_t* node, uint64_t gen) {
    node->gen = gen;
    node->frames = 0;
    node->cursor = 0;
    atomic_store_explicit(&node->state, (int)E_RING_NODE_STATE_NONE, memory_order_release);
}

static void player_reset_ring_buffer_with_gen(player_t* pr, uint64_t gen) {
    for (uint32_t i = 0; i < DEF_RING_NODE_COUNT; i++) {
        pr->head[i].next = pr->head + (i + 1) % DEF_RING_NODE_COUNT;
        player_reset_ring_node(pr->head + i, gen);
    }
}

static void player_reset_ring_buffer(player_t* pr) {
    player_reset_ring_buffer_with_gen(pr, 0);
    pr->prod = pr->head;
    pr->cons = pr->head;
}

static void player_init_runtime_state(player_t* pr) {
    atomic_store_explicit(&pr->idx, 0, memory_order_relaxed);
    atomic_store_explicit(&pr->track, 0, memory_order_relaxed);
    atomic_store_explicit(&pr->pst, (int)E_PLAYER_STATE_NONE, memory_order_relaxed);
    atomic_store_explicit(&pr->cst, (int)E_PLAYER_AUDIO_STATE_IDLE, memory_order_relaxed);
    atomic_store_explicit(&pr->fprod, 0, memory_order_relaxed);
    atomic_store_explicit(&pr->fcons, 0, memory_order_relaxed);
    atomic_store_explicit(&pr->seek, 0, memory_order_relaxed);
    atomic_store_explicit(&pr->generation, 0, memory_order_relaxed);
}

static bool player_state_is_transport_request(player_state_e st) {
    if (E_PLAYER_STATE_ACTION_SEEK == st) return true;
    if (E_PLAYER_STATE_ACTION_JUMP == st) return true;
    return false;
}

static bool player_state_is_transport_reset(player_state_e st) {
    if (E_PLAYER_STATE_ACTION_ACK == st) return true;
    if (E_PLAYER_STATE_ACTION_RST == st) return true;
    return false;
}

static bool player_state_is_internal_action(player_state_e st) {
    if (E_PLAYER_STATE_ACTION_SEEK == st) return true;
    if (E_PLAYER_STATE_ACTION_JUMP == st) return true;
    if (E_PLAYER_STATE_ACTION_ACK == st) return true;
    if (E_PLAYER_STATE_ACTION_RDY == st) return true;
    if (E_PLAYER_STATE_ACTION_RST == st) return true;
    return false;
}

static void player_try_resume_audio(player_t* pr) {
    player_audio_state_e cst = atomic_load_explicit(&pr->cst, memory_order_acquire);
    if (E_PLAYER_AUDIO_STATE_ACK < cst)
        return;
    player_state_e exp = E_PLAYER_STATE_PLAYING;
    atomic_compare_exchange_strong_explicit(&pr->pst, &exp, E_PLAYER_STATE_ACTION_RDY, memory_order_acq_rel, memory_order_acquire);
}

static bool player_init_audio_device(player_t* pr) {
    ma_device_config dcfg = ma_device_config_init(ma_device_type_playback);
    dcfg.playback.format = ma_format_f32;
    dcfg.playback.channels = DEF_CHANNELS;
    dcfg.sampleRate = DEF_SAMPLE_RATE;
    dcfg.dataCallback = player_audio_cb;
    dcfg.pUserData = pr;
    if (ma_device_init(NULL, &dcfg, &pr->device)) {
        fprintf(stderr, "ma_device_init failed\n");
        return false;
    }
    return true;
}

static bool player_init_main_loop(player_t* pr) {
    pr->loop = uv_default_loop();
    if (!pr->loop) {
        fprintf(stderr, "uv_default_loop failed\n");
        return false;
    }

    if (uv_tty_init(pr->loop, &pr->tty, 0, 1)) {
        fprintf(stderr, "uv_tty_init failed; need an interactive TTY\n");
        return false;
    }
    uv_tty_set_mode(&pr->tty, UV_TTY_MODE_RAW);
    if (uv_timer_init(pr->loop, &pr->timer)) {
        fprintf(stderr, "uv_timer_init failed\n");
        uv_close((uv_handle_t*)&pr->tty, NULL);
        return false;
    }
    pr->tty.data = pr;
    pr->timer.data = pr;
    return true;
}

static player_t* player_new(int argc, char** argv) {
    c_ptr_array_t* playlist = c_ptr_array_new_full(16, player_source_free_wrap, NULL);

    if (!playlist_init_from_args(argc, argv, playlist)) {
        if (!playlist_init_from_dialog(playlist)) {
            puts("No file to open\nUsage: player2.exe [file/folder ...]\n");
            c_ptr_array_unref(playlist);
            return NULL;
        }
    }

    player_t* pr = (player_t*)calloc(1, sizeof(player_t));
    if (!pr) {
        c_ptr_array_unref(playlist);
        return NULL;
    }

    pthread_mutex_init(&pr->mtx, NULL);
    pthread_cond_init(&pr->cond, NULL);

    if (player_init_audio_device(pr)) {
        if (player_init_main_loop(pr)) {
            pr->payload = misc_general_payload_new(NULL, 32);
            pr->playlist = playlist;
            player_init_runtime_state(pr);
            player_reset_ring_buffer(pr);
            return pr;
        }
        ma_device_uninit(&pr->device);
    }
    pthread_mutex_destroy(&pr->mtx);
    pthread_cond_destroy(&pr->cond);
    c_ptr_array_unref(playlist);
    free(pr);
    return NULL;
}

static void player_request_transport(player_t* pr, uint32_t track, uint64_t seek, player_state_e st) {
    atomic_store_explicit(&pr->track, track, memory_order_relaxed);
    atomic_store_explicit(&pr->seek, seek, memory_order_relaxed);
    atomic_fetch_add_explicit(&pr->generation, 1, memory_order_acq_rel);
    atomic_store_explicit(&pr->pst, (int)st, memory_order_release);
    pthread_cond_signal(&pr->cond);
}

static void player_handle_action(player_t* pr, player_actions_e act) {
    if (!pr) return;
    if (!act) {
        uv_read_stop((uv_stream_t*)&pr->tty);
        uv_timer_stop(&pr->timer);
        return;
    }
    int st = atomic_load_explicit(&pr->pst, memory_order_acquire);
    if (!pr->playlist->len) return;
    if (E_PLAYER_STATE_PLAYING != st && E_PLAYER_STATE_PAUSED != st) return;
    if (E_PLAYER_ACTION_FORWARD >= act) {
        uint32_t idx = atomic_load_explicit(&pr->idx, memory_order_relaxed);
        uint64_t curr = atomic_load_explicit(&pr->fcons, memory_order_acquire);
        st = (int)E_PLAYER_STATE_ACTION_SEEK;
        if (E_PLAYER_ACTION_FORWARD > act && DEF_SEEK_FRAMES < curr)
            curr -= DEF_SEEK_FRAMES;
        else if (E_PLAYER_ACTION_BACKWARD != act) {
            player_source_t* src = (player_source_t*)pr->playlist->pdata[idx];
            curr += DEF_SEEK_FRAMES;
            if (curr >= src->total) {
                idx++;
                if (idx >= pr->playlist->len) return;
                curr = 0;
                st = (int)E_PLAYER_STATE_ACTION_JUMP;
            }
        }
        else
            return;
        player_request_transport(pr, idx, curr, (player_state_e)st);
        return;
    }
    if (E_PLAYER_ACTION_NEXT >= act) {
        uint32_t idx = atomic_load_explicit(&pr->idx, memory_order_relaxed);
        if (E_PLAYER_ACTION_NEXT > act && idx)
            player_request_transport(pr, idx - 1, 0, E_PLAYER_STATE_ACTION_JUMP);
        else if (E_PLAYER_ACTION_PREV != act && idx + 1 < pr->playlist->len)
            player_request_transport(pr, idx + 1, 0, E_PLAYER_STATE_ACTION_JUMP);
        return;
    }

    if (E_PLAYER_STATE_PLAYING == st)
        atomic_store_explicit(&pr->pst, (int)E_PLAYER_STATE_PAUSED, memory_order_release);
    else if (E_PLAYER_STATE_PAUSED == st) {
        atomic_store_explicit(&pr->pst, (int)E_PLAYER_STATE_PLAYING, memory_order_release);
        pthread_cond_signal(&pr->cond);
    }
}
#pragma endregion
#pragma region player_callbacks

static void* player_producer_th(void* arg) {
    player_t* pr = (player_t*)arg;
    pthread_mutex_lock(&pr->mtx);
    player_source_t* curr = (player_source_t*)pr->playlist->pdata[atomic_load_explicit(&pr->idx, memory_order_relaxed)];
    player_state_e st = (player_state_e)atomic_load_explicit(&pr->pst, memory_order_relaxed);
    uint64_t gen = atomic_load_explicit(&pr->generation, memory_order_acquire);
    while (E_PLAYER_STATE_NONE != st) {
        if (E_PLAYER_STATE_PAUSED == st)
            goto wait;

        if (player_state_is_transport_request(st)) {
            if (E_PLAYER_AUDIO_STATE_ACK != atomic_load_explicit(&pr->cst, memory_order_acquire)) {
                struct timespec ts;
                misc_get_abstime_from_ms(&ts, 100);
                pthread_cond_timedwait(&pr->cond, &pr->mtx, &ts);
                st = (player_state_e)atomic_load_explicit(&pr->pst, memory_order_acquire);
                continue;
            }
            atomic_store_explicit(&pr->pst, (int)E_PLAYER_STATE_ACTION_ACK, memory_order_release);
            if (E_PLAYER_STATE_ACTION_SEEK == st) {
                uint32_t frame = (uint32_t)atomic_load_explicit(&pr->seek, memory_order_relaxed);
                atomic_store_explicit(&pr->fprod, frame, memory_order_relaxed);
                ma_decoder_seek_to_pcm_frame((ma_decoder*)curr, frame);
                goto reset;
            }
            if (E_PLAYER_STATE_ACTION_JUMP == st) {
                uint32_t idx = atomic_load_explicit(&pr->track, memory_order_relaxed);
                if (idx < pr->playlist->len) {
                    curr = (player_source_t*)pr->playlist->pdata[idx];
                    atomic_store_explicit(&pr->idx, curr->idx, memory_order_relaxed);
                    atomic_store_explicit(&pr->fprod, 0, memory_order_relaxed);
                    ma_decoder_seek_to_pcm_frame((ma_decoder*)curr, 0);
                    goto reset;
                }
                fprintf(stderr, "ERROR: player_producer_th: track out of range\n");
                pthread_mutex_unlock(&pr->mtx);
                return NULL;
            }
            fprintf(stderr, "ERROR: player_producer_th: unknown transport state\n");
            pthread_mutex_unlock(&pr->mtx);
            return NULL;
        }

        if (player_state_is_transport_reset(st)) {
            atomic_store_explicit(&pr->fprod, 0, memory_order_relaxed);
reset:
            pr->prod = pr->head;
            gen = atomic_load_explicit(&pr->generation, memory_order_acquire);
            player_reset_ring_buffer_with_gen(pr, gen);
            atomic_store_explicit(&pr->pst, (int)E_PLAYER_STATE_PLAYING, memory_order_release);
            goto start;
        }

        if (E_PLAYER_STATE_PLAYING != st && E_PLAYER_STATE_ACTION_RDY != st) {
            struct timespec ts;
            misc_get_abstime_from_ms(&ts, 100);
            pthread_cond_timedwait(&pr->cond, &pr->mtx, &ts);
            st = (player_state_e)atomic_load_explicit(&pr->pst, memory_order_acquire);
            continue;
        }

        if (atomic_load_explicit(&pr->prod->state, memory_order_acquire)) {
            player_try_resume_audio(pr);
            goto wait;
        }
        goto start;

wait:
        {
            struct timespec ts_;
            misc_get_abstime_from_ms(&ts_, DEF_PROD_SLEEP_MS);
            pthread_cond_timedwait(&pr->cond, &pr->mtx, &ts_);
            st = (player_state_e)atomic_load_explicit(&pr->pst, memory_order_acquire);
            continue;
        }

start:
        {
            uint64_t framesRead = 0;
            int ns = (int)E_RING_NODE_STATE_EOF;
            pr->prod->gen = gen;
            pr->prod->cursor = 0;
            ma_result res = ma_decoder_read_pcm_frames((ma_decoder*)curr, pr->prod->data, DEF_RING_NODE_FRAMES, &framesRead);
            pr->prod->frames = (uint32_t)framesRead;
            if (framesRead) {
                if (!res) ns = (int)E_RING_NODE_STATE_READY;
                atomic_fetch_add_explicit(&pr->fprod, framesRead, memory_order_relaxed);
                atomic_store_explicit(&pr->prod->state, ns, memory_order_release);
                player_try_resume_audio(pr);
                pr->prod = pr->prod->next;
            }
            else {
                pr->prod->cursor = 0;
                pr->prod->frames = 0;
                atomic_store_explicit(&pr->prod->state, (int)E_RING_NODE_STATE_EOF, memory_order_release);
            }
        }
        st = (player_state_e)atomic_load_explicit(&pr->pst, memory_order_acquire);
    }
    pthread_mutex_unlock(&pr->mtx);
    return NULL;
}

static void player_audio_cb(ma_device* dev, void* out, const void* in, ma_uint32 frames) {
    (void)in;
    player_t* pr = (player_t*)dev->pUserData;
    memset(out, 0, (size_t)frames * DEF_CHANNELS * sizeof(float));

    player_state_e st = atomic_load_explicit(&pr->pst, memory_order_acquire);
    if (E_PLAYER_STATE_ACTION_RDY == st) {
        player_state_e exp = E_PLAYER_STATE_ACTION_RDY;
        if (atomic_compare_exchange_strong_explicit(&pr->pst, &exp, E_PLAYER_STATE_PLAYING, memory_order_acq_rel, memory_order_acquire))
            st = E_PLAYER_STATE_PLAYING;
        else
            st = exp;
    }

    if (player_state_is_transport_request((player_state_e)st)) {
        if (E_PLAYER_AUDIO_STATE_ACK != atomic_load_explicit(&pr->cst, memory_order_relaxed)) {
            pr->cons = pr->head;
            atomic_store_explicit(&pr->fcons, atomic_load_explicit(&pr->seek, memory_order_acquire), memory_order_relaxed);
            atomic_store_explicit(&pr->cst, (int)E_PLAYER_AUDIO_STATE_ACK, memory_order_relaxed);
            pthread_cond_signal(&pr->cond);
        }
        return;
    }

    if (E_PLAYER_STATE_ACTION_ACK == st)
        return;

    if (E_PLAYER_STATE_ACTION_RST == st) {
        pr->cons = pr->head;
        atomic_store_explicit(&pr->fcons, 0, memory_order_relaxed);
        atomic_store_explicit(&pr->cst, (int)E_PLAYER_AUDIO_STATE_IDLE, memory_order_relaxed);
        pthread_cond_signal(&pr->cond);
        return;
    }

    if (E_PLAYER_STATE_PAUSED == st || E_PLAYER_STATE_NONE == st)
        return;
    if (E_PLAYER_STATE_PLAYING != st)
        return;

    float* dst = (float*)out;
    ma_uint32 written = 0;
    int cst_val = (int)E_PLAYER_AUDIO_STATE_WORKING;
    uint64_t gen = atomic_load_explicit(&pr->generation, memory_order_acquire);

    while (written < frames) {
        ring_node_t* node = pr->cons;
        int ns = atomic_load_explicit(&node->state, memory_order_acquire);
        if (!(ns && node->frames) || node->gen != gen) {
            cst_val = (int)E_PLAYER_AUDIO_STATE_IDLE;
            break;
        }
        uint32_t available = node->frames - node->cursor;
        if (available && node->frames >= available) {
            uint32_t take = frames - written;
            if (take > available) take = available;
            memcpy(dst + (size_t)written * DEF_CHANNELS, node->data + (size_t)node->cursor * DEF_CHANNELS, (size_t)take * DEF_CHANNELS * sizeof(float));
            node->cursor += take;
            written += take;
        }
        if (node->cursor >= node->frames) {
            bool eof = E_RING_NODE_STATE_EOF == (ring_node_state_e)ns;
            player_reset_ring_node(node, gen);
            pr->cons = node->next;
            if (eof) {
                cst_val = (int)E_PLAYER_AUDIO_STATE_IDLE;
                break;
            }
        }
    }
    atomic_store_explicit(&pr->cst, cst_val, memory_order_relaxed);
    atomic_fetch_add_explicit(&pr->fcons, written, memory_order_relaxed);

    if (E_PLAYER_AUDIO_STATE_IDLE == cst_val || written > 0)
        pthread_cond_signal(&pr->cond);
}

static void player_general_payload_alloc_cb(uv_handle_t* handle, size_t suggested_size, uv_buf_t* buf) {
    player_t* pr = (player_t*)handle->data;
    if (suggested_size > pr->payload->size)
        pr->payload = misc_general_payload_new(pr->payload, suggested_size);
    buf->base = (char*)pr->payload->data;
    buf->len = pr->payload->size;
}

static void player_tty_read_cb(uv_stream_t* stream, ssize_t nread, const uv_buf_t* buf) {
    player_t* pr = (player_t*)stream->data;
    if (nread > 0) {
        if (nread == 1) {
            char ch = buf->base[0];
            if (27 == ch || 'q' == ch || 'Q' == ch) {
                player_handle_action(pr, E_PLAYER_ACTION_EXIT);
                return;
            }
            if (' ' == ch) {
                player_handle_action(pr, E_PLAYER_ACTION_TOGGLE);
                return;
            }
            return;
        }
        if (nread >= 3 && 27 == buf->base[0] && buf->base[1] == '[') {
            if ('A' == buf->base[2]) { player_handle_action(pr, E_PLAYER_ACTION_PREV); return; }
            if ('B' == buf->base[2]) { player_handle_action(pr, E_PLAYER_ACTION_NEXT); return; }
            if ('C' == buf->base[2]) { player_handle_action(pr, E_PLAYER_ACTION_FORWARD); return; }
            if ('D' == buf->base[2]) { player_handle_action(pr, E_PLAYER_ACTION_BACKWARD); return; }
        }
    }
}

static void player_ui_update_list(player_t* pr, uint32_t idx) {
    printf("\x1b[2J\x1b[H");
    puts("Opened files:");
    for (uint32_t i = 0; i < pr->playlist->len; i++) {
        player_source_t* src = (player_source_t*)pr->playlist->pdata[i];
        const char* mark = (src->idx != idx) ? "  " : "> ";
        printf("%s%2u. %s\n", mark, src->idx + 1, src->name);
    }
    puts("Controls: Up/Down switch track, Left/Right seek 5s, Space pause/play, Esc exit");
}

static void player_ui_update_time(player_t* pr, uint32_t idx) {
    player_source_t* src = (player_source_t*)pr->playlist->pdata[idx];
    uint32_t rate = DEF_SAMPLE_RATE;
    if (src->rate) rate = src->rate;
    char curr[16], total[16];
    uint64_t pos = atomic_load_explicit(&pr->fcons, memory_order_acquire);
    uint32_t sec = (uint32_t)(pos / rate);
    misc_time_format(sec, curr, sizeof(curr));

    if (src->total) {
        sec = (uint32_t)(src->total / rate);
        misc_time_format(sec, total, sizeof(total));
    } else
        snprintf(total, sizeof(total), "--:--");
    printf("\r\x1b[2K%s / %s", curr, total);
}

static void player_ui_update_full(player_t* pr, uint32_t idx) {
    player_ui_update_list(pr, idx);
    player_ui_update_time(pr, idx);
    fflush(stdout);
}

static void player_timer_cb(uv_timer_t* tm) {
    static uint64_t prev = 0, gen = 0;
    player_t* pr = (player_t*)tm->data;
    uint32_t idx = atomic_load_explicit(&pr->idx, memory_order_relaxed);
    int st = atomic_load_explicit(&pr->pst, memory_order_acquire);
    if (idx >= pr->playlist->len) return;
    if (E_PLAYER_STATE_PLAYING != st && E_PLAYER_STATE_ACTION_RDY != st) return;

    player_source_t* src = (player_source_t*)pr->playlist->pdata[idx];
    uint64_t played = atomic_load_explicit(&pr->fcons, memory_order_acquire);
    int cst_val = atomic_load_explicit(&pr->cst, memory_order_acquire);
    if (src->total && played >= src->total && E_PLAYER_AUDIO_STATE_IDLE == cst_val) {
        idx++;
        if (idx < pr->playlist->len) {
            player_request_transport(pr, idx, 0, E_PLAYER_STATE_ACTION_JUMP);
            player_ui_update_full(pr, idx);
            return;
        }
        atomic_store_explicit(&pr->pst, (int)E_PLAYER_STATE_PAUSED, memory_order_release);
        return;
    }

    uint64_t currGen = atomic_load_explicit(&pr->generation, memory_order_relaxed);
    if (gen != currGen) {
        gen = currGen;
        player_ui_update_full(pr, idx);
        return;
    }

    uint64_t now = uv_now(pr->loop);
    if (now - prev < 1000) return;
    prev = now;
    if (player_state_is_internal_action((player_state_e)st))
        player_ui_update_time(pr, atomic_load_explicit(&pr->track, memory_order_relaxed));
    else
        player_ui_update_time(pr, idx);
}
#pragma endregion

static void player_run(player_t* pr) {
    uv_update_time(pr->loop);
    player_ui_update_full(pr, 0);

    if (uv_read_start((uv_stream_t*)&pr->tty, player_general_payload_alloc_cb, player_tty_read_cb)) {
        fprintf(stderr, "\nuv_read_start failed; need an interactive TTY\n");
        return;
    }

    if (!uv_timer_start(&pr->timer, player_timer_cb, 0, DEF_UI_TIMER_MS)) {
        if (!ma_device_start(&pr->device)) {
            atomic_store_explicit(&pr->pst, (int)E_PLAYER_STATE_PLAYING, memory_order_relaxed);
            pthread_t th;
            pthread_create(&th, NULL, player_producer_th, pr);

            uv_run(pr->loop, UV_RUN_DEFAULT);

            atomic_store_explicit(&pr->pst, (int)E_PLAYER_STATE_NONE, memory_order_release);
            pthread_cond_signal(&pr->cond);
            pthread_join(th, NULL);
            ma_device_stop(&pr->device);
        }
        uv_timer_stop(&pr->timer);
    }
    uv_read_stop((uv_stream_t*)&pr->tty);
}
#pragma endregion
#ifdef _WIN32
static void setup_console(void) {
    setlocale(LC_ALL, ".utf-8");
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD m = 0;
    if (GetConsoleMode(h, &m))
        SetConsoleMode(h, m | ENABLE_VIRTUAL_TERMINAL_PROCESSING);

    HANDLE hi = GetStdHandle(STD_INPUT_HANDLE);
    if (GetConsoleMode(hi, &m)) {
        DWORD inMode = m & ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT);
#ifdef ENABLE_VIRTUAL_TERMINAL_INPUT
        inMode |= ENABLE_VIRTUAL_TERMINAL_INPUT;
#endif
        SetConsoleMode(hi, inMode);
    }
}

int main(int argc, char** argv) {
    setup_console();
#else
int main(int argc, char** argv) {
#endif
    player_t* pr = player_new(argc, argv);
    if (!pr) return 1;
    player_run(pr);
    player_free(pr);
    puts("\nbye\n");
    return 0;
}
