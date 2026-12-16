/* mz_sm2dec.h - clean-room C11 decoder for Direct3D 9 shader model 2 bytecode.
 *
 * This is a bridge-layer asset for the future Vulkan backend.  It decodes the
 * SM2 byte streams produced by mz_shadergen (which are byte-identical to
 * recomp-kit's d3d8_fixed.cpp output, verified by golden vectors) into the
 * structured instructions the GLSL generator (mz_sm2glsl) walks.  It has no
 * guest pointers, no x86.h, no runtime dependency; only <stdint.h>/<stddef.h>.
 *
 * The register/opcode numbering mirrors D3D9 / recomp-kit's d3d9_shader.h so
 * the port can be checked instruction-for-instruction against kit's decoder.
 * Current Linux CPU-raster behaviour is untouched: nothing calls this unless
 * a GPU backend is enabled.
 */
#ifndef MZ_SM2DEC_H
#define MZ_SM2DEC_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* D3DSHADER_ADDRESSMODE / register classes (D3DSHADER_PARAM_REGISTER_TYPE). */
enum {
    MZ_R_TEMP      = 0,
    MZ_R_INPUT     = 1,
    MZ_R_CONST     = 2,
    MZ_R_ADDR      = 3,
    MZ_R_RASTOUT   = 4, /* ps: TEXTURE */
    MZ_R_ATTROUT   = 5,
    MZ_R_TEXCRDOUT = 6,
    MZ_R_CONSTINT  = 7,
    MZ_R_COLOROUT  = 8,
    MZ_R_DEPTHOUT  = 9,
    MZ_R_SAMPLER   = 10,
    MZ_R_CONSTBOOL = 14,
    MZ_R_LOOP      = 15,
    MZ_R_MISC      = 17
};

/* Opcode values (low 16 bits of an instruction token).  Only the subset
 * Montezuma's fixed-function shaders emit needs translating, but the full
 * enumeration is included so decode stays faithful to the byte stream. */
enum {
    MZ_OP_NOP = 0, MZ_OP_MOV = 1, MZ_OP_ADD = 2, MZ_OP_SUB = 3, MZ_OP_MAD = 4,
    MZ_OP_MUL = 5, MZ_OP_RCP = 6, MZ_OP_RSQ = 7, MZ_OP_DP3 = 8, MZ_OP_DP4 = 9,
    MZ_OP_MIN = 10, MZ_OP_MAX = 11, MZ_OP_SLT = 12, MZ_OP_SGE = 13,
    MZ_OP_EXP = 14, MZ_OP_LOG = 15, MZ_OP_LIT = 16, MZ_OP_DST = 17,
    MZ_OP_LRP = 18, MZ_OP_FRC = 19, MZ_OP_M4X4 = 20, MZ_OP_M4X3 = 21,
    MZ_OP_M3X4 = 22, MZ_OP_M3X3 = 23, MZ_OP_M3X2 = 24,
    MZ_OP_LOOP = 27, MZ_OP_ENDLOOP = 29, MZ_OP_DCL = 31, MZ_OP_POW = 32,
    MZ_OP_CRS = 33, MZ_OP_SGN = 34, MZ_OP_ABS = 35, MZ_OP_NRM = 36,
    MZ_OP_SINCOS = 37, MZ_OP_REP = 38, MZ_OP_ENDREP = 39, MZ_OP_IF = 40,
    MZ_OP_IFC = 41, MZ_OP_ELSE = 42, MZ_OP_ENDIF = 43, MZ_OP_BREAK = 44,
    MZ_OP_BREAKC = 45, MZ_OP_MOVA = 46, MZ_OP_DEFB = 47, MZ_OP_DEFI = 48,
    MZ_OP_TEXCOORD = 64, MZ_OP_TEXKILL = 65, MZ_OP_TEX = 66,
    MZ_OP_TEXM3X2PAD = 71, MZ_OP_TEXM3X2TEX = 72, MZ_OP_TEXLDL = 95,
    MZ_OP_EXPP = 78, MZ_OP_LOGP = 79, MZ_OP_CND = 80, MZ_OP_DEF = 81,
    MZ_OP_TEXDP3 = 85, MZ_OP_CMP = 88, MZ_OP_DP2ADD = 90,
    MZ_OP_DSX = 91, MZ_OP_DSY = 92,
    MZ_OP_PHASE = 0xfffd, MZ_OP_COMMENT = 0xfffe, MZ_OP_END = 0xffff
};

#define MZ_SM2_MAX_INST   256
#define MZ_SM2_MAX_DCL    64
#define MZ_SM2_MAX_SAMPLER 16
#define MZ_SM2_MAX_DEF    256

typedef struct {
    uint32_t type, index, mask;
    int saturate;
    int shift;
} mz_sm2_dst_t;

typedef struct {
    uint32_t type, index, swz, mod;
    int rel;
    uint8_t rel_comp;
    int rel_loop;
} mz_sm2_src_t;

typedef struct {
    uint32_t op, ctrl, nsrc;
    int has_dst;
    mz_sm2_dst_t dst;
    mz_sm2_src_t src[4];
} mz_sm2_inst_t;

typedef struct {
    uint32_t usage, usage_index, type, index;
} mz_sm2_dcl_t;

typedef struct {
    uint32_t index, kind;      /* sampler register index, D3DSTT kind (2=2D) */
} mz_sm2_sampler_t;

typedef struct {
    uint32_t index;
    float v[4];
} mz_sm2_def_t;

typedef struct {
    int ok;
    int pixel;
    uint32_t major, minor;
    int relative;
    uint32_t max_const;

    mz_sm2_inst_t code[MZ_SM2_MAX_INST];
    uint32_t ncode;

    mz_sm2_dcl_t inputs[MZ_SM2_MAX_DCL];
    uint32_t ninputs;
    mz_sm2_dcl_t outputs[MZ_SM2_MAX_DCL];
    uint32_t noutputs;

    mz_sm2_sampler_t samplers[MZ_SM2_MAX_SAMPLER];
    uint32_t nsamplers;

    mz_sm2_def_t defs[MZ_SM2_MAX_DEF];
    uint32_t ndefs;

    const char *why;
} mz_sm2_program_t;

/* Decode `size` bytes of SM2 bytecode into `p`.  Returns 1 on success. */
int mz_sm2_decode(const uint8_t *code, size_t size, mz_sm2_program_t *p);

/* Structural extent of one instruction at token index `at` (0 = invalid).
 * Mirrors kit's instruction_words(); useful for bounds-checked walking. */
size_t mz_sm2_instruction_words(uint32_t version, uint32_t token);

/* Number of float constant registers the program declares (at least 1). */
uint32_t mz_sm2_constant_registers(const mz_sm2_program_t *p);

#ifdef __cplusplus
}
#endif
#endif /* MZ_SM2DEC_H */
