/*
 * mz_shadergen.c - see mz_shadergen.h.
 *
 * Behaviour-for-behaviour C port of recomp-kit's fixed-function generator.
 * The emitted shader bytes are the same SM2 programs kit's D9Pipeline builds;
 * the decoder used for the self-check reproduces kit's instruction-word rules
 * for the opcode subset the generator emits.  No game data, no guest memory.
 */
#include "mz_shadergen.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* small emit helpers                                                   */
/* ------------------------------------------------------------------ */

static int fail(const char **why, const char *message) {
    if (why) *why = message;
    return 0;
}

static uint32_t reg(uint32_t type, uint32_t index) {
    return 0x80000000u | ((type & 7) << 28) | ((type & 24) << 8) | index;
}
static uint32_t dst(uint32_t type, uint32_t index, uint32_t mask, int sat) {
    return reg(type, index) | (mask << 16) | ((uint32_t)sat << 20);
}
static uint32_t src(uint32_t type, uint32_t index, uint32_t swizzle, uint32_t mod) {
    return reg(type, index) | (swizzle << 16) | (mod << 24);
}
static void word(uint8_t *code, uint32_t *len, uint32_t value) {
    for (int k = 0; k < 4; ++k) code[(*len)++] = (uint8_t)(value >> (8 * k));
}
static void emit(uint8_t *code, uint32_t *len, uint32_t op,
                 const uint32_t *args, uint32_t nargs) {
    word(code, len, op | (nargs << 24));
    for (uint32_t i = 0; i < nargs; ++i) word(code, len, args[i]);
}

/* ------------------------------------------------------------------ */
/* operand counts / instruction words, mirroring d3d9_shader.cpp        */
/* ------------------------------------------------------------------ */

static int operand_count(uint32_t op, uint32_t major, uint32_t minor, int pixel) {
    switch (op) {
    case MZ_OP_NOP: return 0;
    case MZ_OP_MOV:
    case MZ_OP_RCP:
    case 7:  /* RSQ */
    case 14: /* EXP */
    case 15: /* LOG */
    case 16: /* LIT */
    case 19: /* FRC */
    case 35: /* ABS */
    case 36: /* NRM */
    case 78: /* EXPP */
    case 79: /* LOGP */
    case 85: /* TEXDP3 */
        return 2;
    case MZ_OP_ADD:
    case MZ_OP_SUB:
    case MZ_OP_MUL:
    case MZ_OP_DP3:
    case MZ_OP_DP4:
    case 10: /* MIN */
    case 11: /* MAX */
    case 12: /* SLT */
    case 13: /* SGE */
    case 17: /* DST */
    case MZ_OP_M4X4:
    case 21: /* M4X3 */
    case 22: /* M3X4 */
    case 23: /* M3X3 */
    case 24: /* M3X2 */
    case 32: /* POW */
    case 33: /* CRS */
        return 3;
    case MZ_OP_MAD:
    case MZ_OP_LRP:
    case 34: /* SGN */
    case 80: /* CND */
    case 88: /* CMP */
    case 90: /* DP2ADD */
        return 4;
    case 37: /* SINCOS */
        return major >= 3 ? 2 : 4;
    case 64: /* TEXCOORD */
        return (pixel && major == 1 && minor == 4) ? 2 : 1;
    case 65: /* TEXKILL */
        return 1;
    case MZ_OP_TEX:
        if (major >= 2) return 3;
        return (major == 1 && minor == 4) ? 2 : 1;
    case MZ_OP_DCL: return 2;
    case MZ_OP_DEF:
    case 48: /* DEFI */
        return 5;
    case 47: /* DEFB */
        return 2;
    case 95: /* TEXLDL */
        return 3;
    case 38: /* REP */
    case 40: /* IF */
        return 1;
    case 41: /* IFC */
    case 45: /* BREAKC */
    case 27: /* LOOP */
        return 2;
    case 39: /* ENDREP */
    case 42: /* ELSE */
    case 43: /* ENDIF */
    case 44: /* BREAK */
    case 29: /* ENDLOOP */
        return 0;
    default: return -1;
    }
}

/* Structural validation only walks instruction boundaries; it does not decode
 * operands, so kit's has_destination()/full load() are not needed here. */

static uint32_t instruction_words(uint32_t version, uint32_t token) {
    uint32_t op = token & 0xffffu;
    if (op == MZ_OP_END || op == 0xfffd /* PHASE */) return 1;
    if (op == 0xfffe /* COMMENT */) return 1 + ((token >> 16) & 0x7fffu);
    uint32_t major = (version >> 8) & 255, minor = version & 255;
    int count = operand_count(op, major, minor, (version >> 16) == 0xffff);
    if (count < 0) return 0;
    uint32_t words = major >= 2 ? ((token >> 24) & 15) : (uint32_t)count;
    return words < (uint32_t)count ? 0 : words + 1;
}

static uint32_t read_word(const uint8_t *code, size_t at) {
    return (uint32_t)code[at] | ((uint32_t)code[at + 1] << 8) |
           ((uint32_t)code[at + 2] << 16) | ((uint32_t)code[at + 3] << 24);
}

int mz_sg_program_ok(const uint8_t *code, uint32_t len) {
    if (!code || len < 8 || (len & 3)) return 0;
    uint32_t version = read_word(code, 0);
    uint32_t hi = version >> 16;
    if (hi != 0xffff && hi != 0xfffe) return 0;
    uint32_t major = (version >> 8) & 255;
    if (!major || major > 3) return 0;
    uint32_t words = len / 4;
    for (uint32_t at = 1; at < words;) {
        uint32_t token = read_word(code, (size_t)at * 4);
        uint32_t count = instruction_words(version, token);
        if (!count || count > words - at) return 0;
        if ((token & 0xffffu) == MZ_OP_END) return 1;
        at += count;
    }
    return 0;
}

uint64_t mz_sg_code_key(const uint8_t *code, uint32_t len) {
    uint64_t h = 1469598103934665603ULL;
    for (uint32_t i = 0; i < len; ++i) {
        h ^= code[i];
        h *= 1099511628211ULL;
    }
    h ^= len;
    return h ? h : 1;
}

uint64_t mz_sg_program_key(const uint8_t *vs, uint32_t vs_len,
                           const uint8_t *ps, uint32_t ps_len) {
    uint64_t h = mz_sg_code_key(vs, vs_len);
    uint32_t i;
    h ^= 0xffu; h *= 1099511628211ULL;
    for (i = 0; i < 4; ++i) { h ^= (vs_len >> (8 * i)) & 0xffu; h *= 1099511628211ULL; }
    for (i = 0; i < ps_len; ++i) { h ^= ps[i]; h *= 1099511628211ULL; }
    for (i = 0; i < 4; ++i) { h ^= (ps_len >> (8 * i)) & 0xffu; h *= 1099511628211ULL; }
    return h ? h : 1;
}

/* ------------------------------------------------------------------ */
/* FVF -> vertex declaration, mirroring d3d8_program.cpp                 */
/* ------------------------------------------------------------------ */

static uint32_t type_bytes(uint32_t type) {
    static const uint32_t sizes[] = {4, 8, 12, 16, 4, 4, 4, 8};
    return type < sizeof(sizes) / sizeof(sizes[0]) ? sizes[type] : 0;
}

static void finish(mz_sg_layout_t *layout) {
    uint8_t *d = layout->declaration;
    uint32_t n = layout->declaration_len;
    for (uint32_t i = 0; i < layout->attr_count; ++i) {
        const mz_sg_attribute_t *a = &layout->attr[i];
        d[n++] = (uint8_t)a->stream;
        d[n++] = (uint8_t)(a->stream >> 8);
        d[n++] = (uint8_t)a->offset;
        d[n++] = (uint8_t)(a->offset >> 8);
        d[n++] = a->type;
        d[n++] = 0;
        d[n++] = a->usage;
        d[n++] = a->usage_index;
    }
    d[n++] = 0xff; d[n++] = 0; d[n++] = 0; d[n++] = 0;
    d[n++] = 17;   d[n++] = 0; d[n++] = 0; d[n++] = 0;
    layout->declaration_len = n;
}

static void add_attr(mz_sg_layout_t *r, uint8_t type, uint8_t usage,
                     uint8_t index, uint8_t reg) {
    mz_sg_attribute_t *a = &r->attr[r->attr_count++];
    a->stream = 0;
    a->offset = r->stride[0];
    a->type = type;
    a->usage = usage;
    a->usage_index = index;
    a->reg = reg;
    r->stride[0] += (uint16_t)type_bytes(type);
}

int mz_sg_fvf_layout(uint32_t fvf, mz_sg_layout_t *out, const char **why) {
    if (!out) return fail(why, "missing layout output");
    mz_sg_layout_t result;
    memset(&result, 0, sizeof result);
    if ((fvf & 0xe001) || ((fvf >> 8) & 15) > 8)
        return fail(why, "invalid FVF bits or texture coordinate count");
    uint32_t position = fvf & 14;
    if (position != 2 && position != 4)
        return fail(why, "blended FVF positions are not supported");
    int transformed = position == 4;
    result.transformed = transformed;
    add_attr(&result, transformed ? 3 : 2, 0, 0, 0); /* FLOAT4 for RHW, FLOAT3 otherwise */
    if (fvf & 0x10) { /* NORMAL */
        if (transformed) return fail(why, "a transformed FVF cannot contain normals");
        add_attr(&result, 2, 3, 0, 3);
    }
    if (fvf & 0x20) add_attr(&result, 0, 4, 0, 4);
    if (fvf & 0x40) add_attr(&result, 4, 10, 0, 5); /* DIFFUSE */
    if (fvf & 0x80) add_attr(&result, 4, 10, 1, 6); /* SPECULAR */
    uint32_t count = (fvf >> 8) & 15;
    static const uint8_t tex_types[] = {1, 2, 3, 0};
    for (uint32_t i = 0; i < count; ++i)
        add_attr(&result, tex_types[(fvf >> (16 + 2 * i)) & 3], 5, (uint8_t)i, (uint8_t)(7 + i));
    if (fvf & 0x1000) return fail(why, "LASTBETA_UBYTE4 requires blended positions");
    finish(&result);
    *out = result;
    return 1;
}

/* ------------------------------------------------------------------ */
/* fixed-function texture-stage helpers, mirroring d3d8_fixed.cpp       */
/* ------------------------------------------------------------------ */

static int needs_texture(const uint32_t *tss, int alpha) {
    uint32_t op = tss[alpha ? 4 : 1];
    if (op == 1) return 0;
    if (op == 13 || op == 15) return 1;
    uint32_t a = tss[alpha ? 5 : 2] & 15, b = tss[alpha ? 6 : 3] & 15;
    return (op != 3 && a == 2) || (op != 2 && op != 17 && b == 2) ||
           ((op == 25 || op == 26) && (tss[alpha ? 27 : 26] & 15) == 2);
}

static int argument(uint8_t *code, uint32_t *len, uint32_t value, uint32_t target) {
    uint32_t token;
    switch (value & 15) {
    case 0: token = src(MZ_R_INPUT, 0, 0xe4, 0); break;
    case 1: token = src(MZ_R_TEMP, 0, 0xe4, 0); break;
    case 2: token = src(MZ_R_TEMP, 2, 0xe4, 0); break;
    case 3: token = src(MZ_R_CONST, 0, 0xe4, 0); break;
    case 4: token = src(MZ_R_INPUT, 1, 0xe4, 0); break;
    case 5: token = src(MZ_R_TEMP, 1, 0xe4, 0); break;
    default: return 0;
    }
    if (value & ~0x3fu) return 0;
    if (value & 0x20) token = (token & ~0x00ff0000u) | 0x00ff0000u;
    if (value & 0x10) token |= 6u << 24;
    uint32_t args[2] = { dst(MZ_R_TEMP, target, 15, 0), token };
    emit(code, len, MZ_OP_MOV, args, 2);
    return 1;
}

static int combine(uint8_t *code, uint32_t *len, uint32_t op, uint32_t mask) {
    uint32_t result = dst(MZ_R_TEMP, 3, mask, 0);
    uint32_t a = src(MZ_R_TEMP, 4, 0xe4, 0), b = src(MZ_R_TEMP, 5, 0xe4, 0);
    uint32_t one = src(MZ_R_CONST, 1, 0xaa, 0), half = src(MZ_R_CONST, 1, 0x55, 0);
    uint32_t two = src(MZ_R_CONST, 1, 0xff, 0);
    uint32_t scratch = dst(MZ_R_TEMP, 7, 15, 0), tmp = src(MZ_R_TEMP, 7, 0xe4, 0);
    uint32_t args[4];
    switch (op) {
    case 1: return 1;
    case 2: case 17:
        args[0]=result; args[1]=a; emit(code,len,MZ_OP_MOV,args,2); break;
    case 3:
        args[0]=result; args[1]=b; emit(code,len,MZ_OP_MOV,args,2); break;
    case 4: case 5: case 6:
        args[0]=result; args[1]=a; args[2]=b; emit(code,len,MZ_OP_MUL,args,3);
        if (op != 4) {
            args[0]=result; args[1]=src(MZ_R_TEMP,3,0xe4,0);
            args[2]= op==5 ? two : src(MZ_R_CONST,2,0,0);
            emit(code,len,MZ_OP_MUL,args,3);
        }
        break;
    case 7: case 8: case 9:
        args[0]=result; args[1]=a; args[2]=b; emit(code,len,MZ_OP_ADD,args,3);
        if (op != 7) {
            args[0]=result; args[1]=src(MZ_R_TEMP,3,0xe4,0); args[2]=half;
            emit(code,len,MZ_OP_SUB,args,3);
        }
        if (op == 9) {
            args[0]=result; args[1]=src(MZ_R_TEMP,3,0xe4,0); args[2]=two;
            emit(code,len,MZ_OP_MUL,args,3);
        }
        break;
    case 10:
        args[0]=result; args[1]=a; args[2]=b; emit(code,len,MZ_OP_SUB,args,3); break;
    case 11:
        args[0]=scratch; args[1]=a; args[2]=b; emit(code,len,MZ_OP_MUL,args,3);
        args[0]=result; args[1]=a; args[2]=b; emit(code,len,MZ_OP_ADD,args,3);
        args[0]=result; args[1]=src(MZ_R_TEMP,3,0xe4,0); args[2]=tmp;
        emit(code,len,MZ_OP_SUB,args,3);
        break;
    case 12: case 13: case 14: case 16: {
        uint32_t alpha = op==12 ? src(MZ_R_INPUT,0,0xff,0)
                       : op==13 ? src(MZ_R_TEMP,2,0xff,0)
                       : op==14 ? src(MZ_R_CONST,0,0xff,0)
                                : src(MZ_R_TEMP,0,0xff,0);
        args[0]=result; args[1]=alpha; args[2]=a; args[3]=b;
        emit(code,len,MZ_OP_LRP,args,4);
        break;
    }
    case 15:
        args[0]=scratch; args[1]=one; args[2]=src(MZ_R_TEMP,2,0xff,0);
        emit(code,len,MZ_OP_SUB,args,3);
        args[0]=result; args[1]=b; args[2]=tmp; args[3]=a;
        emit(code,len,MZ_OP_MAD,args,4);
        break;
    case 18: case 19: case 20: case 21:
        if (mask == 8) return 0;
        if (op == 18) {
            args[0]=result; args[1]=src(MZ_R_TEMP,4,0xff,0); args[2]=b; args[3]=a;
            emit(code,len,MZ_OP_MAD,args,4);
        }
        if (op == 19) {
            args[0]=result; args[1]=a; args[2]=b; args[3]=src(MZ_R_TEMP,4,0xff,0);
            emit(code,len,MZ_OP_MAD,args,4);
        }
        if (op == 20) {
            args[0]=scratch; args[1]=one; args[2]=src(MZ_R_TEMP,4,0xff,0);
            emit(code,len,MZ_OP_SUB,args,3);
            args[0]=result; args[1]=tmp; args[2]=b; args[3]=a;
            emit(code,len,MZ_OP_MAD,args,4);
        }
        if (op == 21) {
            args[0]=scratch; args[1]=one; args[2]=a;
            emit(code,len,MZ_OP_SUB,args,3);
            args[0]=result; args[1]=tmp; args[2]=b; args[3]=src(MZ_R_TEMP,4,0xff,0);
            emit(code,len,MZ_OP_MAD,args,4);
        }
        break;
    case 24:
        args[0]=dst(MZ_R_TEMP,4,15,0); args[1]=a; args[2]=two;
        args[3]=src(MZ_R_CONST,1,0xaa,1);
        emit(code,len,MZ_OP_MAD,args,4);
        args[0]=dst(MZ_R_TEMP,5,15,0); args[1]=b; args[2]=two;
        args[3]=src(MZ_R_CONST,1,0xaa,1);
        emit(code,len,MZ_OP_MAD,args,4);
        args[0]=result; args[1]=src(MZ_R_TEMP,4,0xe4,0); args[2]=src(MZ_R_TEMP,5,0xe4,0);
        emit(code,len,MZ_OP_DP3,args,3);
        break;
    case 25:
        args[0]=result; args[1]=a; args[2]=b; args[3]=src(MZ_R_TEMP,6,0xe4,0);
        emit(code,len,MZ_OP_MAD,args,4);
        break;
    case 26:
        args[0]=result; args[1]=src(MZ_R_TEMP,6,0xe4,0); args[2]=a; args[3]=b;
        emit(code,len,MZ_OP_LRP,args,4);
        break;
    default: return 0;
    }
    return 1;
}

uint32_t mz_sg_texture_operation_caps(void) {
    uint32_t r = 0;
    for (uint32_t op = 1; op <= 26; ++op)
        if (op != 22 && op != 23) r |= 1u << (op - 1);
    return r;
}

static void dcl(uint8_t *code, uint32_t *len, uint32_t usage, uint32_t index,
                uint32_t type, uint32_t input) {
    uint32_t args[2] = { 0x80000000u | usage | (index << 16), dst(type, input, 15, 0) };
    emit(code, len, MZ_OP_DCL, args, 2);
}

int mz_sg_fixed_programs(const mz_sg_layout_t *layout, const mz_sg_state_t *state,
                         uint32_t width, uint32_t height,
                         mz_sg_programs_t *out, const char **why) {
    if (!out || !layout || !state || !layout->attr_count || !width || !height)
        return fail(why, "missing layout or render target");
    if (!layout->transformed && state->rs[137])
        return fail(why, "fixed-function lighting is not supported");
    if (state->rs[28])
        return fail(why, "fixed-function fog is not supported");

    mz_sg_programs_t result;
    memset(&result, 0, sizeof result);
    uint8_t *vs = result.vs; uint32_t vn = 0;
    uint8_t *ps = result.ps; uint32_t pn = 0;
    uint32_t args[5];

    word(vs, &vn, 0xfffe0200u);
    int colors[2] = {-1, -1}, coordinates[8];
    for (int i = 0; i < 8; ++i) coordinates[i] = -1;
    for (uint32_t i = 0; i < layout->attr_count; ++i) {
        const mz_sg_attribute_t *a = &layout->attr[i];
        dcl(vs, &vn, a->usage, a->usage_index, MZ_R_INPUT, a->reg);
        if (a->usage == 10 && a->usage_index < 2) colors[a->usage_index] = a->reg;
        if (a->usage == 5 && a->usage_index < 8) coordinates[a->usage_index] = a->reg;
    }
    if (layout->transformed) {
        float x = state->viewport_set ? (float)state->viewport[0] : 0;
        float y = state->viewport_set ? (float)state->viewport[1] : 0;
        float w = state->viewport_set ? (float)state->viewport[2] : (float)width;
        float h = state->viewport_set ? (float)state->viewport[3] : (float)height;
        if (w <= 0 || h <= 0) return fail(why, "empty fixed-function viewport");
        float *scale = result.vertex_constants[4];
        float *bias = result.vertex_constants[5];
        scale[0] = 2 / w; scale[1] = -2 / h; scale[2] = 1;
        bias[0] = -1 - x * scale[0]; bias[1] = 1 - y * scale[1];
        args[0] = dst(MZ_R_TEMP,0,8,0); args[1] = src(MZ_R_INPUT,0,0xff,0);
        emit(vs,&vn,MZ_OP_RCP,args,2);
        args[0] = dst(MZ_R_TEMP,0,7,0); args[1] = src(MZ_R_INPUT,0,0xe4,0);
        args[2] = src(MZ_R_CONST,4,0xe4,0); args[3] = src(MZ_R_CONST,5,0xe4,0);
        emit(vs,&vn,MZ_OP_MAD,args,4);
        args[0] = dst(MZ_R_RASTOUT,0,7,0); args[1] = src(MZ_R_TEMP,0,0xe4,0);
        args[2] = src(MZ_R_TEMP,0,0xff,0);
        emit(vs,&vn,MZ_OP_MUL,args,3);
        args[0] = dst(MZ_R_RASTOUT,0,8,0); args[1] = src(MZ_R_TEMP,0,0xff,0);
        emit(vs,&vn,MZ_OP_MOV,args,2);
    } else {
        float world_view[16] = {0}, combined[16] = {0};
        const float *world = state->transform[24];
        const float *view = state->transform[2];
        const float *projection = state->transform[3];
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
                for (int k = 0; k < 4; ++k)
                    world_view[4*r+c] += world[4*r+k] * view[4*k+c];
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
                for (int k = 0; k < 4; ++k)
                    combined[4*r+c] += world_view[4*r+k] * projection[4*k+c];
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
                result.vertex_constants[r][c] = combined[4*c+r];
        args[0]=dst(MZ_R_RASTOUT,0,15,0); args[1]=src(MZ_R_INPUT,0,0xe4,0);
        args[2]=src(MZ_R_CONST,0,0xe4,0);
        emit(vs,&vn,MZ_OP_M4X4,args,3);
    }
    args[0]=dst(MZ_R_CONST,6,15,0);
    args[1]=0x3f800000u; args[2]=0x3f800000u; args[3]=0x3f800000u; args[4]=0x3f800000u;
    emit(vs,&vn,MZ_OP_DEF,args,5);
    args[0]=dst(MZ_R_CONST,7,15,0); args[1]=0; args[2]=0; args[3]=0; args[4]=0;
    emit(vs,&vn,MZ_OP_DEF,args,5);
    for (uint32_t i = 0; i < 2; ++i) {
        args[0]=dst(MZ_R_ATTROUT,i,15,0);
        args[1]= colors[i]<0 ? src(MZ_R_CONST,6+i,0xe4,0) : src(MZ_R_INPUT,(uint32_t)colors[i],0xe4,0);
        emit(vs,&vn,MZ_OP_MOV,args,2);
    }
    for (uint32_t i = 0; i < 8; ++i) {
        uint32_t index = state->tss[i][11];
        if (index >= 8 || state->tss[i][24])
            return fail(why, "generated texture coordinates or transforms are not supported");
        args[0]=dst(MZ_R_TEXCRDOUT,i,15,0);
        args[1]= coordinates[index]<0 ? src(MZ_R_CONST,7,0xe4,0) : src(MZ_R_INPUT,(uint32_t)coordinates[index],0xe4,0);
        emit(vs,&vn,MZ_OP_MOV,args,2);
    }
    word(vs, &vn, MZ_OP_END);

    word(ps, &pn, 0xffff0200u);
    dcl(ps,&pn,10,0,MZ_R_INPUT,0);
    dcl(ps,&pn,10,1,MZ_R_INPUT,1);
    args[0]=dst(MZ_R_TEMP,0,15,0); args[1]=src(MZ_R_INPUT,0,0xe4,0);
    emit(ps,&pn,MZ_OP_MOV,args,2);
    args[0]=dst(MZ_R_TEMP,1,15,0); args[1]=src(MZ_R_CONST,1,0,0);
    emit(ps,&pn,MZ_OP_MOV,args,2);
    result.pixel_constants[0][0] = ((state->rs[60] >> 16) & 255) / 255.0f;
    result.pixel_constants[0][1] = ((state->rs[60] >> 8) & 255) / 255.0f;
    result.pixel_constants[0][2] = (state->rs[60] & 255) / 255.0f;
    result.pixel_constants[0][3] = (state->rs[60] >> 24) / 255.0f;
    static const float constants[] = {0, 0.5f, 1, 2};
    for (int i = 0; i < 4; ++i) result.pixel_constants[1][i] = constants[i];
    for (int i = 0; i < 4; ++i) result.pixel_constants[2][i] = 4.0f;
    int premodulate = 0;
    for (uint32_t stage = 0; stage < 8; ++stage) {
        const uint32_t *tss = state->tss[stage];
        if (tss[1] == 1 || tss[1] == 0) break;
        if (premodulate || needs_texture(tss,0) || needs_texture(tss,1)) {
            if (!state->sampler_tex[stage]) break;
            dcl(ps,&pn,5,stage,MZ_R_ADDR,stage);
            args[0]=0x90000000u; args[1]=dst(MZ_R_SAMPLER,stage,15,0);
            emit(ps,&pn,MZ_OP_DCL,args,2);
            args[0]=dst(MZ_R_TEMP,2,15,0); args[1]=src(MZ_R_ADDR,stage,0xe4,0);
            args[2]=src(MZ_R_SAMPLER,stage,0xe4,0);
            emit(ps,&pn,MZ_OP_TEX,args,3);
        }
        if (premodulate) {
            args[0]=dst(MZ_R_TEMP,0,15,0); args[1]=src(MZ_R_TEMP,0,0xe4,0);
            args[2]=src(MZ_R_TEMP,2,0xe4,0);
            emit(ps,&pn,MZ_OP_MUL,args,3);
        }
        args[0]=dst(MZ_R_TEMP,3,15,0); args[1]=src(MZ_R_TEMP,0,0xe4,0);
        emit(ps,&pn,MZ_OP_MOV,args,2);
        for (uint32_t channel = 0; channel < 2; ++channel) {
            uint32_t op = tss[channel ? 4 : 1];
            if (op == 1 || op == 0) continue;
            if (!argument(ps,&pn,tss[channel?5:2],4) ||
                !argument(ps,&pn,tss[channel?6:3],5) ||
                !argument(ps,&pn,tss[channel?27:26],6) ||
                !combine(ps,&pn,op,channel?8:7))
                return fail(why, "unsupported fixed-function texture operation or argument");
        }
        uint32_t result_arg = tss[28] ? tss[28] : 1;
        if (result_arg != 1 && result_arg != 5)
            return fail(why, "invalid texture result argument");
        args[0]=dst(MZ_R_TEMP,result_arg==5?1:0,15,1);
        args[1]=src(MZ_R_TEMP,3,0xe4,0);
        emit(ps,&pn,MZ_OP_MOV,args,2);
        premodulate = tss[1] == 17;
    }
    if (state->rs[29]) {
        args[0]=dst(MZ_R_TEMP,0,7,1); args[1]=src(MZ_R_TEMP,0,0xe4,0);
        args[2]=src(MZ_R_INPUT,1,0xe4,0);
        emit(ps,&pn,MZ_OP_ADD,args,3);
    }
    args[0]=dst(MZ_R_COLOROUT,0,15,0); args[1]=src(MZ_R_TEMP,0,0xe4,0);
    emit(ps,&pn,MZ_OP_MOV,args,2);
    word(ps, &pn, MZ_OP_END);

    if (!mz_sg_program_ok(vs, vn) || !mz_sg_program_ok(ps, pn))
        return fail(why, "generated fixed-function program did not decode");

    result.vs_len = vn;
    result.ps_len = pn;
    *out = result;
    return 1;
}
