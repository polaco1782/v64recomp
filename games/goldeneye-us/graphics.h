#pragma once
#include "renderer.h"

#ifdef __cplusplus
extern "C" {
#endif

size_t goldeneye_rdp_half(const uint8_t *ram, size_t ram_size, uint32_t physical, bool perspective,
                          RecompRdpTriangleMesh *mesh);

#ifdef __cplusplus
}
#endif
