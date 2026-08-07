#pragma once
#include "cmac.h"
#pragma region wave

bool mac_misc_wave_pcm_header_wrap(uint8_t** pcm, const mac_wavefmt_t* info, uint32_t* bytes, mac_error_t** err);
bool mac_misc_wave_adpcm_header_wrap(uint8_t** adpcm, const mac_wavefmt_t* info, uint16_t storage_block_align, uint16_t samples_per_block, uint64_t total_pcm_frames, uint32_t* bytes, mac_error_t** err);
#pragma endregion // wave
#pragma region codec
#pragma region codec_ring_buffer

typedef enum _codec_ring_node_state : uint_fast32_t {
    E_CODEC_RING_NODE_STATE_IDLE,
    E_CODEC_RING_NODE_STATE_USING
} codec_ring_node_state_e;

typedef struct _codec_ring_node {
    struct _codec_ring_node* next;
    _Atomic(codec_ring_node_state_e) state;
    uint8_t buff[];
} codec_ring_node_t;

typedef struct _codec_ring_buffer codec_ring_buffer_t;

void codec_ring_buffer_free(codec_ring_buffer_t* ring);
codec_ring_buffer_t* codec_ring_buffer_new(uint32_t size, uint32_t cnt);
void codec_ring_buffer_reset(codec_ring_buffer_t* ring, uint32_t size, uint32_t cnt);
#pragma region codec_ring_node
void codec_ring_buffer_free_node(codec_ring_buffer_t* ring, codec_ring_node_t* node);
codec_ring_node_t* codec_ring_buffer_get_node(codec_ring_buffer_t* ring);

#pragma endregion // codec_ring_node
#pragma endregion // codec_ring_buffer
#pragma region codec_container


#pragma endregion // codec_container
#pragma endregion // codec