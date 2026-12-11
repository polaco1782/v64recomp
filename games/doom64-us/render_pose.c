#include "render_pose.h"
#include "doom_fov_config.h"
#include "game.h"
#include "game_config.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t address, subsector, x, y, z, angle;
} ActorPose;

typedef struct {
    uint32_t floor, ceiling;
} SectorPose;

typedef struct {
    uint32_t state, x, y;
} WeaponPose;

typedef struct {
    uint32_t address, value;
} SavedWord;

// P_Ticker owns both endpoints. While R_RenderPlayerView runs, save just
// the guest words that actually change, then return them to their endpoints.
static struct {
    ActorPose *actors;
    SectorPose *sectors;
    SavedWord *saved;
    size_t actor_capacity, sector_capacity, saved_capacity, actor_count, sector_count, saved_count;
    uint32_t sector_base, camera, view_z, recoil, camera_pitch;
    WeaponPose weapons[3];
} pose;

static void *reserve(void *data, size_t *capacity, size_t count, size_t size) {
    if (count > *capacity) {
        size_t next = *capacity ? 2 * *capacity : 64;
        if (count > next)
            next = count;
        data = realloc(data, next * size);
        recomp_game_require(data != NULL, "could not allocate Doom 64 render poses", 0);
        *capacity = next;
    }
    return data;
}

void doom64_pose_reset(void) {
    free(pose.actors);
    free(pose.sectors);
    free(pose.saved);
    memset(&pose, 0, sizeof(pose));
}

void doom64_pose_capture(Runtime *rt) {
    pose.sector_base = recomp_load32(rt, DOOM_DOOR_SECTORS);
    pose.sector_count = recomp_load32(rt, DOOM_DOOR_NUM_SECTORS);
    pose.sectors = reserve(pose.sectors, &pose.sector_capacity, pose.sector_count, sizeof(*pose.sectors));
    for (size_t i = 0; i < pose.sector_count; i++) {
        uint32_t sector = pose.sector_base + 0x78 * (uint32_t)i;
        pose.sectors[i] = (SectorPose){recomp_load32(rt, sector), recomp_load32(rt, sector + 4)};
    }
    pose.actor_count = 0;
    for (uint32_t mo = recomp_load32(rt, DOOM_60_MOBJ_HEAD + 0x1c); mo && mo != DOOM_60_MOBJ_HEAD;
         mo = recomp_load32(rt, mo + 0x1c)) {
        pose.actors = reserve(pose.actors, &pose.actor_capacity, pose.actor_count + 1, sizeof(*pose.actors));
        pose.actors[pose.actor_count++] = (ActorPose){mo,
                                                      recomp_load32(rt, mo + 0x0c),
                                                      recomp_load32(rt, mo),
                                                      recomp_load32(rt, mo + 4),
                                                      recomp_load32(rt, mo + 8),
                                                      recomp_load32(rt, mo + 0x38)};
    }
    pose.camera = recomp_load32(rt, DOOM_FOV_CAMERA);
    pose.camera_pitch = recomp_load32(rt, DOOM_60_CAMERA_PITCH);
    pose.view_z = recomp_load32(rt, DOOM_FOV_PLAYER + 0x14);
    pose.recoil = recomp_load32(rt, DOOM_FOV_PLAYER + 0x24);
    for (unsigned i = 0; i < 3; i++) {
        uint32_t psp = DOOM_FOV_PLAYER + 0xf8 + i * 0x14;
        pose.weapons[i] =
            (WeaponPose){recomp_load32(rt, psp), recomp_load32(rt, psp + 0xc), recomp_load32(rt, psp + 0x10)};
    }
}

static void forget_actor(uint32_t mo) {
    if (mo == pose.camera)
        pose.camera = 0;
    for (size_t i = 0; i < pose.actor_count; i++) {
        if (pose.actors[i].address == mo) {
            pose.actors[i].address = 0;
            break;
        }
    }
}

void doom64_pose_remove(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    // Z_Free may reuse an actor's address for a spawn in this same tick.
    forget_actor((uint32_t)mips_reg_a0(ctx));
    original(rt, ctx);
}

void doom64_pose_teleport(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    uint32_t mo = (uint32_t)mips_reg_a1(ctx);
    original(rt, ctx);
    if (mips_reg_v0(ctx))
        forget_actor(mo);
}

static void midpoint(Runtime *rt, uint32_t address, uint32_t before, bool angle) {
    uint32_t now = recomp_load32(rt, address);
    if (before == now)
        return;
    uint32_t mid =
        angle ? before + (int32_t)(now - before) / 2 : (uint32_t)(((int64_t)(int32_t)before + (int32_t)now) / 2);
    pose.saved = reserve(pose.saved, &pose.saved_capacity, pose.saved_count + 1, sizeof(*pose.saved));
    pose.saved[pose.saved_count++] = (SavedWord){address, now};
    recomp_store32(rt, address, mid);
}

void doom64_pose_apply(Runtime *rt) {
    if (!pose.sector_base || pose.sector_base != recomp_load32(rt, DOOM_DOOR_SECTORS))
        return;
    for (size_t i = 0; i < pose.sector_count; i++) {
        uint32_t sector = pose.sector_base + 0x78 * (uint32_t)i;
        midpoint(rt, sector, pose.sectors[i].floor, false);
        midpoint(rt, sector + 4, pose.sectors[i].ceiling, false);
    }
    uint32_t camera = recomp_load32(rt, DOOM_FOV_CAMERA);
    for (size_t i = 0; i < pose.actor_count; i++) {
        const ActorPose *a = &pose.actors[i];
        uint32_t mo = a->address;
        if (!mo)
            continue;
        // World sprites belong to their linked subsector. Snap a crossing
        // instead of drawing one through a wall from an obsolete BSP leaf.
        // The camera traverses the BSP from the actual interpolated x/y.
        if (mo == camera ? camera != pose.camera : a->subsector != recomp_load32(rt, mo + 0x0c))
            continue;
        midpoint(rt, mo, a->x, false);
        midpoint(rt, mo + 4, a->y, false);
        midpoint(rt, mo + 8, a->z, false);
        midpoint(rt, mo + 0x38, a->angle, true);
    }
    if (!camera || camera != pose.camera)
        return;
    if (camera != recomp_load32(rt, DOOM_FOV_PLAYER)) {
        midpoint(rt, DOOM_60_CAMERA_PITCH, pose.camera_pitch, true);
        return;
    }
    midpoint(rt, DOOM_FOV_PLAYER + 0x14, pose.view_z, false);
    midpoint(rt, DOOM_FOV_PLAYER + 0x24, pose.recoil, true);
    for (unsigned i = 0; i < 3; i++) {
        uint32_t psp = DOOM_FOV_PLAYER + 0xf8 + i * 0x14;
        if (pose.weapons[i].state && pose.weapons[i].state == recomp_load32(rt, psp)) {
            midpoint(rt, psp + 0xc, pose.weapons[i].x, false);
            midpoint(rt, psp + 0x10, pose.weapons[i].y, false);
        }
    }
}

void doom64_pose_restore(Runtime *rt) {
    while (pose.saved_count) {
        SavedWord word = pose.saved[--pose.saved_count];
        recomp_store32(rt, word.address, word.value);
    }
}
