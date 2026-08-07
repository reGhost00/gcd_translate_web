#pragma once
// Internal extras for codec / encoder / decoder. Public surface is cmac.h.
#include "cmac.h"
#include "cter.h"

#ifdef __cplusplus
extern "C" {
#endif

uint8_t* mac_misc_ape_barr_data(const c_byte_array_t* a);
uint32_t mac_misc_ape_barr_size(const c_byte_array_t* a);

#ifdef __cplusplus
}
#endif
