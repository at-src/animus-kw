/* Direct3D shader model 1.x bytecode: parsed once, interpreted per vertex and per pixel. */
#ifndef ANIMUS_D3D_SHADER_H
#define ANIMUS_D3D_SHADER_H

#include <stdint.h>

#include "raster.h"

typedef struct ShOperand {
    int type, index;
    int swizzle[4];           /* source: component per lane */
    int modifier;             /* source modifier */
    int relative;             /* source: indexed by a0.x */
    int mask;                 /* destination write mask */
    int saturate, shift;      /* destination modifiers */
} ShOperand;

typedef struct ShInstr {
    int op;
    int coissue;
    int nsrc;
    ShOperand dst;
    ShOperand src[3];
    float def[4];             /* def */
} ShInstr;

typedef struct Shader {
    int pixel;                /* 0 vertex shader, 1 pixel shader */
    int major, minor;
    ShInstr *code;
    int count;
    float defs[96][4];        /* constants defined in the shader */
    uint8_t has_def[96];
    /* vertex shaders: the input declaration (register -> stream data) */
    struct { int stream, offset, type, reg; } inputs[16];
    int input_count;
    int stream_stride[16];
    float decl_consts[96][4];
    uint8_t has_decl_const[96];
    int unsupported;          /* an opcode the interpreter does not run */
    int unsupported_op;
    uint32_t serial;          /* unique per parsed shader */
    char *wgsl;               /* pixel shaders: the WGSL translation, made on first GPU use */
    int wgsl_state;           /* 0 not tried, 1 translated, 2 not translatable */
} Shader;

typedef struct VSOut {
    float pos[4];
    float d0[4], d1[4];
    float t[8][4];
    float fog, pts;
} VSOut;

/* Parses bytecode (ends with 0x0000FFFF). Returns NULL for malformed code. */
Shader *shader_parse(const uint32_t *tokens, int max_tokens, int pixel);
/* Reads a D3D8 vertex declaration into the shader (stream layout and constants). */
void shader_set_declaration(Shader *s, const uint32_t *decl, int max_tokens);
void shader_free(Shader *s);

void vs_run(const Shader *s, const float (*consts)[4], const float (*inputs)[4], VSOut *out);

/* Pixel shader context for the rasterizer hook. */
typedef struct PSContext {
    const Shader *shader;
    const float (*consts)[4];
} PSContext;
int ps_run(void *ctx, const RPixelIn *in, float out[4]);

/* The pixel shader as WGSL (ps_wgsl.c): a malloc'd `fn ps(v: VOut) -> vec4f`, or NULL when it
 * uses an instruction the translation lacks; then *failed_op names it. */
char *ps_to_wgsl(const Shader *sh, int *failed_op);

#endif
