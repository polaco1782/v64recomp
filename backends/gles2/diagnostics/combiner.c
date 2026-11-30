#include "gles2/internal.h"
#include <stdio.h>

/* Isolate the texture terms of (A-B)*C+D. Material colors can tint a
 * texture in either factor, or add a color offset through B or D. Keep
 * scalar alpha/LOD selectors so the game still controls the layer mix. */
enum { MATERIAL_RGB = 1, TEXTURE_RGB = 2 };

static unsigned rgb_inputs(unsigned item, unsigned slot, unsigned previous) {
    if (item == 0)
        return previous;
    if (item == 1 || item == 2 || (slot == 2 && (item == 8 || item == 9)))
        return TEXTURE_RGB;
    if ((item >= 3 && item <= 5) || (slot == 0 && item == 7))
        return MATERIAL_RGB;
    return 0;
}

static const char *texture_rgb_source(unsigned item, unsigned slot, unsigned previous, bool factor,
                                      const char *operand) {
    if (rgb_inputs(item, slot, previous) == MATERIAL_RGB)
        return factor ? "vec3(1.0)" : "vec3(0.0)";
    return item == 0 ? "layers" : operand;
}

typedef struct BlendTerm {
    const char *name;
    unsigned inputs;
} BlendTerm;

/* Translate the very same selected operands used for GLSL. T0 and T1 in
 * the readout always refer to the physical samples, even in cycle two. */
static BlendTerm blend_term(const char *src, bool second, unsigned previous_rgb, unsigned previous_alpha) {
    static const char *const texels[] = {"T0", "T1", "T0.a", "T1.a"};

    static const struct {
        const char *shader, *label;
    } constants[] = {{"vec3(0.0)", "0"},
                     {"0.0", "0"},
                     {"vec3(1.0)", "1"},
                     {"1.0", "1"},
                     {"vec3(noise)", "noise"},
                     {"vec3(lod)", "LOD"},
                     {"lod", "LOD"},
                     {"prim.rgb", "prim"},
                     {"env.rgb", "env"},
                     {"shade.rgb", "shade"},
                     {"vec3(prim.a)", "prim.a"},
                     {"vec3(env.a)", "env.a"},
                     {"vec3(shade.a)", "shade.a"}};

    if (strstr(src, "combined")) {
        bool alpha = strstr(src, ".a") != NULL;
        return (BlendTerm){second ? (alpha ? "prev.a" : "prev") : "0", alpha ? previous_alpha : previous_rgb};
    }
    if (strstr(src, "t0.") || strstr(src, "t1.")) {
        unsigned unit = (strstr(src, "t1.") != NULL) ^ second;
        unsigned bit = unit + (strstr(src, ".a") ? 2 : 0);
        return (BlendTerm){texels[bit], 1u << bit};
    }
    for (size_t i = 0; i < sizeof(constants) / sizeof(*constants); i++)
        if (!strcmp(src, constants[i].shader))
            return (BlendTerm){constants[i].label, 0};
    return (BlendTerm){src, 0};
}

static unsigned describe_cycle(char *line, size_t size, BlendTerm a, BlendTerm b, BlendTerm c, BlendTerm d) {
    if (!strcmp(a.name, b.name) || !strcmp(c.name, "0")) {
        snprintf(line, size, "%s", d.name);
        return d.inputs;
    }
    if (!strcmp(b.name, d.name) && !strcmp(c.name, "1")) {
        snprintf(line, size, "%s", a.name);
        return a.inputs;
    }
    if (!strcmp(b.name, "0") && !strcmp(d.name, "0"))
        snprintf(line, size, "%s * %s", a.name, c.name);
    else if (!strcmp(b.name, d.name))
        snprintf(line, size, "mix(%s, %s, %s)", b.name, a.name, c.name);
    else
        snprintf(line, size, "(%s - %s) * %s + %s", a.name, b.name, c.name, d.name);
    return a.inputs | b.inputs | c.inputs | d.inputs;
}

static unsigned channel_equation(char *line, size_t size, const char *operands[4], bool second,
                                 DiagnosticCycle previous) {
    BlendTerm terms[4];
    for (unsigned i = 0; i < 4; i++)
        terms[i] = blend_term(operands[i], second, previous.rgb, previous.alpha);
    return describe_cycle(line, size, terms[0], terms[1], terms[2], terms[3]);
}

int recomp_gles2_diagnostic_cycle(char *fs, size_t size, Program *p, DiagnosticCycle *state, unsigned cycle,
                                  const unsigned selectors[4], const char *rgb[4], const char *alpha[4]) {
    if (p->cycle < 2) {
        char rgb_line[64], alpha_line[64];
        DiagnosticCycle previous = *state;
        bool second = p->cycle == 1 && cycle == 1;
        state->rgb = channel_equation(rgb_line, sizeof(rgb_line), rgb, second, previous);
        state->alpha = channel_equation(alpha_line, sizeof(alpha_line), alpha, second, previous);
        if (!second)
            p->compare_inputs = state->alpha;
        p->blend_inputs = state->rgb | state->alpha;
        size_t used = strlen(p->equation);
        snprintf(p->equation + used, sizeof(p->equation) - used, "%sC%u RGB = %s\nC%u A = %s", used ? "\n" : "",
                 (unsigned)second, rgb_line, (unsigned)second, alpha_line);
    }
    unsigned a = selectors[0], b = selectors[1], m = selectors[2], d = selectors[3], previous = state->layers;
    const char *offset = texture_rgb_source(d, 3, previous, false, rgb[3]);
    state->layers = rgb_inputs(d, 3, previous);
    if ((a == b && a < 6) || m == 6 || m >= 15)
        return snprintf(fs, size, "layers=%s;", offset);
    unsigned multiplier = rgb_inputs(m, 2, previous);
    state->layers |= rgb_inputs(a, 0, previous) | rgb_inputs(b, 1, previous) | multiplier;
    return snprintf(fs, size, "layers=clamp((%s-%s)*%s+%s,0.0,1.0);",
                    texture_rgb_source(a, 0, previous, (multiplier & TEXTURE_RGB) != 0, rgb[0]),
                    texture_rgb_source(b, 1, previous, false, rgb[1]), texture_rgb_source(m, 2, previous, true, rgb[2]),
                    offset);
}

int recomp_gles2_diagnostic_outputs(char *fs, size_t size, const Program *p) {
    // Single-tile draws have no inter-tile mix. Two-tile draws use the
    // texture terms from both cycles, including the second-cycle texel swap.
    // The equation preview uses the full combiner RGB, before fog and framebuffer blending.
    const char *texture_rgb = p->texture[0] && p->texture[1] ? "layers" : p->texture[0] ? "t0.rgb" : "t1.rgb";
    return snprintf(fs, size,
                    "vec3 result=%s;"
                    "if(inspection!=0){"
                    "float visible=(!inspectionBlend || ((hasTexture||inspectionColors) && combined.a>0.0))?1.0:0.0;"
                    "if(inspection==2){outputColor=vec4(combined.rgb,visible);"
                    "sceneDepth=vec4(inspectionColors?vec3(prim.a,shade.a,env.a):cycle0.rgb,visible);"
                    "colorMap=vec4(cycle0.a,combined.a,0.0,visible);return;}"
                    "if(inspectionColors){outputColor=vec4(prim.rgb,visible);sceneDepth=vec4(shade.rgb,visible);"
                    "colorMap=vec4(env.rgb,visible);}else{"
                    "outputColor=vec4((alphaTiles&1)!=0?vec3(t0.a):t0.rgb,visible);"
                    "sceneDepth=vec4((alphaTiles&2)!=0?vec3(t1.a):t1.rgb,visible);"
                    "colorMap=vec4(result,visible);}"
                    "textureBlend=vec4(vec3(ivec3(inspectionID,inspectionID>>8,inspectionID>>16)&255)/255.0,"
                    "visible);return;}"
                    "vec4 unusedCycle0;vec3 unusedLayers;"
                    "vec3 material=combine(vec4(1.0),vec4(1.0),noise,unusedCycle0,unusedLayers).rgb;"
                    "colorMap=vec4(material,combined.a);textureBlend=hasTexture?vec4(result,combined.a):vec4(0.0);",
                    texture_rgb);
}
