#include "frame_interpolation.h"
#include "rdp_commands.h"
#include <math.h>
#include <stdlib.h>

/* The matrix operands and their fixed-point layout are part of Fast3D.
 * Let the game's compiled RSP do its own transform, lighting, clipping and
 * RDP edge setup at the intermediate pose, including newly visible triangles. */
enum { MAX_MATRICES = 256, MAX_VERTEX_LOADS = 1024, MAX_LIST_DEPTH = 16 };

enum { FAST3D_SLOTS = 16, F3DEX_SLOTS = 32, F3DLP_REJ_SLOTS = 80, F3DEX_MAX_LOAD = 32 };

/* The host has already authenticated the code and data for this profile
 * entry. First-generation F3DEX variants share a command encoding, but
 * differ in how many vertex cache slots they address. */
static unsigned vertex_cache_slots(const char *name) {
    if (!strcmp(name, "Fast3D 2.0H") || !strcmp(name, "Fast3D 2.0D"))
        return FAST3D_SLOTS;
    const char *version;
    unsigned slots = F3DEX_SLOTS;
    if (!strncmp(name, "F3DEX ", 6))
        version = name + 6;
    else if (!strncmp(name, "F3DEX.NoN ", 10))
        version = name + 10;
    else if (!strncmp(name, "F3DLP.Rej ", 10)) {
        version = name + 10;
        slots = F3DLP_REJ_SLOTS;
    } else
        return 0;
    if (strlen(version) == 4 && version[0] == '1' && version[1] == '.' && version[2] >= '0' && version[2] <= '9' &&
        version[3] >= '0' && version[3] <= '9')
        return slots;
    return 0;
}

typedef struct MatrixLoad {
    uint32_t address, command, site;
    uint32_t first_texture, first_vertex_command;
    int32_t elements[16];
} MatrixLoad;

typedef struct VertexLoad {
    uint32_t address, command, texture;
    unsigned count;
    uint8_t vertices[F3DEX_MAX_LOAD * 16]; /* The DMA limit is independent of the vertex cache size. */
} VertexLoad;

typedef struct MatrixFrame {
    MatrixLoad loads[MAX_MATRICES];
    VertexLoad vertices[MAX_VERTEX_LOADS];
    unsigned count, vertex_count;
    bool draws_triangles;
    uint32_t list;
    const RecompGraphicsMicrocode *ucode;
} MatrixFrame;

typedef struct TaskHistory {
    MatrixFrame frames[2];
} TaskHistory;

struct Fast3DHistory {
    TaskHistory *tasks[RECOMP_MAX_FRAME_TASKS];
    unsigned current;
    bool shared_view;
    uint8_t *ram;
};

static unsigned view_prefix(const MatrixFrame *frame) {
    unsigned projection = frame->count && frame->loads[0].command == 0x01030040;
    return projection < frame->count && frame->loads[projection].command == 0x01020040 ? projection + 1 : 0;
}

static bool same_view(const MatrixFrame *a, const MatrixFrame *b) {
    unsigned n = view_prefix(a);
    if (!n || n != view_prefix(b))
        return false;
    for (unsigned i = 0; i < n; i++)
        if (memcmp(a->loads[i].elements, b->loads[i].elements, sizeof(a->loads[i].elements)))
            return false;
    return true;
}

/* Split-screen and secondary views keep their own pass history. */
static bool shared_view(const Fast3DHistory *history, unsigned passes) {
    if (passes < 2 || passes > RECOMP_MAX_FRAME_TASKS || !history->tasks[0])
        return false;
    const MatrixFrame *first = &history->tasks[0]->frames[history->current];
    for (unsigned i = 1; i < passes; i++)
        if (!history->tasks[i] || !same_view(first, &history->tasks[i]->frames[history->current]))
            return false;
    return true;
}

/* Bound the walk independently of the RSP. Decline control flow or matrix
 * modifications the observer cannot follow, before changing any draw state. */
static bool read_transforms(MatrixFrame *f, unsigned slots, const uint8_t *ram, size_t size, uint32_t pc) {
    uint32_t segments[16] = {0}, returns[MAX_LIST_DEPTH];
    uint32_t texture = 0;
    unsigned depth = 0;
    MatrixLoad *model = NULL;
    f->list = pc;
    f->count = 0;
    f->vertex_count = 0;
    f->draws_triangles = false;
    for (unsigned i = 0; i < 65536 && !(pc & 7) && (uint64_t)pc + 8 <= size; i++) {
        uint32_t w0 = recomp_ram_load32(ram, pc), w1 = recomp_ram_load32(ram, pc + 4);
        unsigned op = w0 >> 24, param = (w0 >> 16) & 255;
        uint32_t address = (segments[(w1 >> 24) & 15] + (w1 & 0xffffff)) & 0xfffff8;
        pc += 8;
        switch (op) {
            case 0x01: { /* G_MTX */
                if ((w0 & 0xffff) != 64 || param > 7 || address + 64 > size || f->count == MAX_MATRICES)
                    return false;
                MatrixLoad *load = &f->loads[f->count++];
                load->address = address;
                load->command = w0;
                load->site = pc - 8;
                load->first_vertex_command = 0;
                model = param & 1 ? NULL : load;
                for (unsigned k = 0; k < 16; k++) {
                    uint32_t hi = recomp_ram_load16(ram, address + k * 2);
                    load->elements[k] = (int32_t)((hi << 16) | recomp_ram_load16(ram, address + 32 + k * 2));
                }
                break;
            }
            case 0x06: /* G_DL */
                if (!param) {
                    if (depth == MAX_LIST_DEPTH)
                        return false;
                    returns[depth++] = pc;
                } else if (param != 1)
                    return false;
                pc = address;
                break;
            case 0x04: { /* G_VTX */
                unsigned count;
                if (slots != FAST3D_SLOTS) {
                    count = (w0 >> 10) & 63;
                    if (!count || count > F3DEX_MAX_LOAD || (param & 1) || param / 2 + count > slots ||
                        (w0 & 1023) != count * 16 - 1)
                        return false;
                } else {
                    count = (param >> 4) + 1;
                    if (count + (param & 15) > slots || (w0 & 0xffff) != count * 16)
                        return false;
                }
                if (address + count * 16 > size || f->vertex_count == MAX_VERTEX_LOADS)
                    return false;
                VertexLoad *v = &f->vertices[f->vertex_count++];
                v->address = address;
                v->command = w0;
                v->count = count;
                v->texture = texture;
                if (model) {
                    model->first_texture = texture;
                    model->first_vertex_command = w0;
                    model = NULL;
                }
                memcpy(v->vertices, ram + address, count * 16);
                break;
            }
            case 0xfd: /* G_SETTIMG */
                texture = address;
                break;
            case 0xbf: /* G_TRI1 */
            case 0xb1: /* F3DEX G_TRI2 */
            case 0xb5: /* G_QUAD / G_LINE3D */
                f->draws_triangles = true;
                break;
            case 0xbd: /* G_POPMTX */
                model = NULL;
                break;
            case 0xb8: /* G_ENDDL */
                if (!depth)
                    return f->count != 0;
                pc = returns[--depth];
                break;
            case 0xbc: /* G_MOVEWORD */
                if ((w0 & 255) == 0)
                    return false; /* G_MW_MATRIX replaces part of the combined transform. */
                if ((w0 & 255) == 6)
                    segments[(w0 >> 10) & 15] = w1;
                break;
            case 0x03: /* G_MOVEMEM */
                if (param >= 0x98)
                    return false; /* Force-matrix loads bypass G_MTX. */
                break;
            case 0xbe: /* G_CULLDL conditionally returns to the caller. */
            case 0xb0: /* F3DEX G_BRANCH_Z conditionally jumps to a different list. */
            case 0xaf: /* G_LOAD_UCODE */
                return false;
        }
    }
    return false;
}

static bool same_operand(uint32_t a, uint32_t b, uint32_t list_a, uint32_t list_b) {
    /* Games commonly rotate a pool containing both the list and its operands. */
    return a == b || a - list_a == b - list_b;
}

/* Quake submits an object's world transform followed immediately by its
 * mesh-local transform. Both the matrix arena and the display list rotate.
 * Identify that pair by the mesh it draws, even when other objects enter or
 * leave the pass. Ambiguous pairs must not mix a new object with an old view. */
static bool model_pair(const MatrixFrame *f, unsigned j) {
    return j + 1 < f->count && f->loads[j].command == 0x01040040 && f->loads[j + 1].command == 0x01000040 &&
           f->loads[j + 1].site == f->loads[j].site + 8 && f->loads[j + 1].first_vertex_command;
}

static const MatrixLoad *previous_model(const MatrixFrame *previous, const MatrixLoad *mesh) {
    const MatrixLoad *match = NULL;
    for (unsigned j = 0; j + 1 < previous->count; j++) {
        const MatrixLoad *old = &previous->loads[j + 1];
        if (model_pair(previous, j) && old->first_texture == mesh->first_texture &&
            old->first_vertex_command == mesh->first_vertex_command &&
            !memcmp(old->elements, mesh->elements, sizeof(old->elements))) {
            if (match)
                return NULL;
            match = &previous->loads[j];
        }
    }
    return match;
}

static bool match_matrices(const MatrixFrame *current, const MatrixFrame *previous, bool split, unsigned shared_prefix,
                           const MatrixLoad *matches[MAX_MATRICES], bool *moved) {
    if (!previous->count)
        return false;
    unsigned next_base = 0;
    bool matched = false;
    for (unsigned j = 0; j < current->count; j++) {
        const MatrixLoad *m = &current->loads[j], *n = NULL;
        bool pushed = (m->command & 0x40000) != 0;
        bool paired = split && model_pair(current, j);
        if (paired) {
            n = previous_model(previous, &current->loads[j + 1]);
            if (!n)
                return false;
        } else if (pushed) {
            /* An object can enter or leave the draw list independently of the
             * camera. Keep its current local transform when identity is unclear. */
            for (unsigned p = 0; p < previous->count; p++) {
                const MatrixLoad *candidate = &previous->loads[p];
                if (candidate->command == m->command &&
                    same_operand(m->address, candidate->address, current->list, previous->list)) {
                    n = candidate;
                    break;
                }
            }
        } else {
            while (next_base < previous->count && (previous->loads[next_base].command & 0x40000))
                next_base++;
            if (next_base == previous->count)
                return false;
            n = &previous->loads[next_base++];
            /* View matrices can alternate in a pool separate from the display
             * list. Match the same load instruction in the same base sequence. */
            bool same_load = (j < shared_prefix && n == &previous->loads[j]) ||
                             same_operand(m->site, n->site, current->list, previous->list) ||
                             same_operand(m->address, n->address, current->list, previous->list);
            if (split && j && model_pair(current, j - 1))
                same_load = n == matches[j - 1] + 1;
            if (m->command != n->command || !same_load)
                return false;
        }
        matches[j] = n;
        if (!n)
            continue;
        bool changed = false;
        for (unsigned k = 0; k < 16; k++) {
            double delta = fabs((double)m->elements[k] - n->elements[k]);
            if (delta > (k < 12 ? 0.5 : 1024) * 65536) {
                if (!pushed || paired)
                    return false;
                matches[j] = NULL;
                break;
            }
            changed |= delta != 0;
        }
        if (matches[j]) {
            matched = true;
            *moved |= changed;
        }
    }
    while (next_base < previous->count && (previous->loads[next_base].command & 0x40000))
        next_base++;
    return matched && next_base == previous->count;
}

/* Some actors move through vertex updates under a fixed model matrix.
 * Only blend a batch with identical vertex attributes and one small, rigid
 * displacement. A recycled allocation or a changed mesh keeps its new pose. */
static bool vertex_translation(const VertexLoad *a, const VertexLoad *b, int delta[3]) {
    if (a->count < 3 || a->command != b->command || a->texture != b->texture)
        return false;
    for (unsigned i = 0; i < a->count; i++) {
        unsigned base = i * 16;
        if (recomp_ram_load16(a->vertices, base + 6) != recomp_ram_load16(b->vertices, base + 6) ||
            memcmp(a->vertices + base + 8, b->vertices + base + 8, 8))
            return false;
        for (unsigned k = 0; k < 3; k++) {
            int d = (int16_t)recomp_ram_load16(b->vertices, base + 2 * k) -
                    (int16_t)recomp_ram_load16(a->vertices, base + 2 * k);
            if (abs(d) > 64 || (i && d != delta[k]))
                return false;
            delta[k] = d;
        }
    }
    return delta[0] || delta[1] || delta[2];
}

RecompRdpMidpoint recomp_prepare_midpoint(Fast3DHistory **history, Runtime *rt, unsigned previous_passes,
                                          const RecompGraphicsMicrocode *ucode, const uint32_t task[16],
                                          RecompRdpReplayTask replay, void *context, unsigned pass, bool *compatible) {
    RecompRdpMidpoint frame = {0};
    *compatible = false;
    if (pass >= RECOMP_MAX_FRAME_TASKS)
        return frame;
    unsigned slots = vertex_cache_slots(ucode->name);
    if (!pass && *history) {
        (*history)->shared_view = shared_view(*history, previous_passes);
        (*history)->current ^= 1;
    }
    if (!slots) {
        if (*history && (*history)->tasks[pass])
            (*history)->tasks[pass]->frames[(*history)->current].count = 0;
        return frame;
    }
    if (!*history) {
        *history = calloc(1, sizeof(**history));
        if (!*history)
            recomp_fail("Fast3D interpolation allocation failed", 0);
    }
    TaskHistory *h = (*history)->tasks[pass];
    if (!h) {
        h = calloc(1, sizeof(*h));
        if (!h)
            recomp_fail("Fast3D task history allocation failed", 0);
        (*history)->tasks[pass] = h;
    }
    unsigned bank = (*history)->current;
    MatrixFrame *current = &h->frames[bank];
    current->ucode = ucode;
    size_t size = rt->rdram_size;
    if (!read_transforms(current, slots, rt->rdram, size, task[12])) {
        current->count = 0;
        return frame;
    }
    frame.matrix_task = true;
    if (!previous_passes || previous_passes > RECOMP_MAX_FRAME_TASKS)
        return frame;
    /* Quake emits sync-only and HUD batches with camera loads but no mesh.
     * These packets need neither a corresponding old pass nor an RSP replay. */
    if (!current->vertex_count && !current->draws_triangles) {
        *compatible = true;
        return frame;
    }
    bool moved = false;
    const MatrixLoad *matches[MAX_MATRICES];
    const MatrixFrame *previous = NULL;
    bool same_pass = false;
    /* World visibility can redistribute batches between tasks. Prefer the
     * same pass, then look for its transform sequence in the last full frame. */
    unsigned shared_prefix =
        (*history)->shared_view && same_view(current, &(*history)->tasks[0]->frames[bank]) ? view_prefix(current) : 0;
    for (unsigned i = 0; i < previous_passes; i++) {
        unsigned index = (pass + i) % previous_passes;
        if (index != pass && !shared_prefix)
            break;
        const TaskHistory *candidate = (*history)->tasks[index];
        if (candidate && candidate->frames[bank ^ 1].ucode == ucode) {
            moved = false;
            if (match_matrices(current, &candidate->frames[bank ^ 1], previous_passes > 1 || pass > 0, shared_prefix,
                               matches, &moved)) {
                previous = &candidate->frames[bank ^ 1];
                same_pass = index == pass;
                break;
            }
        }
    }
    if (!previous)
        return frame;
    int shifts[MAX_VERTEX_LOADS][3];
    bool translate[MAX_VERTEX_LOADS];
    for (unsigned j = 0; j < current->vertex_count; j++) {
        const VertexLoad *a = &current->vertices[j], *b = &previous->vertices[j];
        translate[j] = same_pass && current->vertex_count == previous->vertex_count &&
                       same_operand(a->address, b->address, current->list, previous->list) &&
                       vertex_translation(a, b, shifts[j]);
        moved |= translate[j];
    }
    *compatible = true;
    if (!moved)
        return frame;
    if (!(*history)->ram) {
        (*history)->ram = malloc(size);
        if (!(*history)->ram)
            recomp_fail("Fast3D presentation RAM allocation failed", 0);
    }
    uint8_t *ram = (*history)->ram;
    memcpy(ram, rt->rdram, size);
    for (unsigned j = 0; j < current->vertex_count; j++) {
        if (!translate[j])
            continue;
        const VertexLoad *v = &current->vertices[j];
        for (unsigned i = 0; i < v->count; i++)
            for (unsigned k = 0; k < 3; k++) {
                unsigned offset = i * 16 + 2 * k;
                int value = (int16_t)recomp_ram_load16(v->vertices, offset) + shifts[j][k] / 2;
                recomp_ram_store16(ram, v->address + offset, (uint16_t)value);
            }
    }
    for (unsigned j = 0; j < current->count; j++) {
        const MatrixLoad *m = &current->loads[j], *n = matches[j];
        if (!n)
            continue;
        for (unsigned k = 0; k < 16; k++) {
            uint32_t mid = (uint32_t)(((int64_t)m->elements[k] + n->elements[k]) / 2);
            recomp_ram_store16(ram, m->address + k * 2, (uint16_t)(mid >> 16));
            recomp_ram_store16(ram, m->address + 32 + k * 2, (uint16_t)mid);
        }
    }
    frame.words = replay(context, ram, &frame.count);
    *compatible = frame.words != NULL;
    return frame;
}

void recomp_destroy_midpoint_history(Fast3DHistory *h) {
    if (h) {
        for (unsigned i = 0; i < RECOMP_MAX_FRAME_TASKS; i++)
            free(h->tasks[i]);
        free(h->ram);
        free(h);
    }
}

static bool triangle_word(uint32_t w0) {
    unsigned op = (w0 >> 24) & 63;
    return op >= (RDP_CMD_TRI_FILL & 63) && op <= (RDP_CMD_TRI_SHADE_TEX_Z & 63);
}

/* Visibility may change the number of triangles between state commands. All
 * other commands, including textured rectangles and texture loads, must agree
 * byte-for-byte before we can share the native material state and textures. */
bool recomp_midpoint_same_state(const uint32_t *a, size_t na, const uint32_t *b, size_t nb) {
    size_t ia = 0, ib = 0;
    for (;;) {
        while (ia < na && triangle_word(a[ia]))
            ia += rdp_packet_words(a[ia]);
        while (ib < nb && triangle_word(b[ib]))
            ib += rdp_packet_words(b[ib]);
        if (ia >= na || ib >= nb)
            break;
        size_t length = rdp_packet_words(a[ia]);
        if (length > na - ia || length > nb - ib || memcmp(a + ia, b + ib, length * sizeof(*a)))
            return false;
        ia += length;
        ib += length;
    }
    return ia == na && ib == nb;
}

bool recomp_midpoint_draw_state(const uint32_t *a, size_t na, const uint32_t *b, size_t nb) {
    return na >= 2 && rdp_opcode(a[na - 2]) == RDP_CMD_FULL_SYNC && (na != nb || memcmp(a, b, na * sizeof(*a))) &&
           recomp_midpoint_same_state(a, na, b, nb);
}

/* Multiple 3D render targets in one task cannot be represented by a single scanout. */
uint32_t recomp_frame_color_target(const uint32_t *words, size_t count) {
    uint32_t color = UINT32_MAX, triangles = UINT32_MAX;
    for (size_t i = 0; i < count;) {
        unsigned op = rdp_opcode(words[i]);
        size_t n = rdp_packet_words(words[i]);
        if (n > count - i)
            return UINT32_MAX;
        if (op == RDP_CMD_SET_COLOR_IMAGE)
            color = words[i + 1] & 0xffffff;
        if (triangle_word(words[i])) {
            if (color == UINT32_MAX || (triangles != UINT32_MAX && triangles != color))
                return UINT32_MAX;
            triangles = color;
        }
        if (i + n == count && op == RDP_CMD_FULL_SYNC)
            return triangles == UINT32_MAX || triangles == color ? color : UINT32_MAX;
        i += n;
    }
    return UINT32_MAX;
}
