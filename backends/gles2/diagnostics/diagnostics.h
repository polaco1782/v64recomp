#ifndef RECOMP_GLES2_DIAGNOSTICS_H
#define RECOMP_GLES2_DIAGNOSTICS_H

#include "rdp_gles2.h"
#include <SDL.h>
#include <SDL_opengles2.h>

struct Program;
struct Surface;

enum { COLOR_MAP, TEXTURE_BLEND, WIREFRAME, DIAGNOSTIC_TEXTURES };
enum { EQUATION_FINAL_RGB, EQUATION_CYCLE0_RGB, EQUATION_ALPHA, EQUATION_TEXTURES };

typedef enum {
    VIEW_FINAL,
    VIEW_OVERVIEW,
    VIEW_DUAL,
    VIEW_COLOR_MAP,
    VIEW_TEXTURE_BLEND,
    VIEW_WIREFRAME,
    VIEW_TEXEL0,
    VIEW_TEXEL1,
    VIEW_DUAL_RESULT,
    VIEW_EQUATION,
    VIEW_COLOR_COMBINER,
    VIEW_COUNT
} RenderView;

typedef struct DiagnosticViews {
    GLuint framebuffer, wire_framebuffer, texture[DIAGNOSTIC_TEXTURES], depth;
    GLuint inspect_fbo, samples[4], inspect_z, source_z;
    GLuint equation_fbo, equation_samples[EQUATION_TEXTURES], equation_z;
    uint64_t depth_epoch;
    bool clear_wire;
} DiagnosticViews;

void recomp_gles2_draw_wireframe(RecompRDPGles2 *, const struct Program *);
const char *recomp_gles2_cycle_view(RecompRDPGles2 *);
void recomp_gles2_draw_diagnostic_view(RecompRDPGles2 *, struct Surface *, GLuint target, int width, int height,
                                       bool fit);
void recomp_gles2_prepare_views(RecompRDPGles2 *);

typedef struct DiagnosticCycle {
    unsigned rgb, alpha, layers;
} DiagnosticCycle;

int recomp_gles2_diagnostic_cycle(char *, size_t, struct Program *, DiagnosticCycle *, unsigned cycle,
                                  const unsigned selectors[4], const char *rgb[4], const char *alpha[4]);
int recomp_gles2_diagnostic_outputs(char *, size_t, const struct Program *);
void recomp_gles2_draw_diagnostics(RecompRDPGles2 *, const struct Program *, unsigned inputs, bool keep_color,
                                   bool alpha_blend);
void recomp_gles2_clear_views(RecompRDPGles2 *, const GLfloat fill[4]);
unsigned recomp_gles2_inspection_inputs(const RecompRDPGles2 *, const struct Program *);
void recomp_gles2_prepare_inspection(RecompRDPGles2 *, unsigned inputs);
void recomp_gles2_destroy_inspection(RecompRDPGles2 *, DiagnosticViews *);
void recomp_gles2_inspection_material(RecompRDPGles2 *, const struct Program *, unsigned inputs, bool blended);
void recomp_gles2_inspect_batch(RecompRDPGles2 *, const struct Program *);
void recomp_gles2_blend_overlay(RecompRDPGles2 *, const struct Surface *, GLuint target, SDL_Rect panel,
                                RenderView view, const float *hover, GLuint scene);
void recomp_gles2_destroy_views(RecompRDPGles2 *, struct Surface *);
void recomp_gles2_destroy_diagnostics(RecompRDPGles2 *);
void recomp_gles2_destroy_wireframe(RecompRDPGles2 *);

#endif
