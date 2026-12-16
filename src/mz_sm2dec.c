/* mz_sm2dec.c - see mz_sm2dec.h.  Clean-room C11 port of recomp-kit's
 * dx/d3d9_shader.cpp decoder.  Logic mirrors kit line for line so decoded
 * instructions can be checked against golden_inst.txt. */
#include "mz_sm2dec.h"

#include <string.h>

/* Operand counts for SM 1.x, which carries no instruction length.  The first
 * operand is the destination for every op that has one.  -1 = unsupported. */
static int operand_count(uint32_t op, uint32_t major, uint32_t minor, int pixel) {
    switch (op) {
    case MZ_OP_NOP: return 0;
    case MZ_OP_MOV: case MZ_OP_MOVA: case MZ_OP_RCP: case MZ_OP_RSQ:
    case MZ_OP_EXP: case MZ_OP_LOG: case MZ_OP_LIT: case MZ_OP_FRC:
    case MZ_OP_ABS: case MZ_OP_NRM: case MZ_OP_EXPP: case MZ_OP_LOGP:
    case MZ_OP_TEXM3X2PAD: case MZ_OP_TEXM3X2TEX: case MZ_OP_TEXDP3:
        return 2;
    case MZ_OP_DSX: case MZ_OP_DSY:
        return (major >= 2 && pixel) ? 2 : -1;
    case MZ_OP_ADD: case MZ_OP_SUB: case MZ_OP_MUL: case MZ_OP_DP3:
    case MZ_OP_DP4: case MZ_OP_MIN: case MZ_OP_MAX: case MZ_OP_SLT:
    case MZ_OP_SGE: case MZ_OP_DST: case MZ_OP_M4X4: case MZ_OP_M4X3:
    case MZ_OP_M3X4: case MZ_OP_M3X3: case MZ_OP_M3X2: case MZ_OP_POW:
    case MZ_OP_CRS:
        return 3;
    case MZ_OP_MAD: case MZ_OP_LRP: case MZ_OP_SGN: case MZ_OP_CND:
    case MZ_OP_CMP: case MZ_OP_DP2ADD:
        return 4;
    case MZ_OP_SINCOS:
        return major >= 3 ? 2 : 4;
    case MZ_OP_TEXCOORD:
        return (pixel && major == 1 && minor == 4) ? 2 : 1;
    case MZ_OP_TEXKILL:
        return 1;
    case MZ_OP_TEX:
        if (major >= 2) return 3;
        return (major == 1 && minor == 4) ? 2 : 1;
    case MZ_OP_DCL: return 2;
    case MZ_OP_DEF: case MZ_OP_DEFI: return 5;
    case MZ_OP_DEFB: return 2;
    case MZ_OP_TEXLDL: return 3;
    /* Control flow: operands but no destination. */
    case MZ_OP_REP: case MZ_OP_IF: return 1;
    case MZ_OP_IFC: case MZ_OP_BREAKC: case MZ_OP_LOOP: return 2;
    case MZ_OP_ENDREP: case MZ_OP_ELSE: case MZ_OP_ENDIF:
    case MZ_OP_BREAK: case MZ_OP_ENDLOOP: return 0;
    default: return -1;
    }
}

static int has_destination(uint32_t op) {
    switch (op) {
    case MZ_OP_REP: case MZ_OP_IF: case MZ_OP_IFC: case MZ_OP_BREAKC:
    case MZ_OP_LOOP: case MZ_OP_ENDREP: case MZ_OP_ELSE: case MZ_OP_ENDIF:
    case MZ_OP_BREAK: case MZ_OP_ENDLOOP:
        return 0;
    default:
        return 1;
    }
}

static uint32_t reg_type(uint32_t t) {
    return ((t >> 28) & 7) | ((t & 0x1800u) >> 8);
}

static mz_sm2_dst_t dst_of(uint32_t t) {
    mz_sm2_dst_t d;
    d.type = reg_type(t);
    d.index = t & 0x7ffu;
    d.mask = (t >> 16) & 0xfu;
    d.saturate = (int)((t >> 20) & 1u);
    {
        int s = (int)((t >> 24) & 0xfu);
        d.shift = s > 7 ? s - 16 : s;
    }
    return d;
}

static mz_sm2_src_t src_of(uint32_t t, int *extra) {
    mz_sm2_src_t s;
    s.type = reg_type(t);
    s.index = t & 0x7ffu;
    s.swz = (t >> 16) & 0xffu;
    s.mod = (t >> 24) & 0xfu;
    s.rel = (int)((t >> 13) & 1u);
    s.rel_comp = 0;
    s.rel_loop = 0;
    /* Whether a relative source consumes an extra token depends on major;
     * the caller decides that, so just report the raw relative bit here. */
    *extra = s.rel;
    return s;
}

size_t mz_sm2_instruction_words(uint32_t version, uint32_t token) {
    uint32_t op = token & 0xffffu;
    uint32_t major, minor;
    int count;
    size_t words;
    if (op == MZ_OP_END || op == MZ_OP_PHASE) return 1;
    if (op == MZ_OP_COMMENT) return 1 + ((token >> 16) & 0x7fffu);
    major = (version >> 8) & 255u;
    minor = version & 255u;
    count = operand_count(op, major, minor, (version >> 16) == 0xffffu);
    if (count < 0) return 0;
    words = major >= 2 ? ((token >> 24) & 15u) : (size_t)count;
    return words < (size_t)count ? 0 : words + 1;
}

uint32_t mz_sm2_constant_registers(const mz_sm2_program_t *p) {
    if (p->relative) return 256;
    return p->max_const ? (p->max_const < 256 ? p->max_const : 256) : 1;
}

int mz_sm2_decode(const uint8_t *code, size_t size, mz_sm2_program_t *p) {
    uint32_t version, major, minor;
    size_t n, i;
    int pixel;

    if (!p) return 0;
    memset(p, 0, sizeof(*p));
    p->why = "empty";
    if (!code || size < 8) return 0;

#define TOK(idx) ((idx) * 4 + 4 <= size                                        \
    ? (uint32_t)(code[(idx) * 4] | ((uint32_t)code[(idx) * 4 + 1] << 8) |      \
                 ((uint32_t)code[(idx) * 4 + 2] << 16) |                       \
                 ((uint32_t)code[(idx) * 4 + 3] << 24))                        \
    : 0xffffffffu)

    version = TOK(0);
    pixel = ((version >> 16) == 0xffffu);
    major = (version >> 8) & 0xffu;
    minor = version & 0xffu;
    if ((version >> 16) != 0xffffu && (version >> 16) != 0xfffeu) {
        p->why = "not a shader";
        return 0;
    }
    if (major > 3) { p->why = "shader model > 3 not translated"; return 0; }
    p->pixel = pixel;
    p->major = major;
    p->minor = minor;

    n = size / 4;
    for (i = 1; i < n;) {
        uint32_t t = TOK(i);
        uint32_t op = t & 0xffffu;
        int count;
        size_t len, at, end;

        if (op == MZ_OP_END) break;
        if (op == MZ_OP_COMMENT) { i += 1 + ((t >> 16) & 0x7fffu); continue; }
        if (op == MZ_OP_PHASE) { ++i; continue; }

        count = operand_count(op, major, minor, pixel);
        if (count < 0) { p->why = "unsupported instruction"; return 0; }
        len = major >= 2 ? ((t >> 24) & 0xfu) : (size_t)count;
        at = i + 1;

        if (op == MZ_OP_DCL) {
            uint32_t decl = TOK(at);
            mz_sm2_dst_t d = dst_of(TOK(at + 1));
            if (d.type == MZ_R_SAMPLER) {
                if (p->nsamplers < MZ_SM2_MAX_SAMPLER) {
                    p->samplers[p->nsamplers].index = d.index;
                    p->samplers[p->nsamplers].kind = (decl >> 27) & 0xfu;
                    ++p->nsamplers;
                }
            } else if (d.type == MZ_R_INPUT || (pixel && d.type == MZ_R_ADDR)) {
                if (p->ninputs < MZ_SM2_MAX_DCL) {
                    p->inputs[p->ninputs].usage = decl & 0x1fu;
                    p->inputs[p->ninputs].usage_index = (decl >> 16) & 0xfu;
                    p->inputs[p->ninputs].type = d.type;
                    p->inputs[p->ninputs].index = d.index;
                    ++p->ninputs;
                }
            } else if (!pixel && major >= 3 && d.type == MZ_R_TEXCRDOUT) {
                if (p->noutputs < MZ_SM2_MAX_DCL) {
                    p->outputs[p->noutputs].usage = decl & 0x1fu;
                    p->outputs[p->noutputs].usage_index = (decl >> 16) & 0xfu;
                    p->outputs[p->noutputs].type = d.type;
                    p->outputs[p->noutputs].index = d.index;
                    ++p->noutputs;
                }
            }
            i = at + len;
            continue;
        }
        if (op == MZ_OP_DEF || op == MZ_OP_DEFI || op == MZ_OP_DEFB) {
            mz_sm2_dst_t d = dst_of(TOK(at));
            uint32_t di = d.index;
            if (op == MZ_OP_DEF) {
                int k;
                if (p->ndefs < MZ_SM2_MAX_DEF) {
                    p->defs[p->ndefs].index = di;
                    for (k = 0; k < 4; ++k) {
                        uint32_t b = TOK(at + 1 + (size_t)k);
                        memcpy(&p->defs[p->ndefs].v[k], &b, 4);
                    }
                    ++p->ndefs;
                }
                if (di + 1 > p->max_const) p->max_const = di + 1;
            }
            /* DEFI/DEFB values are not plumbed into the GLSL path; Montezuma's
             * fixed-function shaders never emit them.  They are still skipped
             * correctly above. */
            i = at + len;
            continue;
        }

        {
            mz_sm2_inst_t in;
            size_t k, src_end;
            memset(&in, 0, sizeof(in));
            in.op = op;
            in.ctrl = (t >> 16) & 0xffu;
            k = at;
            end = at + len;
            if (count > 0 && has_destination(op)) {
                uint32_t dsttok;
                size_t dk = k++;
                in.has_dst = 1;
                dsttok = TOK(dk);
                in.dst = dst_of(dsttok);
                if (major >= 2 && ((dsttok >> 13) & 1u)) ++k;
            }
            src_end = end;
            if (src_end > at + 5) src_end = at + 5; /* dst + src[4] hard cap */
            while (k < src_end && in.nsrc < 4) {
                uint32_t st;
                int extra;
                mz_sm2_src_t s;
                size_t sk = k++;
                st = TOK(sk);
                extra = 0;
                s = src_of(st, &extra);
                extra = s.rel && (major >= 2);
                if (extra) {
                    uint32_t r;
                    size_t rk = k++;
                    r = TOK(rk);
                    s.rel_comp = (uint8_t)((r >> 16) & 3u);
                    s.rel_loop = (((r >> 28) & 7u) | ((r & 0x1800u) >> 8)) == MZ_R_LOOP;
                }
                if (s.type == MZ_R_CONST) {
                    if (s.rel) p->relative = 1;
                    if (s.index + 1 > p->max_const) p->max_const = s.index + 1;
                }
                in.src[in.nsrc++] = s;
            }
            if ((op == MZ_OP_M4X4 || op == MZ_OP_M4X3 || op == MZ_OP_M3X4 ||
                 op == MZ_OP_M3X3 || op == MZ_OP_M3X2) &&
                in.nsrc > 1 && in.src[1].type == MZ_R_CONST &&
                in.src[1].index + 4 > p->max_const)
                p->max_const = in.src[1].index + 4;
            if (count == 0 || !has_destination(op)) in.has_dst = 0;
            if (p->ncode < MZ_SM2_MAX_INST) p->code[p->ncode++] = in;
        }
        i = end;
    }
    if (p->relative) p->max_const = pixel ? 32 : 256;
    p->why = 0;
    p->ok = 1;
    return 1;
#undef TOK
}
