#pragma once
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "cmac.h"
#include "cter.h"
#include "cter.h"

#pragma region ape_container_internal
/* Library-internal APE container reader — kept here rather than in the
 * public cmac.h so the public API surface stays format-agnostic (the
 * upstream MAC SDK does the same: container structure is internal and
 * the decoder exposes query fields instead).
 *
 * These are the same types/functions previously exported by the public
 * header under the `_old` build flag; external tools must use
 * `mac_decoder_get_format` / `mac_decoder_get_frames` instead. */

typedef struct _mac_ape_info {
    // uint32_t version_encoder;
    // uint32_t version_program;
    uint32_t descriptor_bytes;
    uint32_t descriptor_offset;
    uint8_t  md5[16];

    uint32_t header_bytes;
    uint32_t header_data_bytes;
    uint32_t header_data_offset;
    uint32_t header_offset;

    uint32_t blocks_per_frame;
    uint16_t bits_per_sample;
    uint16_t channels;
    uint16_t compression_level;
    uint32_t final_frame_blocks;
    uint32_t sample_rate;
    uint32_t total_frames;    
    
    uint32_t seek_table_alloc;
    uint32_t seek_table_bytes;
    uint32_t seek_table_offset;
    uint32_t* seek_table;
    int64_t* seek_table64;

    uint32_t frames_bytes;
    uint32_t frames_offset;
    uint32_t ape_frame_data_bytes;
    uint32_t ape_frame_data_bytes_high;

    uint32_t terminating_data_bytes;
    uint32_t terminating_data_offset;

    uint32_t tag_offset;
} mac_ape_info_t;

bool mac_misc_ape_parse(const uint8_t* blob, uint32_t bytes, mac_ape_info_t* info, mac_error_t** err);
bool mac_misc_ape_get_frame(const mac_ape_info_t* info, uint32_t frame_idx, const uint8_t* blob, uint32_t bytes, const uint8_t** frame_data, uint32_t* frame_bytes);
void mac_ape_info_free(mac_ape_info_t* info);
bool mac_misc_ape_md5_recompute(const uint8_t* blob, uint32_t bytes, uint8_t out_md5[16]);
bool mac_misc_ape_info_to_wavefmt(const mac_ape_info_t* info, mac_wavefmt_t* fmt);
#pragma endregion // ape_container_internal

#pragma region platform_specific
typedef struct _mac_vfs_source {
    mac_data_source_t core;
    struct _mac_vfs_source* next;
    const char* path;
#ifdef _WIN32
    wchar_t* wpath;
    void* hwnd; // HWAND
    uint32_t wlen;
} mac_vfs_source_t;

wchar_t* misc_utf8_to_utf16(const char* utf8, uint32_t* len);
char* misc_utf16_to_utf8(const wchar_t* utf16, uint32_t* len);
#define pf_strcasecmp(s1, s2) stricmp(s1, s2)
#define pf_strncasecmp(s1, s2, n) strnicmp(s1, s2, n)
#define pf_sleep_milliseconds(ms) Sleep(ms)
#else
    int fd;
} mac_vfs_source_t;

#define misc_utf8_to_utf16(str, len)
#define misc_utf16_to_utf8(str, len)
#define pf_strcasecmp(s1, s2) strcasecmp(s1, s2)
#define pf_strncasecmp(s1, s2, n) strncasecmp(s1, s2, n)
void pf_sleep_milliseconds(uint32_t ms);
#endif

void mac_vfs_source_destroy(mac_vfs_source_t* source);
bool mac_vfs_source_init(mac_vfs_source_t* source, const char* path);
bool mac_vfs_source_clone(mac_vfs_source_t* dst, const mac_vfs_source_t* src);

#pragma endregion // platform_specific
#pragma region alloc
extern mac_allocator_t def_alloc;

#define mac_malloc(size) def_alloc.malloc((size_t)(size))
#define mac_malloc0(size) memset(def_alloc.malloc((size_t)(size)), 0, (size_t)(size))
#define mac_realloc(ptr, size) def_alloc.realloc(ptr, (size_t)(size))
#define mac_free(ptr) def_alloc.free(ptr)
#define mac_clean_ptr(ptr) do { if (ptr) { def_alloc.free(ptr); ptr = NULL; } } while (0)

#define mac_align_malloc(size, align) def_alloc.align_malloc((size_t)(size), (size_t)(align))
#define mac_align_free(ptr) def_alloc.align_free(ptr)
#define mac_clean_aligned_ptr(ptr) do { if (ptr) { def_alloc.align_free(ptr); ptr = NULL; } } while (0)

#define mac_new(T) (T*)def_alloc.malloc(sizeof(T))
#define mac_new0(T) (T*)memset(def_alloc.malloc(sizeof(T)), 0, sizeof(T))
#define mac_newn(T, n) (T*)def_alloc.malloc(sizeof(T) * (n))
#define mac_newn0(T, n) (T*)memset(def_alloc.malloc(sizeof(T) * (n)), 0, sizeof(T) * (n))
#pragma endregion // alloc
#pragma region log
#ifdef MAC_DEBUG
#define mac_critical(message, ...) mac_misc_log(MAC_LOG_LEVEL_CRITICAL, message, ##__VA_ARGS__)
#define mac_error(message, ...) mac_misc_log(MAC_LOG_LEVEL_ERROR, message, ##__VA_ARGS__)
#define mac_warning(message, ...) mac_misc_log(MAC_LOG_LEVEL_WARNING, message, ##__VA_ARGS__)
#define mac_info(message, ...) mac_misc_log(MAC_LOG_LEVEL_INFO, message, ##__VA_ARGS__)
#define mac_debug(message, ...) mac_misc_log(MAC_LOG_LEVEL_DEBUG, message, ##__VA_ARGS__)
#define mac_return_if_fail(expr)                      \
    do {                                              \
        if (!(expr)) {                                \
            mac_warning("%s: %s\n", __func__, #expr); \
            return;                                   \
        }                                             \
    } while (0)

#define mac_return_if_true(expr)                      \
    do {                                              \
        if (expr) {                                   \
            mac_warning("%s: %s\n", __func__, #expr); \
            return;                                   \
        }                                             \
    } while (0)

#define mac_return_val_if_fail(expr, val)             \
    do {                                              \
        if (!(expr)) {                                \
            mac_warning("%s: %s\n", __func__, #expr); \
            return (val);                             \
        }                                             \
    } while (0)

#define mac_return_val_if_true(expr, val)             \
    do {                                              \
        if (expr) {                                   \
            mac_warning("%s: %s\n", __func__, #expr); \
            return (val);                             \
        }                                             \
    } while (0)
#define mac_print_func() mac_debug("%s", __func__)
#else // MAC_DEBUG
#define mac_critical(message, ...) mac_misc_log(MAC_LOG_LEVEL_CRITICAL, message, ##__VA_ARGS__)
#define mac_error(message, ...) mac_misc_log(MAC_LOG_LEVEL_ERROR, message, ##__VA_ARGS__)
#define mac_warning(message, ...) // misc_log(MAC_LOG_LEVEL_WARNING, message, ##__VA_ARGS__)
#define mac_info(message, ...)
#define mac_debug(message, ...)
#define mac_return_if_fail(expr)
#define mac_return_if_true(expr)
#define mac_return_val_if_fail(expr, val)
#define mac_return_val_if_true(expr, val)
#define mac_print_func()
#endif // MAC_DEBUG
#pragma endregion // log
#pragma region error

void mac_error_init(mac_error_t** err, mac_error_domain_e domain, mac_error_code_e code, const char* message);
void mac_error_free(mac_error_t* err);
void mac_error_propagate(mac_error_t** dst, mac_error_t* src);

#pragma endregion // error

#pragma region orchestrator

typedef void (*pfn_mac_notify)(void*);

typedef enum _misc_orchestrator_state : uint_fast32_t {
    E_ORCH_STATE_NONE,
    E_ORCH_STATE_READY,
    E_ORCH_STATE_BUSY,
    E_ORCH_STATE_DONE,
    E_ORCH_STATE_CNT
} misc_orchestrator_state_e;

typedef struct _misc_orchestrator_job {
    struct _misc_orchestrator_job* next;
    pfn_mac_notify func, abort;
    void* usd;
    _Atomic(misc_orchestrator_state_e) state;
} misc_orchestrator_job_t;

typedef struct _misc_orchestrator misc_orchestrator_t;

//
// create a new orchestrator with @cnt worker threads
// 0 means hardware concurrency
misc_orchestrator_t* misc_orchestrator_new(uint32_t cnt);
void misc_orchestrator_free(misc_orchestrator_t* orch);
void misc_orchestrator_push(misc_orchestrator_t* orch, pfn_mac_notify func, pfn_mac_notify abort, void* usd);
uint32_t misc_orchestrator_get_worker_count(misc_orchestrator_t* orch);
uint32_t misc_get_hardware_concurrency();
uint32_t misc_get_cpu_count(void);
#pragma endregion // orchestrator
#pragma region misc
#define MAC_LIKELY(expr)   __builtin_expect(!!(expr), 1)
#define MAC_UNLIKELY(expr) __builtin_expect(!!(expr), 0)

uint32_t misc_clampu(uint32_t val, uint32_t min, uint32_t max);
int32_t misc_clampi(int32_t val, int32_t min, int32_t max);
float misc_clampf(float val, float min, float max);

uint32_t misc_maxu(uint32_t a, uint32_t b);
uint64_t misc_maxu64(uint64_t a, uint64_t b);
int32_t misc_maxi(int32_t a, int32_t b);
float misc_maxf(float a, float b);

uint32_t misc_minu(uint32_t a, uint32_t b);
uint64_t misc_minu64(uint64_t a, uint64_t b);
int32_t misc_mini(int32_t a, int32_t b);
float misc_minf(float a, float b);

void misc_relative_from_now(struct timespec* abs, uint32_t ms);
#pragma endregion // misc
#pragma region bitstream
//
// bit-reader / bit-writer primitives used by APE bitstream layer.
// Both sides are MSB-first and address bits inside a uint32 word.
// little-endian only.
//
// writer:  write_bits(v, n) puts n MSB-first bits; grow on demand.
// reader:  read_bits(n) returns next n MSB-first bits, 0 on underflow.
//          align_to_byte advances the bit cursor to the next byte boundary.
//
// CRC32 uses polynomial 0x04C11DB7 with init=0xFFFFFFFF and final xor 0xFFFFFFFF,
// matching the APE SDK and zlib's crc32() on inputs <4GB.

typedef struct _misc_bitwriter {
    uint32_t* words;
    uint32_t  words_cap;   // capacity in uint32 (bytes/4)
    uint32_t  bit_index;   // next bit to write, 0..(cap*32)
    uint32_t  bytes_cap;   // initial reservation; bumped on grow
} misc_bitwriter_t;

typedef struct _misc_bitreader {
    const uint8_t* bytes;
    size_t   bytes_len;
    uint32_t bit_index;    // next bit to read, 0..(bytes_len*8)
    uint32_t bits_len;     // bytes_len * 8, cached
    bool     underflow;    // set on read past end
} misc_bitreader_t;

bool     misc_bitwriter_init(misc_bitwriter_t* w, uint32_t initial_bytes);
void     misc_bitwriter_destroy(misc_bitwriter_t* w);
bool     misc_bitwriter_write_bits(misc_bitwriter_t* w, uint32_t value, uint32_t n_bits);
bool     misc_bitwriter_align_to_byte(misc_bitwriter_t* w);
bool     misc_bitwriter_steal(misc_bitwriter_t* w, uint8_t** out_bytes, size_t* out_len);

void     misc_bitreader_init(misc_bitreader_t* r, const uint8_t* bytes, size_t len);
uint32_t misc_bitreader_read_bits(misc_bitreader_t* r, uint32_t n_bits);
bool     misc_bitreader_align_to_byte(misc_bitreader_t* r);
bool     misc_bitreader_underflow(const misc_bitreader_t* r);

uint32_t misc_crc32(const uint8_t* buf, size_t len);
uint32_t misc_crc32_update(uint32_t crc, const uint8_t* buf, size_t len);
#pragma endregion // bitstream
#pragma region ape_builder


// typedef enum _misc_ape_builder_levels : uint16_t {
//     E_APE_BUILDER_LEVEL_1 = 1000,
//     E_APE_BUILDER_LEVEL_2 = 2000,
//     E_APE_BUILDER_LEVEL_3 = 3000
// } misc_ape_builder_levels_e;

typedef struct _misc_ape_builder_args {
    mac_encode_levels_e level;
    uint16_t bits_per_sample;
    uint16_t channels;
    uint32_t sample_rate;
    uint32_t blocks_per_frame;  // 73728 / 4x / 16x
} misc_ape_builder_args_t;

typedef struct _misc_ape_data_pair {
    uint32_t offset, bytes;
} misc_ape_data_pair_t;

typedef struct _misc_ape_builder {
    misc_ape_builder_args_t args;
    misc_ape_data_pair_t header, header_data;
    misc_ape_data_pair_t descriptor;
    
    misc_ape_data_pair_t seek_table;

    // Raw 32-bit LE values as written by the encoder; NULL when total_frames is 0.
    // During build, holds accumulated per-frame offsets; converted to
    // absolute (blob-relative) values at finalize.
    c_byte_array_t* seek_table32;
    c_byte_array_t* frames;       // accumulated frame-data buffer
    c_byte_array_t* output;  // assembled blob (take() hands out its data)
    // // absolute frame start offsets in the source stream as int64 (rollover-corrected).
    // // the accumulator is applied during parse exactly like MAC SDK's `Convert32BitSeekTable`
    // int64_t* seek_table64;

    misc_ape_data_pair_t frame_data;
    misc_ape_data_pair_t terminating_data;

    uint32_t final_frame_blocks;
    uint32_t total_frames;
    uint32_t tag_offset;

    uint8_t  md5[16];

    /* ---- builder-internal state (private to codec.c) ---- */
    bool      finalized;
    // uint16_t format_flags;        // 0 unless caller sets it
    
} misc_ape_builder_t;

void misc_ape_builder_free(misc_ape_builder_t* b);
misc_ape_builder_t* misc_ape_builder_new(misc_ape_builder_args_t* args);

/**
 * Append a complete APE frame body to the builder. The frame's
 * prepended leftover bytes (from the previous frame) are folded in
 * via the seek-table fallback; the frame's trailing leftover is
 * stored in the builder and re-prepended for the next call.
 */
bool misc_ape_builder_append_frame(misc_ape_builder_t* b, const uint8_t* frame_bytes, uint32_t frame_bytes_count);

/** Compensate a previously-appended frame's seek offset by `add`
 *  bytes (used to bump the last frame's seek to account for the
 *  follow-on leftover). */
bool misc_ape_builder_adjust_last_seek(misc_ape_builder_t* b, uint32_t add);

/** Append raw bytes to the builder's frame data buffer (used for
 *  the trailing 4-byte final-word trailer). */
bool misc_ape_builder_append_raw(misc_ape_builder_t* b, const uint8_t* bytes, uint32_t count);

/** Override `final_frame_blocks`. Pass 0 to keep the value tracked
 *  from previous submits / append_frame calls. */
void misc_ape_builder_set_final_frame_blocks(misc_ape_builder_t* b, uint32_t final_frame_blocks);

/** Number of frames currently held in the builder. */
uint32_t misc_ape_builder_frame_count(misc_ape_builder_t* b);

/** Total bytes of frame data (sum of frame body sizes). */
uint32_t misc_ape_builder_frames_bytes(misc_ape_builder_t* b);

/**
 * Freeze the builder by patching in the descriptor's size and MD5
 * fields. Header data (a WAV header to embed, etc.) and terminating
 * data follow the seek table in the final layout; both may be NULL/0.
 *
 * The builder remains usable for `take()` after this returns.
 */
bool misc_ape_builder_finalize(misc_ape_builder_t* b, const uint8_t* header_data, uint32_t header_data_bytes, const uint8_t* term_data, uint32_t term_data_bytes);

/** Hand the final APE byte stream to the caller. After this returns
 *  `true`, `*out_bytes` and `*out_bytes_count` are populated; the
 *  caller frees with `mac_free`. */
bool misc_ape_builder_take(misc_ape_builder_t* b, uint8_t** out_bytes, uint32_t* out_bytes_count);


#pragma endregion // ape_builder