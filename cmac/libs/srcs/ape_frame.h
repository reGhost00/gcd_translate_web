#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "cmac.h"

// MAC-compatible frame codec (version 3990, compression levels FAST/NORMAL/HIGH).
// PCM: 16-bit little-endian interleaved. Mono or stereo only.

#define MAC_LEVEL_FAST   1000
#define MAC_LEVEL_NORMAL 2000
#define MAC_LEVEL_HIGH   3000

uint32_t mac_frame_blocks_per_frame(uint16_t compression_level);

// Encode one frame of n_blocks samples. pcm is interleaved s16le, length n_blocks*ch*2.
// *out is mac_malloc'd; caller frees with mac_misc_free. Returns false on OOM.
bool mac_frame_encode(const int16_t* pcm, uint32_t n_blocks, uint16_t channels,
                      uint16_t compression_level, uint8_t** out, uint32_t* out_bytes);

// Decode one frame into interleaved s16le. out_pcm must hold n_blocks*ch samples.
bool mac_frame_decode(const uint8_t* data, uint32_t data_bytes, uint32_t n_blocks,
                      uint16_t channels, uint16_t compression_level, int16_t* out_pcm);

// Same as mac_frame_decode but the first n_skip_bytes of `data` are the
// cross-frame leftover bytes that the encoder's FixupFrame placed at the
// start of this frame. The bit-stream cursor skips past them before reading
// the stored CRC, special codes, and range-coded payload. Use this for any
// APE file whose seek_table offsets are not 4-byte aligned (third-party
// encoders; cmac's encoder is always aligned so this can be 0).
bool mac_frame_decode_skip(const uint8_t* data, uint32_t data_bytes,
                           uint32_t n_skip_bytes, uint32_t n_blocks,
                           uint16_t channels, uint16_t compression_level,
                           int16_t* out_pcm);

// Cross-frame leftover handling (MAC WriteFrame/FixupFrame/Finish).
typedef struct {
    uint32_t final_word;
    uint32_t final_bytes; // 0..3
} mac_frame_stream_t;

void mac_frame_stream_init(mac_frame_stream_t* s);
// Fixup in-place and report aligned write length into *write_bytes; leftover stored in s.
// buffer must have capacity for bytes+4. *bytes is logical frame size before fixup.
// After call: bytes that should enter MD5/file stream (multiple of 4) is *write_bytes;
// buffer[0..*write_bytes) holds that data.
bool mac_frame_stream_pack(mac_frame_stream_t* s, uint8_t* buffer, uint32_t frame_bytes, uint32_t* write_bytes);
// Final 4-byte word to append after last frame (always emit 4 bytes).
void mac_frame_stream_finish_word(mac_frame_stream_t* s, uint8_t out4[4]);
