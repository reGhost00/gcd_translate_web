/**
 * \file
 * \brief cmac — Monkey's Audio (APE) v3990 codec, single-header C API.
 *
 * cmac is a compact C re-implementation of the MAC 13.18 reference
 * SDK. It targets the latest encoded bitstream format (encoder
 * version 3990), supports mono/stereo 16-bit PCM, and is callable
 * from any C / C++ project via two memory models ("push" and
 * "push-pull").
 *
 * Two memory models share the same `submit` / `finish` surface, but
 * the meaning of the parameters is mode-dependent:
 *
 *  - **push** (`mac_encoder_new()` / `mac_decoder_new()`): the caller
 *    owns the source bytes and drives the pipeline by handing the
 *    library successive windows via `*_submit_frames()`; the final
 *    (possibly short) window is handed to `*_finish()`.
 *
 *  - **push-pull** (`*_new_with_source()`): a `read` callback is
 *    supplied at construction. `*_submit_frames()` no longer carries
 *    source bytes — it asks the library to pull another window from
 *    the callback (`bytes` is a size hint) and produce output.
 *    `*_finish()` ignores its input parameters and keeps pulling
 *    until EOF.
 *
 * Decoder push-mode `finish` decodes the final short window in place:
 * the buffer must have its consumed prefix zeroed and the new tail
 * moved to the buffer base (see `mac_decoder_submit_finish` and the
 * convert.* tools). The library does not copy or cache push-side
 * input bytes.
 *
 * \section capacity Capacity limits
 *
 * cmac currently caps each individual source at **4 GiB**. The
 * `mac_ape_info_t` struct still parses `APE_DESCRIPTOR.
 * nAPEFrameDataBytesHigh` and stores `seek_table` as `int64_t`
 * (with MAC-SDK-style accumulator rollover — see
 * `mac_decoder_seek_reminder_for`) so the
 * remaining pieces can be upgraded to `uint64_t` cleanly later.
 *
 * \section error Error model
 *
 * Every function returns `bool`. On failure, when the caller passed
 * a non-NULL `mac_error_t**`, the function fills an error with
 * `domain` + `code` + human-readable message. Callers own the
 * pointer and must release it via `mac_error_free()` (or
 * `mac_error_print_and_free()` to log + free in one step).
 */

#pragma once

// #ifdef _WIN32
// #include <windows.h>
// #endif

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef MAC_API_STDCALL
#define MAC_API __stdcall
#else
#define MAC_API
#endif

#pragma region misc
#pragma region misc_alloc
/* ========================================================================== */
/*                              Allocator override                             */
/* ========================================================================== */
/**
 * \name Memory allocation
 *
 * Install a custom allocator once before any other cmac function is
 * called. The struct is copied verbatim, so the caller may free its
 * memory right after `mac_misc_set_allocator()` returns.
 *
 * The default allocator is the platform `malloc`/`free`.
 *
 * `align_malloc` / `align_free` must return memory aligned to any
 * requested power-of-two alignment (the library only ever asks for
 * alignment multiples of the natural pointer size).
 */

typedef void* (*pfn_mac_malloc)(size_t size);
typedef void* (*pfn_mac_realloc)(void* ptr, size_t size);
typedef void* (*pfn_mac_align_malloc)(size_t size, size_t align);
typedef void  (*pfn_mac_notify)(void* usd);
typedef bool  (*pfn_mac_notifyb)(void* usd);

/** Allocator vtable. All function pointers are required. */
typedef struct _mac_allocator {
    pfn_mac_malloc       malloc;
    pfn_mac_realloc      realloc;
    pfn_mac_notify       free;
    pfn_mac_align_malloc align_malloc;
    pfn_mac_notify       align_free;
} mac_allocator_t;

/**
 * Install a custom allocator that will be used by every subsequent
 * cmac allocation.
 *
 * \param allocator fully populated vtable (no NULL fields).
 * \return `true` on success, `false` if @p allocator is malformed.
 *
 * Must be called exactly once, before any other cmac function.
 * Calling it after allocations have already happened, or more than
 * once, is undefined.
 */
bool MAC_API mac_misc_set_allocator(const mac_allocator_t* allocator);

/**
 * Free a buffer returned by any cmac API (e.g. encoded stream from
 * `mac_encoder_finish`, decoded PCM from `mac_decoder_submit_finish`, WAV
 * blobs from the wave wrap helpers).
 *
 * Use this instead of plain `free()` so memory stays compatible with
 * a custom allocator installed via `mac_misc_set_allocator()`.
 *
 * \param ptr memory returned by cmac, or `NULL` (no-op).
 */
void MAC_API mac_misc_free(void* ptr);
#pragma endregion // misc_alloc
#pragma region misc_log

/** Severity of a log message. `MAC_LOG_LEVEL_CRITICAL` aborts the
 *  process. Other levels are advisory only. */
typedef enum _mac_log_level : uint32_t {
    MAC_LOG_LEVEL_CRITICAL,
    MAC_LOG_LEVEL_ERROR,
    MAC_LOG_LEVEL_WARNING,
    MAC_LOG_LEVEL_INFO,
    MAC_LOG_LEVEL_DEBUG,
    MAC_LOG_LEVEL_CNT
} mac_log_level_e;

/**
 * Callback signature for a user-supplied log sink. The library
 * calls this once per log line and may invoke it concurrently from
 * worker threads.
 *
 * \param level severity
 * \param msg   NUL-terminated UTF-8 / ASCII message buffer
 * \param usd   opaque pointer supplied at registration time
 */
typedef void (MAC_API* pfn_mac_log_handle)(mac_log_level_e level, const char* msg, void* usd);

/**
 * Replace the default log handler (which writes to stderr) with a
 * user-defined sink. Passing `NULL` for `ph` silences logging.
 *
 * \param ph  callback to invoke, or `NULL` for silence
 * \param usd opaque pointer forwarded to every callback invocation
 *
 * Safe to call repeatedly; the most recent handler wins.
 */
void MAC_API mac_misc_set_log_handler(pfn_mac_log_handle ph, void* usd);

void MAC_API mac_misc_log (mac_log_level_e level, const char* format, ...);

#pragma endregion // misc_log
#pragma region misc_error

/** Result codes; negative means "lookup the value" — only `MAC_OK` (0)
 *  means success. `MAC_NEED_MORE_DATA` indicates the caller must
 *  provide a larger buffer or more source bytes before retrying. */
typedef enum _mac_error_code : uint32_t {
    MAC_OK,
    MAC_EOF,
    MAC_NEED_MORE_DATA,         /**< submission window too small; need larger */
    MAC_NEED_MORE_SPACE,        /**< output buffer too small; need larger */
    MAC_ERROR_CANCELLED,
    MAC_ERROR_BAD_PARAMETER,
    MAC_ERROR_DECODER_FRAME,    /**< a frame's bitstream is malformed */
    MAC_ERROR_ENCODER_FRAME,    /**< the encoder could not produce a valid frame */
    MAC_ERROR_INSUFFICIENT_MEMORY,
    MAC_ERROR_INVALID_OPERATION, /**< called in the wrong state / sequence */
    MAC_ERROR_INVALID_INPUT_FILE,/**< header magic / sizes don't match APE */
    MAC_ERROR_UNSUPPORTED_INPUT_FILE, /**< valid APE magic but unsupported container version/format (e.g. pre-3.98 files) */
    MAC_ERROR_OPERATION_FAILED,
    MAC_ERROR_NO_DATA,
    MAC_ERROR_TOO_MUCH_DATA,    /**< the user's output buffer was too small */
    MAC_ERROR_UNDEFINED,
    MAC_ERROR_CODE_CNT
} mac_error_code_e;

/** Which subsystem produced the error. */
typedef enum _mac_error_domain : uint32_t {
    MAC_ERROR_DOMAIN_GLOBAL,
    MAC_ERROR_DOMAIN_CODEC,
    MAC_ERROR_DOMAIN_DECODE,
    MAC_ERROR_DOMAIN_ENCODE,
    MAC_ERROR_DOMAIN_MISC,
    MAC_ERROR_DOMAIN_CNT
} mac_error_domain_e;

/** Heap-allocated error descriptor. Created by failed cmac calls. */
typedef struct _mac_error {
    mac_error_domain_e domain;
    mac_error_code_e   code;
    char*              message;
} mac_error_t;

/**
 * Release an error descriptor previously returned via a failed call.
 *
 * \param err pointer returned by a cmac call, or `NULL` (no-op).
 */
void MAC_API mac_error_free(mac_error_t* err);

/**
 * Log the error through the active log handler at `ERROR` level, then
 * release it. Convenience wrapper for the common "I don't care about
 * the error, just tell me" pattern.
 *
 * \param err pointer returned by a failed cmac call (must not be NULL).
 */
void MAC_API mac_error_print_and_free(mac_error_t* err);


#pragma endregion // misc_error
#pragma region misc_wave
/**
 * \name PCM format descriptor
 *
 * `mac_wavefmt_t` carries the audio layout for both WAV input
 * probing and decoded-output signaling. It mirrors the standard
 * Microsoft WAVEFORMATEX fields, plus `samples_per_block` which is
 * codec-specific (APE blocks-per-frame) and only meaningful as
 * configuration input.
 */

typedef enum _mac_wave_type {
    MAC_WAVE_TYPE_UNKNOWN,
    MAC_WAVE_TYPE_PCM,
    MAC_WAVE_TYPE_IEEE_FLOAT,
} mac_wave_type_e;

typedef enum _mac_wave_bits_per_sample : uint16_t {
    MAC_WAVE__8BIT_PER_SAMPLE  = 8,
    MAC_WAVE_16BIT_PER_SAMPLE = 16,
    MAC_WAVE_24BIT_PER_SAMPLE = 24,
    MAC_WAVE_32BIT_PER_SAMPLE = 32
} mac_wave_bits_per_sample_e;

typedef struct _mac_wavefmt {
    mac_wave_type_e format;
    uint32_t samples_per_sec;
    uint32_t avg_bytes_per_sec;
    mac_wave_bits_per_sample_e bits_per_sample;
    uint16_t channels;           /**< 1..N */
    uint16_t block_align;        /**< channels * (bits_per_sample / 8) */
    uint16_t samples_per_block;  /**< codec-specific config (encoder's `samples_per_block`) */
} mac_wavefmt_t;

/**
 * Prepend a 44-byte PCM WAV header to `*pcm`, growing the buffer as
 * needed.
 *
 * \param[in,out] pcm    pointer to the PCM byte buffer; may be
 *                       reallocated; caller frees with `mac_misc_free`.
 * \param[in]     info   PCM format descriptor (`samples_per_block`
 *                       is ignored).
 * \param[in,out] bytes  in: PCM byte count; out: total WAV byte count
 *                       (header + PCM).
 *
 * \return `true` on success.
 */
bool MAC_API mac_misc_wave_pcm_header_wrap(uint8_t** pcm, const mac_wavefmt_t* info, uint32_t* bytes, mac_error_t** err);

/**
 * Prepend an ADPCM-WAV header (Microsoft WAVE_FORMAT_ADPCM / IMA
 * ADPCM style) to `*adpcm`. Mainly kept for the legacy demo; new
 * callers should use the APE container directly.
 */
bool MAC_API mac_misc_wave_adpcm_header_wrap(uint8_t** adpcm, const mac_wavefmt_t* info, uint16_t storage_block_align, uint16_t samples_per_block, uint64_t total_pcm_frames, uint32_t* bytes, mac_error_t** err);

/**
 * In-place int16 -> float32 conversion (one frame per `frames`).
 *
 * \param src PCM int16 source (length `frames * channels` int16)
 * \param dst float32 destination (length `frames * channels` float)
 * \param frames number of stereo/mono frames to convert
 * \param channels number of channels (1 or 2 typical)
 */
void MAC_API mac_misc_wave_s16_to_f32(const int16_t* src, float* dst, uint64_t frames, uint32_t channels);


#pragma endregion // misc_wave

/**
 * Callback fired when an async convert completes. Always invoked on
 * a worker thread — not the caller's thread — and at most once per
 * `mac_*_convert_async` call.
 *
 * \param host the encoder/decoder handle originally associated with
 *              the operation (handy for tying back to the caller's
 *              bookkeeping; safe to ignore by passing NULL through).
 * \param res  opaque result handle; pass to `mac_*_convert_finish`
 *              when convenient. Ref-counted; outlasts the callback.
 * \param usd  opaque user pointer forwarded verbatim from the
 *              `_async` invocation.
 */
typedef void (MAC_API* pfn_mac_async_callback)(void* host, void* res, void* usd);

#pragma endregion // misc

#pragma region source
#pragma region source_vfs
/**
 * \name Virtual filesystem
 *
 * A small `vfs` vtable is exposed for advanced "pull" users. Most
 * callers will not use it directly — the higher-level
 * `mac_data_source_t` wraps it with the codec.
 */

typedef enum _mac_file_seek {
    MAC_FILE_SEEK_SET = 0,
    MAC_FILE_SEEK_CUR,
    MAC_FILE_SEEK_END
} mac_file_seek_e;

/**
 * Read up to `bytes` bytes into `buff`. Returns bytes actually read
 * (0 indicates EOF, negative is an error).
 */
typedef int64_t (MAC_API* pfn_mac_vfs_read)(uint8_t* buff, uint64_t bytes, void* usd);

/** Write up to `bytes` bytes from `buff`. */
typedef int64_t (MAC_API* pfn_mac_vfs_write)(const uint8_t* buff, uint64_t bytes, void* usd);

/** Move the read/write position. */
typedef int64_t (MAC_API* pfn_mac_vfs_seek)(uint64_t offset, mac_file_seek_e whence, void* usd);

/** Total byte size of the underlying object. */
typedef int64_t (MAC_API* pfn_mac_vfs_query_size)(void* usd);

/** Virtual filesystem vtable. */
typedef struct _mac_vfs {
    pfn_mac_vfs_read        read;
    pfn_mac_vfs_write       write;
    pfn_mac_vfs_seek        seek;
    pfn_mac_vfs_query_size  query;
    /* void* usd; */ /* user pointer is threaded separately */
} mac_vfs_t;

#pragma endregion // source_vfs
#pragma endregion // source
#pragma region codec
/**
 * \name Data source (push-pull model)
 *
 * `mac_data_source_t` is the vtable the library uses to read source
 * bytes when running in "push-pull" mode. The `open` / `close`
 * callbacks are optional; `read` is required; `seek` and `query`
 * are required only when the source is seekable / sized.
 *
 * If you don't need seekable I/O, simply supply `read` + (optionally)
 * `open` / `close`, and the decoder will work as a streaming source.
 */
typedef struct _mac_data_source {
    pfn_mac_notifyb         open;    /**< optional: return false to abort create */
    pfn_mac_vfs_read        read;    /**< required */
    pfn_mac_vfs_seek        seek;    /**< optional, must pair with query */
    pfn_mac_vfs_query_size  query;   /**< optional, must pair with seek */
    pfn_mac_notify          close;   /**< optional */
} mac_data_source_t;


/**
 * \name Cancellation primitive
 *
 * `mac_cancellable_t` is a thread-safe, reference-counted flag used
 * to ask long-running operations (convert / decode / encode) to
 * stop cooperatively. The library never destroys the cancellable on
 * its own — callers retain one ref for the duration of an operation
 * and release it via `mac_cancellable_unref()` afterwards.
 *
 * Polling convention: long-running workers peek at the cancellable
 * between coarse work units (between APE frames, between segment
 * jobs, before issuing an IO call). Per-sample polling (e.g. inside
 * `nn_compress`) is NOT supported — short-circuiting mid-frame would
 * leave predictor state inconsistent, and the NN hot path is too
 * tight for atomic checks anyway.
 *
 * `mac_cancellable_reset()` puts the object back into the not-cancelled
 * state for reuse; in concurrent scenarios (multiple workers still
 * polling a stale cancellable) prefer to allocate a fresh
 * `mac_cancellable_new()` per operation rather than reset.
 */
typedef struct _mac_cancellable mac_cancellable_t;

/**
 * Allocate a new cancellable in the not-cancelled state. Reference
 * count is 1; release with `mac_cancellable_unref()`.
 */
mac_cancellable_t* MAC_API mac_cancellable_new(void);

/**
 * Atomically set the cancellable to the cancelled state. Safe to
 * call from any thread (including the cancelled worker itself,
 * though that is unusual). Idempotent — calling repeatedly after
 * the first set has no further effect until `mac_cancellable_reset()`
 * is called.
 */
void MAC_API mac_cancellable_cancel(mac_cancellable_t* cancellable);

/**
 * Test the cancelled flag without any side effect. Returns true iff
 * `mac_cancellable_cancel()` (or equivalent) has been called more
 * recently than the last `mac_cancellable_reset()`.
 */
bool MAC_API mac_cancellable_is_cancelled(const mac_cancellable_t* cancellable);

/**
 * Reset the flag to not-cancelled. Useful when reusing a cancellable
 * for a sequence of independent operations; in that case prefer
 * allocating a fresh cancellable to avoid races with workers that
 * may still be polling the previous operation.
 */
void MAC_API mac_cancellable_reset(mac_cancellable_t* cancellable);

/**
 * If the cancellable is set, fill `*err` (when non-NULL) with a
 * `MAC_ERROR_CANCELLED` descriptor and return true. Intended to be
 * called by the long-running entry points between work units; the
 * returned boolean is the same as `mac_cancellable_is_cancelled()`
 * (the side effect is only the error fill).
 */
bool MAC_API mac_cancellable_set_error_if_cancelled(mac_cancellable_t* cancellable, mac_error_t** err);

/** Increment refcount; thread-safe. Returns the same pointer (or NULL). */
mac_cancellable_t* MAC_API mac_cancellable_ref(mac_cancellable_t* cancellable);

/** Decrement refcount; frees at zero. NULL-safe. */
void MAC_API mac_cancellable_unref(mac_cancellable_t* cancellable);

/** Decrement refcount exactly once and null the caller's pointer. */
void MAC_API mac_cancellable_free(mac_cancellable_t* cancellable);

#pragma region codec_encoder
/**
 * \name Encoder
 *
 * The encoder consumes interleaved 16-bit signed PCM and produces
 * an APE container byte stream.
 *
 * Use `mac_encoder_config_t` to declare the input PCM layout
 * (sample rate, channels, blocks-per-frame, total sample count
 * for accurate `final_frame_blocks`).
 */

typedef enum _mac_encode_levels : uint16_t {
    MAC_ENCODE_LEVEL_FAST = 1000,
    MAC_ENCODE_LEVEL_NORMAL = 2000,
    MAC_ENCODE_LEVEL_HIGH = 3000,
    MAC_ENCODE_LEVEL_EXTRA = 4000,
    MAC_ENCODE_LEVEL_INSANE = 5000,
} mac_encode_levels_e; 

typedef struct _mac_encoder_config {
    mac_wavefmt_t pcm_format;          /**< input PCM layout */
    uint32_t      samples_per_block;   /**< APE blocks per frame (e.g. 73728) */
    uint8_t       adpcm_bps;           /**< legacy field (informational; codec is s16 PCM-native) */
    mac_encode_levels_e level;         /**< compression level */
    uint32_t      storage_block_align; /**< unused, derived from pcm_format.block_align */
    uint64_t      total_pcm_frames;    /**< if 0, total length is computed from submit data */
} mac_encoder_config_t;

typedef struct _mac_encoder mac_encoder_t;

/** Release an encoder instance. */
void MAC_API mac_encoder_free(mac_encoder_t* enc);

/** Decrement the reference count; frees at zero. NULL-safe. */
void MAC_API mac_encoder_unref(mac_encoder_t* enc);

/** Increment the reference count; thread-safe. */
mac_encoder_t* MAC_API mac_encoder_ref(mac_encoder_t* enc);

/**
 * Full-featured encoder constructor (push / push-pull combined).
 *
 * \param src    push-pull data source, or NULL for pure push
 * \param cfg    PCM layout + codec knobs (see `mac_encoder_config_t`)
 * \param usd    user data threaded into every `src->*()` callback
 * \param[out] err   error descriptor on failure
 */
mac_encoder_t* MAC_API mac_encoder_new_full(const mac_data_source_t* src, const mac_encoder_config_t* cfg, void* usd, mac_error_t** err);

/** Shortcut: push-pull encoder, no preset PCM layout. The first
 *  submit parses the source WAV header. */
mac_encoder_t* MAC_API mac_encoder_new_with_source(const mac_data_source_t* src, void* usd);

/** Shortcut: push encoder with pre-configured PCM layout (skipping
 *  the WAV header probe on first submit). */
mac_encoder_t* MAC_API mac_encoder_new_with_config(const mac_encoder_config_t* cfg, mac_error_t** err);

/** Shortcut: default push encoder (probe WAV header from first submit). */
mac_encoder_t* MAC_API mac_encoder_new();


/**
 * Whole-file encode driver (sync). Reads PCM from `pin` (any format
 * ffprobe recognises — including WAV / FLAC / MP3 / raw s16le via the
 * bundled input helpers), encodes a level-NORMAL APE file and writes
 * it atomically to `pout`. Multithreaded internally: PCM is split
 * into whole APE-frame segments and encoded in parallel, then
 * assembled serially on a single IO thread so the on-disk seek
 * table / MD5 / FixupFrame chain stays correct.
 *
 * \param pin          path to the source audio.
 * \param pout         destination `.ape` path. On any failure or
 *                     cancellation `pout` is left untouched (the
 *                     library writes to `<pout>.tmp` and renames over
 *                     on success).
 * \param cancellable  optional; when non-NULL, polled between APE-frame
 *                     units. On cancellation the temp file is removed
 *                     and `*err` is set to `MAC_ERROR_CANCELLED`.
 * \param[out] err     error descriptor on failure.
 *
 * \return true on success.
 */
bool MAC_API mac_encoder_convert(const char* pin, const char* pout,
                                 mac_cancellable_t* cancellable,
                                 mac_error_t** err);

/**
 * Whole-file encode driver (async). Same internal pipeline as
 * `mac_encoder_convert` — kicked off onto the library's internal
 * worker pool, non-blocking. Returns immediately; on completion the
 * caller-supplied `cb` is invoked on a worker thread with the GLib-
 * style `(host, res, usd)` triple and the caller is expected to call
 * `mac_encoder_convert_finish` from any thread to extract the APE
 * blob.
 *
 * \param pin          source audio path (same as `mac_encoder_convert`).
 * \param cancellable  optional, same semantics as the sync version.
 * \param cb           GLib-style ready callback. Invoked at most once
 *                     per call; safe to call from any thread.
 * \param usd          opaque user pointer forwarded to `cb`.
 */
void MAC_API mac_encoder_convert_async(const char* pin,
                                       mac_cancellable_t* cancellable,
                                       pfn_mac_async_callback cb,
                                       void* usd);

/**
 * Extract the APE blob from a previously kicked-off async convert.
 *
 * Called from the ready callback or any thread thereafter. Blocks
 * until the worker is done if necessary. On success `*bytes` is
 * populated with the APE byte count and the returned buffer is
 * owned by the caller (free with `mac_misc_free`). The opaque `enc`
 * handle is released internally before returning; the caller should
 * not call `mac_encoder_free` on it.
 *
 * On failure returns NULL and fills `*err` (when non-NULL). `*bytes`
 * is left zeroed.
 */
uint8_t* MAC_API mac_encoder_convert_finish(mac_encoder_t* enc, void* res,
                                            uint32_t* bytes, mac_error_t** err);

/**
 * Get the codec parameters actually in use: APE block size,
 * blocks-per-frame, ADPCM bits-per-sample. Useful for tooling that
 * needs to know the frame shape.
 */
bool MAC_API mac_encoder_get_args(mac_encoder_t* enc, uint32_t* storage_block_align, uint32_t* samples_per_block, uint32_t* adpcm_bps);

/**
 * Read the resolved input PCM format (channels, sample_rate,
 * bits_per_sample, block_align). Available immediately when the
 * encoder was created with a preset `cfg`, otherwise after the first
 * submit / finish has parsed the WAV header.
 */
bool MAC_API mac_encoder_get_format(mac_encoder_t* enc, mac_wavefmt_t* wfe, mac_error_t** err);

/**
 * Submit a window of PCM bytes for encoding. The encoder consumes
 * input in whole-frame chunks; trailing bytes that don't complete a
 * frame stay in the caller's buffer and must be passed back through
 * `finish(blob, ...)`. `finish()` emits them as the final short APE
 * frame (`nFinalFrameBlocks`) after rounding down to `block_align`.
 *
 * In **push-pull** mode (`_source` constructor / `src != NULL`) the
 * library reads the window itself: `pcm` is ignored, `*bytes` is a
 * size hint only, and the <1-frame leftover is kept internally until
 * `finish()`. The first successful call parses the source WAV header
 * (unless a preset `cfg` was given).
 *
 * \param[in,out] pcm    push: pointer to PCM byte buffer; on success,
 *                       advanced by bytes consumed (always a multiple
 *                       of `block_align * samples_per_block`).
 *                       push-pull: ignored.
 * \param[out]    blob   optional: when non-NULL and the call succeeds,
 *                       weak pointer into the encoder's internal sink
 *                       at the start of the bytes appended by this
 *                       call. The finalized APE container still comes
 *                       from `finish()`.
 * \param[in,out] bytes  in: PCM byte count available (push) or size
 *                       hint (push-pull); out: new APE
 *                       bytes appended to the internal sink.
 * \param[out] err      error descriptor on failure.
 *
 * \return true on success / recoverable `NEED_MORE`.
 */
bool MAC_API mac_encoder_submit_frames(mac_encoder_t* enc, uint8_t** pcm, const uint8_t** blob, uint32_t* bytes, mac_error_t** err);
bool MAC_API mac_encoder_submit_finish(mac_encoder_t* enc, const uint8_t* blob, uint32_t* bytes, uint8_t** output, mac_error_t** err);

/**
 * Unbuffered process-mode encoding, exclusive with batch submit/finish.
 * Encoded intermediate bytes are written directly to the caller buffer and
 * are an opaque, library-private representation rather than a complete APE
 * container. The caller must concatenate every successful call's output in
 * order and retain the complete sequence for `mac_encoder_process_finish`.
 *
 * Every call before the last must contain whole `samples_per_block` frames;
 * only the final call may encode a short frame.
 *
 * \param[in,out] pcm    input PCM window; advanced past consumed samples.
 * \param[out]    ape    caller-owned buffer receiving opaque intermediate data.
 * \param[in,out] bytes  in: PCM bytes available; out: intermediate bytes written.
 */
bool MAC_API mac_encoder_process_frames(mac_encoder_t* enc, uint8_t** pcm, uint8_t** ape, uint32_t* bytes, mac_error_t** err);

/**
 * Finish process-mode encoding and build a normal APE container.
 *
 * `process` must contain the complete concatenation of all bytes returned by
 * every preceding `mac_encoder_process_frames` call on this encoder. The
 * intermediate representation is accepted only by this function and must
 * never be stored or exposed as an APE file. On success `*output` receives a
 * complete caller-owned APE blob, released with `mac_misc_free`, and `*bytes`
 * is replaced with its size.
 */
bool MAC_API mac_encoder_process_finish(mac_encoder_t* enc, const uint8_t* process, uint32_t* bytes, uint8_t** output, mac_error_t** err);

/**
 * Finalize encoding. Two call patterns:
 *
 *   1. `mac_encoder_finish(enc, NULL, &n, NULL, &err)` — query total
 *      APE byte count.
 *
 *   2. `mac_encoder_finish(enc, NULL, &n, &ape, &err)` — steal the
 *      APE container blob (`*ape` is now owned by the caller; free
 *      with `mac_misc_free`).
 *
 * For push mode, you may also supply a final `blob` of trailing PCM
 * (any size; whole frames are consumed first, the remaining tail
 * becomes the final short APE frame via `nFinalFrameBlocks`). Any
 * leftover bytes the most recent `submit_frames` could not consume
 * must be passed back here by the caller. If the encoder is still in
 * PREPARE, the blob is treated as a complete WAV (header + body) and
 * the whole input may be handed to `finish()` in one call. To emit
 * zero trailing bytes, pass `NULL` or set `*bytes = 0`. For push-pull
 * mode, `blob`/`*bytes` are ignored — the library pulls until EOF and
 * emits the trailing frame itself.
 */
bool MAC_API mac_encoder_finish(mac_encoder_t* enc, const uint8_t* blob, uint32_t* bytes, uint8_t** output, mac_error_t** err);

/** Discard every cached state; reuse the encoder for a new stream. */
void MAC_API mac_encoder_reset(mac_encoder_t* enc);
#pragma endregion // codec_encoder
#pragma region codec_decoder
/**
 * \name Decoder
 *
 * The decoder converts APE bytes into interleaved 16-bit signed PCM.
 *
 * Memory model "push" (`mac_decoder_new()`): the caller owns the
 * source buffer and feeds it via `mac_decoder_submit_frames()`.
 *
 * Memory model "push-pull" (`mac_decoder_new_with_source()`):
 * same submit/finish API, but the library pulls additional bytes
 * from `src->read` whenever its internal window is exhausted.
 */

typedef struct _mac_decoder mac_decoder_t;

/** Release a decoder instance allocated by `mac_decoder_new*()`. */
void MAC_API mac_decoder_free(mac_decoder_t* dec);

/** Decrement the reference count; frees at zero. NULL-safe and
 *  multi-thread-safe. */
void MAC_API mac_decoder_unref(mac_decoder_t* dec);

/** Increment the reference count; thread-safe. Returns the same
 *  pointer (or NULL if @p dec is NULL). */
mac_decoder_t* MAC_API mac_decoder_ref(mac_decoder_t* dec);

/**
 * Full-featured constructor.
 *
 * \param src    data source vtable for push-pull mode, or NULL for
 *              pure push mode.
 * \param usd    opaque user pointer threaded into every `src->*()`
 *              callback.
 * \param[out] err  error descriptor on failure.
 *
 * The constructor returns NULL only if `src` is given without a
 * `read` callback (BAD_PARAMETER) or on OOM.
 *
 * The output PCM layout is **never** supplied by the caller — like the
 * upstream `IAPEDecompress` API, everything (sample rate, channels,
 * encoding) is discovered from the APE container by the library and
 * queried later via `mac_decoder_get_format` / `mac_decoder_get_frames`
 * (DONE-state gated — i.e. callable between the two
 * `mac_decoder_submit_finish` calls; `get_format` is additionally available
 * in process state after the `APEF` header is parsed).
 */
mac_decoder_t* MAC_API mac_decoder_new_full(const mac_data_source_t* src, void* usd, mac_error_t** err);

/** Shortcut: push-pull decoder, no preset PCM format. */
mac_decoder_t* MAC_API mac_decoder_new_with_source(const mac_data_source_t* src, void* usd);

/** Shortcut: default push decoder; format learned from APE header. */
mac_decoder_t* MAC_API mac_decoder_new();

/**
 * Read the resolved output PCM format (channels, sample_rate,
 * bits_per_sample, block_align).
 *
 * In batch mode this is only callable while the decoder is in the
 * **DONE** state — i.e. between the two `mac_decoder_submit_finish` calls.
 * In process mode it becomes available immediately after the `APEF`
 * stream header has been parsed.
 */
bool MAC_API mac_decoder_get_format(mac_decoder_t* dec, mac_wavefmt_t* wfe, mac_error_t** err);

/**
 * Read the total decoded PCM frame count. Same DONE-state gating as
 * `mac_decoder_get_format`.
 */
bool MAC_API mac_decoder_get_frames(mac_decoder_t* dec, uint64_t* frames, mac_error_t** err);

/**
 * Submit a window of APE bytes for decoding. The decoder consumes
 * input in whole-frame chunks; trailing bytes that don't complete a
 * frame are left for the next call. Frames crossing the boundaries
 * of different submit calls are handled transparently via an
 * internal cross-window leftover buffer.
 *
 * In **push-pull** mode (`_source` constructor / `src != NULL`) the
 * library pulls the bytes itself: the `blob` pointer value is
 * ignored, `*bytes` is a size hint (currently unread; the library
 * reads a fixed internal window). The boundary check still requires
 * non-NULL `blob`/`bytes` and `*bytes != 0` (BAD_PARAMETER
 * otherwise); the first call keeps reading until it can parse the
 * APE header.
 *
 * \param[in,out] blob  push: on call, pointer to the start of
 *                      available APE bytes; on success, advanced by
 *                      bytes consumed. NULL is not allowed.
 *                      push-pull: the pointed-to value is ignored
 *                      (wrapper still rejects a NULL `blob`).
 * \param[in] pcm       optional output pointer (when non-NULL and
 *                      the call succeeds, set to a weak pointer
 *                      into the library's PCM sink buffer; copy out
 *                      before the next call, since the sink may be
 *                      reallocated).
 * \param[in,out] bytes in: available APE byte count (push) or size
 *                      hint (push-pull; wrapper rejects 0); out:
 *                      bytes consumed (push), or new PCM bytes
 *                      produced (see below).
 * \param[out] err      error descriptor on failure.
 *
 * Behaviour summary (push mode):
 *   - The first successful call also parses the APE header.
 *   - Returns `MAC_NEED_MORE_DATA` via `*err` when the window is
 *     too small to complete even one frame; `*blob` and `*bytes`
 *     are unchanged in that case.
 *   - Otherwise, `*blob` advances past consumed bytes, `*bytes`
 *     receives new PCM bytes produced, `*pcm` (if supplied) points
 *     at the start of the new PCM.
 * Behaviour summary (push-pull mode): no `MAC_NEED_MORE_DATA` is
 * surfaced — the library simply keeps pulling until it can produce.
 *
 * \return true on success / recoverable `NEED_MORE`.
 */
bool MAC_API mac_decoder_submit_frames(mac_decoder_t* dec, uint8_t** blob, const uint8_t** pcm, uint32_t* bytes, mac_error_t** err);
/**
 * Finalize decoding and either peek at the produced PCM size
 * (`output == NULL`) or take ownership of the PCM buffer (`output`
 * non-NULL; library returns a buffer the caller must release with
 * `mac_misc_free`).
 *
 * For push mode, the tail data is supplied as `blob` with `*bytes`
 * valid bytes. **The buffer must already contain zeroed prefix bytes
 * matching the previously-consumed count, and the new tail moved to
 * the buffer base**; see `tools/convert.{push,pull,process}.c`
 * for the canonical pattern. The library does **not** copy or cache
 * the input — it reads the user's buffer in place and pads with the
 * already-zeroed prefix.
 *
 * For push-pull mode, `blob`/`bytes` are ignored and the library
 * drives `src->read()` to EOF.
 *
 * Two call patterns are conventional:
 *   1. `mac_decoder_submit_finish(dec, blob, &n, NULL, &err)` to query total
 *      PCM byte count (returned via `n`).
 *   2. `mac_decoder_submit_finish(dec, NULL, &n, &pcm, &err)` to steal the
 *      PCM; `pcm` is now owned by the caller.
 */
bool MAC_API mac_decoder_submit_finish(mac_decoder_t* dec, const uint8_t* blob, uint32_t* bytes, uint8_t** output, mac_error_t** err);

/**
 * Streaming decode into a caller-owned PCM buffer, **dual format**:
 *
 *   - real `.ape` containers (magic `MAC ` / `MACF`): header + seek
 *     table parsed on the first call, then frames are streamed via
 *     the seek table (the 76-byte header stays in the window and is
 *     never "consumed");
 *   - the lightweight `APEF` process stream produced by
 *     `mac_encoder_process_frames()` (magic `APEF` / `APE `): the
 *     20-byte header is parsed and **consumed** on the first call,
 *     then each packet uses the framing
 *     `[frame_bytes u32][pcm_frames u32][frame_body bytes]`.
 *
 * \param[in,out] ape     in: current input position; out: advanced
 *                        past the consumed bytes (an incomplete frame
 *                        tail stays at `*ape` — append data and retry).
 * \param[in]     in_size bytes readable from `*ape`.
 * \param[out]    pcm     writable caller-owned PCM buffer. `NULL` =
 *                        parse/query only (no input consumed, no data
 *                        produced, `*out_size` written as 0).
 * \param[in,out] out_size in: capacity of `pcm` (bytes); out: PCM
 *                        bytes written. When the next frame does not
 *                        fit: nothing produced yet → `false` +
 *                        `MAC_NEED_MORE_SPACE` with `*out_size` =
 *                        required minimum capacity (input untouched,
 *                        retry with a larger buffer); partial frames
 *                        produced → `true`, input advanced only to the
 *                        undecoded frame.
 *
 * First call parses the container header and enters process state;
 * later calls must keep the process state (`submit`/`finish` are
 * rejected while in process state). Insufficient input returns
 * `false` + `MAC_NEED_MORE_DATA` without moving `*ape`. To decode
 * another stream, reuse the handle via `mac_decoder_reset()`.
 *
 * Push-pull (`mac_decoder_new_with_source`) decoders are also
 * supported: the `ape`/`in_size` arguments are ignored (the library
 * reads from the pull source instead) and `ape` may be `NULL`; the
 * `pcm`/`out_size` contract is identical to push mode.
 */
bool MAC_API mac_decoder_process_frames(mac_decoder_t* dec, uint8_t** ape, uint32_t in_size, uint8_t* pcm, uint32_t* out_size, mac_error_t** err);

/**
 * Finish an unbuffered process-mode decode. Any final input is decoded
 * directly into the caller-owned PCM buffer using the same parameter
 * contract as `mac_decoder_process_frames`. The call succeeds only after
 * every container frame has been decoded, then moves the decoder to DONE.
 */
bool MAC_API mac_decoder_process_finish(mac_decoder_t* dec, uint8_t** ape, uint32_t in_size, uint8_t* pcm, uint32_t* out_size, mac_error_t** err);


/**
 * Playback-oriented decode (push-pull source only).
 *
 * Requires `mac_decoder_new_with_source`. First successful call parses the
 * container header (same as process prepare), enters PLAYBACK state, and
 * installs `dec` internal read handlers. Mutually exclusive with
 * submit/finish and process once PLAYBACK is entered (`mac_decoder_reset`
 * returns to PREPARE).
 *
 * \param[out]    output  interleaved PCM
 * \param[in,out] frames  in: frames requested; out: frames actually written
 *                        (may be short on EOF; 0 means EOF with no data)
 */
bool MAC_API mac_decoder_read_frames_f32(mac_decoder_t* dec, float* output, uint64_t* frames, mac_error_t** err);
bool MAC_API mac_decoder_read_frames_s16(mac_decoder_t* dec, int16_t* output, uint64_t* frames, mac_error_t** err);

/**
 * Seek to absolute PCM frame index (0-based). Returns the previous cursor.
 * Requires PLAYBACK (auto-entered via header parse) and `src->seek`.
 * Uses the container seek table when present; otherwise rewinds and discards.
 */
uint64_t MAC_API mac_decoder_seek_to_frame(mac_decoder_t* dec, uint64_t frames, mac_error_t** err);

/** PCM frames already delivered to the caller (playback cursor). */
uint64_t MAC_API mac_decoder_get_prev_frame(mac_decoder_t* dec, mac_error_t** err);

/**
 * Discard every cached state (PCM output, APE window, internal
 * leftover buffer, partial seek table) but keep the codec instance
 * alive. Use between decoding distinct streams on the same handle.
 */
void MAC_API mac_decoder_reset(mac_decoder_t* dec);

#pragma endregion // codec_decoder
#pragma endregion // codec

#pragma region highlevel
/**
 * \name High-level "convert" family
 *
 * Whole-file encode / decode drivers built on top of the
 * `mac_encoder_t` / `mac_decoder_t` primitives. All variants are
 * internally multithreaded and respect `mac_cancellable_t` for
 * cooperative abort (cancellable is polled between APE frames, not
 * inside the per-sample NN filter — see the cancellable section).
 *
 * Two temporal styles mirror GLib's `g_*_async` + `g_*_finish`:
 *   - **Sync**  — `mac_encoder_convert(...)` blocks until done.
 *   - **Async** — `mac_encoder_convert_async(...)` returns immediately;
 *                a ready callback fires on a worker thread, and the
 *                caller calls `mac_encoder_convert_finish` to take
 *                the result.
 *
 * Both encode forms produce an in-memory APE blob; the sync variant
 * writes it to `pout` (atomic temp + rename), the async variant hands
 * the blob to the caller for them to write wherever they want.
 *
 * Decoder counterparts mirror the encoder APIs and produce a
 * caller-owned int16 PCM buffer (or float via the playback helpers).
 */
#pragma region highlevel_threads
/**
 * \name Thread pool for the high-level convert APIs
 *
 * The high-level family lazily allocates a process-wide worker pool
 * used by `mac_*_convert*`. These two setters adjust the pool size;
 * defaults are conservative (≤ 4 workers on first call) so call-sites
 * that never touch the convert APIs pay zero thread-cost.
 */

/**
 * Set the worker count used by the high-level convert APIs. `n = 0`
 * disables multithreading (each convert call runs serially in the
 * caller's thread); values above `MAC_HL_MAX_THREADS` are clamped.
 * May be called between convert operations; in-flight workers are
 * not interrupted.
 */
void MAC_API mac_high_level_set_threads(uint32_t n);

/** Get the current high-level worker count (0 == serial fallback). */
uint32_t MAC_API mac_high_level_get_threads(void);

#pragma endregion // highlevel_threads

#pragma region highlevel_async

/**
 * Opaque GLib-style async result handle. Lifetime extends past the
 * ready callback and until the last `mac_async_result_unref`; cancel
 * is implicit by way of the operation's `mac_cancellable_t`.
 *
 * The async callback signature `pfn_mac_async_callback` is declared
 * up in the `misc` region (before `source`) so it's visible to
 * every codepath that needs it.
 */
typedef struct _mac_async_result mac_async_result_t;

/** Increment refcount. NULL-safe. Thread-safe. */
mac_async_result_t* MAC_API mac_async_result_ref(mac_async_result_t* res);

/** Decrement refcount; frees at zero. NULL-safe. */
void MAC_API mac_async_result_unref(mac_async_result_t* res);

/** Test whether the operation has finished (success or failure). */
bool MAC_API mac_async_result_is_ready(const mac_async_result_t* res);

/**
 * Fetch the operation's error descriptor (if any). Returned pointer
 * is a borrowed reference — do not free.
 */
bool MAC_API mac_async_result_get_error(const mac_async_result_t* res,
                                       mac_error_t** err);

/** Get the produced APE / PCM byte count (0 if not ready or failed). */
uint32_t MAC_API mac_async_result_get_bytes(const mac_async_result_t* res);

#pragma endregion // highlevel_async

#pragma region highlevel_convert

/** Common options for the file-level convert APIs. All-zero is
 *  "use library defaults": NORMAL compression level, threads taken
 *  from `mac_high_level_get_threads`. */
typedef struct _mac_convert_options {
    /** Encode-side compression level. `MAC_ENCODE_LEVEL_FAST` (=0)
     *  selects the historical default (NORMAL). Ignored on decode. */
    mac_encode_levels_e level;
    /** Per-call worker count override; `0` falls back to
     *  `mac_high_level_get_threads`. */
    uint32_t max_threads;
    /** Reserved for future use (e.g. preserve tags from input WAV);
     *  must be `false`. */
    bool    reserved;
} mac_convert_options_t;

/**
 * Whole-file decode driver (sync). Reads the APE file at `pin`,
 * decodes every container frame in parallel (segment-split along
 * the seek table; each segment owns its own `pred_t` / range coder
 * / NN state), assembles the PCM in arrival order, and writes it as
 * an interleaved s16le WAV at `pout`.
 *
 * On any failure or cancellation `pout` is left untouched (atomic
 * temp + rename over the destination). `cancellable` polled between
 * segments yields worst-case ~1 segment of latency before abort.
 *
 * \param pin          path to the source `.ape`.
 * \param pout         destination `.wav` path; must be writable.
 * \param options      reserved for future tuning (NULL ok). Decode
 *                     doesn't read it today.
 * \param cancellable  optional cancellation flag.
 * \param[out] err     error descriptor on failure.
 */
bool MAC_API mac_decoder_convert(const char* pin, const char* pout,
                                 const mac_convert_options_t* options,
                                 mac_cancellable_t* cancellable,
                                 mac_error_t** err);

/**
 * Whole-file decode driver (async). Same internal pipeline as
 * `mac_decoder_convert`, non-blocking. On completion the supplied
 * `cb` is invoked on a worker thread; the caller then calls
 * `mac_decoder_convert_finish` from any thread to extract the PCM.
 *
 * \param pin          source `.ape` path.
 * \param options      reserved, NULL ok.
 * \param cancellable  optional cancellation flag.
 * \param cb           ready callback fired exactly once.
 * \param usd          user data forwarded to `cb`.
 */
void MAC_API mac_decoder_convert_async(const char* pin,
                                       const mac_convert_options_t* options,
                                       mac_cancellable_t* cancellable,
                                       pfn_mac_async_callback cb,
                                       void* usd);

/**
 * Extract the decoded PCM from a previously kicked-off async decode.
 * Blocks until the worker is finished. On success returns the
 * PCM byte count via `*bytes_out` and the format descriptor via
 * `*wfe_out` (both may be NULL), and the returned buffer is owned
 * by the caller (free with `mac_misc_free`). The decoder handle
 * pointed to by the `host` argument is released internally before
 * returning.
 *
 * On failure returns NULL and populates `*err`.
 */
int16_t* MAC_API mac_decoder_convert_finish(mac_decoder_t* dec, void* res,
                                            uint32_t* bytes_out,
                                            mac_wavefmt_t* wfe_out,
                                            mac_error_t** err);

#pragma endregion // highlevel_convert
#pragma endregion // highlevel



/* ========================================================================== */
/*                                APE Tag                                     */
/* ========================================================================== */
/**
 * \name APE tag (TAG) builder & parser
 *
 * The APE tag is a tag block stored at the end of the APE file
 * containing key/value metadata fields. cmac ships a minimal
 * read/write pair sufficient to round-trip the standard fields;
 * exotic cover art handling is best left to higher-level tools.
 */

/** Standard field name constants (case-insensitive ASCII). */
#define MAC_APE_TAG_TITLE               "Title"
#define MAC_APE_TAG_ARTIST              "Artist"
#define MAC_APE_TAG_ALBUM               "Album"
#define MAC_APE_TAG_ALBUM_ARTIST        "Album Artist"
#define MAC_APE_TAG_COMMENT             "Comment"
#define MAC_APE_TAG_YEAR                "Year"
#define MAC_APE_TAG_TRACK               "Track"
#define MAC_APE_TAG_DISC                "Disc"
#define MAC_APE_TAG_GENRE               "Genre"
#define MAC_APE_TAG_COVER_ART_FRONT     "Cover Art (front)"
#define MAC_APE_TAG_NOTES               "Notes"
#define MAC_APE_TAG_LYRICS              "Lyrics"
#define MAC_APE_TAG_COPYRIGHT           "Copyright"
#define MAC_APE_TAG_BUY_URL             "Buy URL"
#define MAC_APE_TAG_ARTIST_URL          "Artist URL"
#define MAC_APE_TAG_PUBLISHER_URL       "Publisher URL"
#define MAC_APE_TAG_FILE_URL            "File URL"
#define MAC_APE_TAG_COPYRIGHT_URL       "Copyright URL"
#define MAC_APE_TAG_TOOL_NAME           "Tool Name"
#define MAC_APE_TAG_TOOL_VERSION        "Tool Version"
#define MAC_APE_TAG_PEAK_LEVEL          "Peak Level"
#define MAC_APE_TAG_REPLAY_GAIN_RADIO   "Replay Gain (radio)"
#define MAC_APE_TAG_REPLAY_GAIN_ALBUM   "Replay Gain (album)"
#define MAC_APE_TAG_COMPOSER            "Composer"
#define MAC_APE_TAG_CONDUCTOR           "Conductor"
#define MAC_APE_TAG_ORCHESTRA           "Orchestra"
#define MAC_APE_TAG_KEYWORDS            "Keywords"
#define MAC_APE_TAG_RATING              "Rating"
#define MAC_APE_TAG_PUBLISHER           "Publisher"
#define MAC_APE_TAG_BPM                 "BPM"
#define MAC_APE_TAG_UNDEFINED           "Undefined"

/** Tag item flags. */
#define MAC_APE_TAG_FLAG_UTF8           (1u << 0)
#define MAC_APE_TAG_FLAG_BINARY         (1u << 1)

/** Decoded field view. The pointers reference storage inside the
 *  owning builder; they remain valid until the builder is destroyed
 *  or this field is removed/replaced. */
typedef struct {
    const char* name;
    uint32_t    name_size;
    const void* value;
    uint32_t    value_size;
    uint32_t    flags;                 /**< see MAC_APE_TAG_FLAG_* */
} mac_ape_tag_field_t;

/** Opaque tag builder. */
typedef struct mac_misc_tag_builder mac_misc_tag_builder_t;

/** Create a new (empty) tag builder. */
mac_misc_tag_builder_t* MAC_API mac_misc_tag_builder_new(void);

/** Destroy a tag builder. */
void MAC_API mac_misc_tag_builder_free(mac_misc_tag_builder_t* builder);

/**
 * Upsert a field by name. If the field already exists its value is
 * replaced. `value` may be `NULL` iff `value_size` is 0.
 */
bool MAC_API mac_misc_tag_builder_set_field(mac_misc_tag_builder_t* builder, const char* name, const void* value, uint32_t value_size, uint32_t flags);

/**
 * Remove a field by name. No-op when the field is absent.
 */
bool MAC_API mac_misc_tag_builder_remove_field(mac_misc_tag_builder_t* builder, const char* name);

/** Current number of fields. */
uint32_t MAC_API mac_misc_tag_builder_field_count(mac_misc_tag_builder_t* builder);

/**
 * Copy the field at `idx` into @p out. The pointer / value entries
 * inside @p out reference storage owned by the builder.
 */
bool MAC_API mac_misc_tag_builder_field_at(mac_misc_tag_builder_t* builder, uint32_t idx, mac_ape_tag_field_t* out);

/**
 * Append a tag block (fields + footer) onto `*output`, reallocating
 * `*output` to grow. The builder is freed on success — the caller
 * owns the resulting blob (release with `mac_misc_free`). On
 * failure the builder remains alive.
 *
 * If the builder has zero fields, `*output` is left untouched and
 * the builder is simply freed.
 */
bool MAC_API mac_misc_tag_builder_wrap_ape_and_free(mac_misc_tag_builder_t* builder, uint8_t** output, uint32_t* output_bytes);

/**
 * Parse an APE tag footer (the footer-at-end layout) into a new
 * builder. The caller releases the result with
 * `mac_misc_tag_builder_free`.
 *
 * \param tag_bytes  a tag blob (must end with the footer magic
 *                   "APETAGEX")
 * \param bytes      length of @p tag_bytes
 */
mac_misc_tag_builder_t* MAC_API mac_misc_tag_builder_parse(const uint8_t* tag_bytes, uint32_t bytes);
