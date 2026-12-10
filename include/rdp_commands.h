#ifndef RECOMP_RDP_COMMANDS_H
#define RECOMP_RDP_COMMANDS_H
#include <stdint.h>
#include <stddef.h>

/* Display-list opcode bytes. The RDP decodes the low six bits of each byte. */
#define RDP_CMD_NO_OP 0xc0u

#define RDP_CMD_TRI_FILL 0xc8u
#define RDP_CMD_TRI_FILL_Z 0xc9u
#define RDP_CMD_TRI_TEX 0xcau
#define RDP_CMD_TRI_TEX_Z 0xcbu
#define RDP_CMD_TRI_SHADE 0xccu
#define RDP_CMD_TRI_SHADE_Z 0xcdu
#define RDP_CMD_TRI_SHADE_TEX 0xceu
#define RDP_CMD_TRI_SHADE_TEX_Z 0xcfu

#define RDP_CMD_TEX_RECT 0xe4u
#define RDP_CMD_TEX_RECT_FLIP 0xe5u
#define RDP_CMD_LOAD_SYNC 0xe6u
#define RDP_CMD_PIPE_SYNC 0xe7u
#define RDP_CMD_TILE_SYNC 0xe8u
#define RDP_CMD_FULL_SYNC 0xe9u
#define RDP_CMD_SET_KEY_GB 0xeau
#define RDP_CMD_SET_KEY_R 0xebu
#define RDP_CMD_SET_CONVERT 0xecu
#define RDP_CMD_SET_SCISSOR 0xedu
#define RDP_CMD_SET_PRIM_DEPTH 0xeeu
#define RDP_CMD_SET_OTHER_MODES 0xefu
#define RDP_CMD_LOAD_TLUT 0xf0u
#define RDP_CMD_SET_TILE_SIZE 0xf2u
#define RDP_CMD_LOAD_BLOCK 0xf3u
#define RDP_CMD_LOAD_TILE 0xf4u
#define RDP_CMD_SET_TILE 0xf5u
#define RDP_CMD_FILL_RECT 0xf6u
#define RDP_CMD_SET_FILL_COLOR 0xf7u
#define RDP_CMD_SET_FOG_COLOR 0xf8u
#define RDP_CMD_SET_BLEND_COLOR 0xf9u
#define RDP_CMD_SET_PRIM_COLOR 0xfau
#define RDP_CMD_SET_ENV_COLOR 0xfbu
#define RDP_CMD_SET_COMBINE 0xfcu
#define RDP_CMD_SET_TEXTURE_IMAGE 0xfdu
#define RDP_CMD_SET_DEPTH_IMAGE 0xfeu
#define RDP_CMD_SET_COLOR_IMAGE 0xffu

static inline unsigned rdp_opcode(uint32_t first_word) {
    return (first_word >> 24) | 0xc0u;
}

static inline size_t rdp_packet_words(uint32_t first_word) {
    unsigned op = rdp_opcode(first_word);
    if (op >= RDP_CMD_TRI_FILL && op <= RDP_CMD_TRI_SHADE_TEX_Z) {
        static const unsigned lengths[] = {8, 12, 24, 28, 24, 28, 40, 44};
        return lengths[op - RDP_CMD_TRI_FILL];
    }
    return op == RDP_CMD_TEX_RECT || op == RDP_CMD_TEX_RECT_FLIP ? 4 : 2;
}
#endif
