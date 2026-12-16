/* mz_sm2glsl.c - see mz_sm2glsl.h.  Clean-room C11 port of recomp-kit's
 * dx/d3d9_shadergen.cpp, GLSL path.  Emitted text mirrors kit byte for byte
 * (verified against golden .vert/.frag); only GLSL is implemented, which is
 * all the Vulkan backend needs. */
#include "mz_sm2glsl.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>

/* ---------- growable string buffer ---------- */
void mz_sb_init(mz_sb_t *sb) { sb->data = NULL; sb->len = sb->cap = 0; sb->oom = 0; }
void mz_sb_free(mz_sb_t *sb) { free(sb->data); sb->data = NULL; sb->len = sb->cap = 0; }

static void sb_reserve(mz_sb_t *sb, size_t extra) {
    if (sb->oom) return;
    if (sb->len + extra + 1 > sb->cap) {
        size_t cap = sb->cap ? sb->cap : 256;
        char *p;
        while (cap < sb->len + extra + 1) cap *= 2;
        p = (char *)realloc(sb->data, cap);
        if (!p) { sb->oom = 1; return; }
        sb->data = p; sb->cap = cap;
    }
    if (!sb->data) { sb->data = (char *)calloc(1, 1); sb->cap = 1; }
}
void mz_sb_cat(mz_sb_t *sb, const char *s) {
    size_t n;
    if (!s || sb->oom) return;
    n = strlen(s); sb_reserve(sb, n); if (sb->oom) return;
    memcpy(sb->data + sb->len, s, n); sb->len += n; sb->data[sb->len] = 0;
}
void mz_sb_catf(mz_sb_t *sb, const char *fmt, ...) {
    va_list ap;
    int n;
    char stack[1024];
    char *p = stack;
    va_start(ap, fmt);
    n = vsnprintf(stack, sizeof stack, fmt, ap);
    va_end(ap);
    if (n < 0) { sb->oom = 1; return; }
    if ((size_t)n >= sizeof stack) {
        p = (char *)malloc((size_t)n + 1);
        if (!p) { sb->oom = 1; return; }
        va_start(ap, fmt); vsnprintf(p, (size_t)n + 1, fmt, ap); va_end(ap);
    }
    sb_reserve(sb, (size_t)n);
    if (!sb->oom) { memcpy(sb->data + sb->len, p, (size_t)n); sb->len += (size_t)n; sb->data[sb->len] = 0; }
    if (p != stack) free(p);
}

/* ---------- generator ---------- */
typedef struct {
    const mz_sm2_program_t *p;
    mz_sb_t *out;        /* final shader source */
    mz_sb_t body;        /* instruction stream, spliced into main */
    const char *why;
    int failed;
    uint32_t stages;
    uint32_t color_outputs;
    int writes_depth;
    int depth;
    uint32_t const_limit;
    mz_sm2_pixel_variant_t variant;
} gen_t;

static const char kComp[] = "xyzw";

static void gfail(gen_t *g, const char *w) { if (!g->failed) g->why = w; g->failed = 1; }

static void gindent(mz_sb_t *sb, int depth) {
    int i;
    for (i = 0; i < 4 + 4 * depth; ++i) mz_sb_cat(sb, " ");
}

static void emit_swizzle(mz_sb_t *sb, uint32_t swz) {
    int k; mz_sb_cat(sb, ".");
    for (k = 0; k < 4; ++k) { char c = kComp[(swz >> (2 * k)) & 3]; mz_sb_catf(sb, "%c", c); }
}
static void emit_mask(mz_sb_t *sb, uint32_t mask) {
    int k; mz_sb_cat(sb, ".");
    for (k = 0; k < 4; ++k) if ((mask >> k) & 1) mz_sb_catf(sb, "%c", kComp[k]);
}

static const char *glsl_compare(const char *op) {
    if (!strcmp(op, "<")) return "lessThan";
    if (!strcmp(op, "<=")) return "lessThanEqual";
    if (!strcmp(op, ">")) return "greaterThan";
    if (!strcmp(op, ">=")) return "greaterThanEqual";
    if (!strcmp(op, "==")) return "equal";
    return "notEqual";
}

/* source register expression, mirroring kit's src() incl. modifiers.
 * Rendering goes through a temp buffer so modifiers can wrap the whole thing. */
static void emit_src(gen_t *g, mz_sb_t *sb, const mz_sm2_src_t *s) {
    mz_sb_t core;
    char val[8192];
    mz_sb_init(&core);
    switch (s->type) {
    case MZ_R_TEMP: mz_sb_catf(&core, "r[%u]", s->index & 31); break;
    case MZ_R_INPUT:
        if (!g->p->pixel) mz_sb_catf(&core, "vv[%u]", s->index & 15);
        else if (g->p->major >= 3) { gfail(g, "sm3 pixel input"); mz_sb_cat(&core, "iv[0]"); }
        else mz_sb_catf(&core, "iv[%u]", s->index & 1);
        break;
    case MZ_R_CONST:
        if (s->rel && !g->p->pixel) {
            char addr[32];
            if (s->rel_loop) snprintf(addr, sizeof addr, "aL");
            else snprintf(addr, sizeof addr, "int(a0.%c)", kComp[s->rel_comp & 3]);
            mz_sb_catf(&core, "c[clamp(%s + %u, 0, %u)]", addr, s->index, g->const_limit - 1);
        } else mz_sb_catf(&core, "c[%u]", s->index);
        break;
    case MZ_R_ADDR:
        if (!g->p->pixel) mz_sb_cat(&core, "a0");
        else mz_sb_catf(&core, "t[%u]", s->index & 7);
        break;
    case MZ_R_LOOP: mz_sb_cat(&core, "vec4(float(aL))"); break;
    default: gfail(g, "source register type"); mz_sb_cat(&core, "vec4(0.0)"); break;
    }
    emit_swizzle(&core, s->swz);
    snprintf(val, sizeof val, "(%s)", core.data ? core.data : "vec4(0.0)");
    mz_sb_free(&core);
    switch (s->mod) {
    case 0:  mz_sb_catf(sb, "%s", val); break;
    case 1:  mz_sb_catf(sb, "(-%s)", val); break;
    case 2:  mz_sb_catf(sb, "(%s - 0.5)", val); break;
    case 3:  mz_sb_catf(sb, "(-(%s - 0.5))", val); break;
    case 4:  mz_sb_catf(sb, "(2.0 * %s - 1.0)", val); break;
    case 5:  mz_sb_catf(sb, "(-(2.0 * %s - 1.0))", val); break;
    case 6:  mz_sb_catf(sb, "(1.0 - %s)", val); break;
    case 7:  mz_sb_catf(sb, "(2.0 * %s)", val); break;
    case 8:  mz_sb_catf(sb, "(-(2.0 * %s))", val); break;
    case 9:  mz_sb_catf(sb, "d9_dz%s", val); break;
    case 10: mz_sb_catf(sb, "d9_dw%s", val); break;
    case 11: mz_sb_catf(sb, "abs%s", val); break;
    case 12: mz_sb_catf(sb, "(-abs%s)", val); break;
    default: gfail(g, "source modifier"); mz_sb_catf(sb, "%s", val); break;
    }
}

static void emit_dst_name(gen_t *g, mz_sb_t *sb, const mz_sm2_dst_t *d) {
    const mz_sm2_program_t *p = g->p;
    switch (d->type) {
    case MZ_R_TEMP: mz_sb_catf(sb, "r[%u]", d->index & 31); return;
    case MZ_R_ADDR:
        if (!p->pixel) mz_sb_cat(sb, "a0"); else mz_sb_catf(sb, "t[%u]", d->index & 7);
        return;
    case MZ_R_RASTOUT:
        if (!p->pixel) {
            mz_sb_cat(sb, d->index == 0 ? "opos" : d->index == 1 ? "ofog" : "opsize");
            return;
        }
        break;
    case MZ_R_ATTROUT:
        if (!p->pixel) { mz_sb_catf(sb, "od[%u]", d->index & 1); return; }
        break;
    case MZ_R_TEXCRDOUT:
        if (!p->pixel) { mz_sb_catf(sb, "ot[%u]", d->index & 7); return; }
        break;
    case MZ_R_COLOROUT:
        if (p->pixel) { g->color_outputs |= 1u << (d->index & 3);
                        mz_sb_catf(sb, "oc[%u]", d->index & 3); return; }
        break;
    case MZ_R_DEPTHOUT:
        if (p->pixel) { g->writes_depth = 1; mz_sb_cat(sb, "odepth"); return; }
        break;
    default: break;
    }
    gfail(g, "destination register type"); mz_sb_cat(sb, "junk");
}

static void copy_back(char *dst, size_t cap, const char *src) {
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

/* kit's write(): value -> (value), shift, saturate, addr-round, mask. */
static void emit_write(gen_t *g, const mz_sm2_dst_t *d, const char *value) {
    mz_sb_t nb, mb;
    char v[8192];
    uint32_t mask;
    mz_sb_init(&nb); mz_sb_init(&mb);
    emit_dst_name(g, &nb, d);
    snprintf(v, sizeof v, "(%s)", value);
    if (d->shift > 0) { char t[8300]; snprintf(t, sizeof t, "(%s * %d.0)", v, 1 << d->shift); copy_back(v, sizeof v, t); }
    else if (d->shift < 0) { char t[8300]; snprintf(t, sizeof t, "(%s / %d.0)", v, 1 << -d->shift); copy_back(v, sizeof v, t); }
    if (d->saturate) {
        char t[8300]; size_t n = strlen(v);
        snprintf(t, sizeof t, "clamp%.*s, 0.0, 1.0)", n ? (int)(n - 1) : 0, v);
        copy_back(v, sizeof v, t);
    }
    if (!g->p->pixel && d->type == MZ_R_ADDR) {
        char t[8300]; snprintf(t, sizeof t, "d9_round%s", v); copy_back(v, sizeof v, t);
    }
    mask = d->mask & 0xf;
    if (!mask) { mz_sb_free(&nb); mz_sb_free(&mb); return; }
    gindent(&g->body, g->depth);
    if (mask == 0xf) {
        mz_sb_catf(&g->body, "%s = %s;\n", nb.data ? nb.data : "junk", v);
    } else {
        emit_mask(&mb, mask);
        mz_sb_catf(&g->body, "{ vec4 w_ = %s; %s%s = w_%s; }\n", v,
                   nb.data ? nb.data : "junk", mb.data ? mb.data : "", mb.data ? mb.data : "");
    }
    mz_sb_free(&nb); mz_sb_free(&mb);
}

static int kind_of(const gen_t *g, uint32_t stage) {
    uint32_t k;
    if (g->p->major >= 2) {
        for (k = 0; k < g->p->nsamplers; ++k)
            if (g->p->samplers[k].index == stage) return (int)g->p->samplers[k].kind;
        return 2;
    }
    return (g->variant.cube_mask >> stage & 1) ? 3 : 2;
}
static int is_depth(const gen_t *g, uint32_t stage) {
    return kind_of(g, stage) == 2 && (g->variant.depth_mask >> stage & 1);
}

/* texture() expression, mirroring kit's sample() GLSL branch. */
static void emit_sample(gen_t *g, mz_sb_t *sb, uint32_t stage, const char *coord,
                        int projected, int bias, int lod) {
    char c[512], lookup[600];
    stage &= 15;
    g->stages |= 1u << stage;
    if (projected) snprintf(c, sizeof c, "((%s) / (%s).w)", coord, coord);
    else snprintf(c, sizeof c, "%s", coord);
    if (is_depth(g, stage)) {
        mz_sb_catf(sb, "d9_shadow(tx%u, vec3(%s.xy, clamp(%s.z, 0.0, 1.0)), 0.0)", stage, c, c);
        return;
    }
    if (kind_of(g, stage) == 3) snprintf(lookup, sizeof lookup, "(%s).xyz", c);
    else snprintf(lookup, sizeof lookup, "(%s).xy", c);
    if (lod) mz_sb_catf(sb, "textureLod(tx%u, %s, (%s).w)", stage, lookup, coord);
    else if (bias) mz_sb_catf(sb, "texture(tx%u, %s, (%s).w)", stage, lookup, coord);
    else mz_sb_catf(sb, "texture(tx%u, %s)", stage, lookup);
}

static const char *comparison(uint32_t ctrl) {
    switch (ctrl) {
    case 1: return ">"; case 2: return "=="; case 3: return ">=";
    case 4: return "<"; case 5: return "!="; case 6: return "<=";
    default: return NULL;
    }
}

/* Pre-render source i into a static-per-call buffer via heap (safe). */
static char *src_str(gen_t *g, const mz_sm2_src_t *s) {
    mz_sb_t sb; char *r;
    /* Sampler operands (TEX src1) are never rendered as vectors — the stage
     * index is consumed directly by emit_sample.  Don't fail on them. */
    if (s->type == MZ_R_SAMPLER) return NULL;
    mz_sb_init(&sb);
    emit_src(g, &sb, s);
    r = sb.data ? sb.data : (char *)calloc(1, 1);
    sb.data = NULL; /* transfer ownership */
    return r;
}

static void instruction(gen_t *g, const mz_sm2_inst_t *in) {
    const mz_sm2_program_t *p = g->p;
    char *s0 = NULL, *s1 = NULL, *s2 = NULL;
    char val[8192];
    if (in->nsrc > 0) s0 = src_str(g, &in->src[0]);
    if (in->nsrc > 1) s1 = src_str(g, &in->src[1]);
    if (in->nsrc > 2) s2 = src_str(g, &in->src[2]);
#define S0 (s0 ? s0 : "vec4(0.0)")
#define S1 (s1 ? s1 : "vec4(0.0)")
#define S2 (s2 ? s2 : "vec4(0.0)")
    val[0] = 0;
    switch (in->op) {
    case MZ_OP_M4X4: {
        /* m4x4 dst, src0, cN: SM2 stores the four matrix columns in c[N..N+3],
         * so dst[i] = dot(src0, c[N+i]).  This is the non-transformed path's
         * world*view*projection multiply (mz_shadergen transposes the combined
         * matrix into the constant block before emitting the instruction). */
        uint32_t b = in->src[1].index;
        if (in->src[1].type != MZ_R_CONST) { gfail(g, "m4x4 matrix operand"); goto done; }
        snprintf(val, sizeof val,
                 "vec4(dot(%s, c[%u]), dot(%s, c[%u]), dot(%s, c[%u]), dot(%s, c[%u]))",
                 S0, b, S0, b + 1, S0, b + 2, S0, b + 3);
        break;
    }
    case MZ_OP_NOP: goto done;
    case MZ_OP_MOV: case MZ_OP_MOVA:
        emit_write(g, &in->dst, S0); goto done;
    case MZ_OP_ADD: snprintf(val, sizeof val, "%s + %s", S0, S1); break;
    case MZ_OP_SUB: snprintf(val, sizeof val, "%s - %s", S0, S1); break;
    case MZ_OP_MUL: snprintf(val, sizeof val, "%s * %s", S0, S1); break;
    case MZ_OP_MAD: snprintf(val, sizeof val, "%s * %s + %s", S0, S1, S2); break;
    case MZ_OP_MIN: snprintf(val, sizeof val, "min(%s, %s)", S0, S1); break;
    case MZ_OP_MAX: snprintf(val, sizeof val, "max(%s, %s)", S0, S1); break;
    case MZ_OP_SLT: case MZ_OP_SGE: {
        const char *op = in->op == MZ_OP_SLT ? "<" : ">=";
        snprintf(val, sizeof val, "mix(vec4(0.0), vec4(1.0), %s(%s, %s))",
                 glsl_compare(op), S0, S1); break;
    }
    case MZ_OP_DP3: snprintf(val, sizeof val, "vec4(dot((%s).xyz, (%s).xyz))", S0, S1); break;
    case MZ_OP_DP4: snprintf(val, sizeof val, "vec4(dot(%s, %s))", S0, S1); break;
    case MZ_OP_DP2ADD: snprintf(val, sizeof val, "vec4(dot((%s).xy, (%s).xy) + (%s).x)", S0, S1, S2); break;
    case MZ_OP_DSX: case MZ_OP_DSY:
        if (!p->pixel) { gfail(g, "derivatives need a pixel shader"); goto done; }
        snprintf(val, sizeof val, "%s(%s)", in->op == MZ_OP_DSX ? "dFdx" : "dFdy", S0); break;
    case MZ_OP_RCP: snprintf(val, sizeof val, "vec4(1.0 / (%s).x)", S0); break;
    case MZ_OP_RSQ: snprintf(val, sizeof val, "vec4(inversesqrt(abs((%s).x)))", S0); break;
    case MZ_OP_FRC: snprintf(val, sizeof val, "fract(%s)", S0); break;
    case MZ_OP_ABS: snprintf(val, sizeof val, "abs(%s)", S0); break;
    case MZ_OP_EXP: case MZ_OP_EXPP:
        if (in->op == MZ_OP_EXPP && !p->pixel && p->major == 1)
            snprintf(val, sizeof val,
                     "vec4(exp2(floor((%s).x)), (%s).x - floor((%s).x), exp2((%s).x), 1.0)",
                     S0, S0, S0, S0);
        else snprintf(val, sizeof val, "vec4(exp2((%s).x))", S0);
        break;
    case MZ_OP_LOG: case MZ_OP_LOGP: snprintf(val, sizeof val, "vec4(log2(abs((%s).x)))", S0); break;
    case MZ_OP_POW: snprintf(val, sizeof val, "vec4(pow(abs((%s).x), (%s).x))", S0, S1); break;
    case MZ_OP_NRM: snprintf(val, sizeof val, "d9_nrm(%s)", S0); break;
    case MZ_OP_CRS: snprintf(val, sizeof val, "vec4(cross((%s).xyz, (%s).xyz), 0.0)", S0, S1); break;
    case MZ_OP_SGN: snprintf(val, sizeof val, "sign(%s)", S0); break;
    case MZ_OP_LRP: snprintf(val, sizeof val, "mix(%s, %s, %s)", S2, S1, S0); break;
    case MZ_OP_CMP: snprintf(val, sizeof val, "mix(%s, %s, %s(%s, vec4(0.0)))",
                             S2, S1, glsl_compare(">="), S0); break;
    case MZ_OP_CND:
        if (p->major == 1 && p->minor == 4)
            snprintf(val, sizeof val, "mix(%s, %s, %s(%s, vec4(0.5)))", S2, S1, glsl_compare(">"), S0);
        else snprintf(val, sizeof val, "((%s).w > 0.5 ? %s : %s)", S0, S1, S2);
        break;
    case MZ_OP_LIT: snprintf(val, sizeof val, "d9_lit(%s)", S0); break;
    case MZ_OP_DST: snprintf(val, sizeof val, "vec4(1.0, (%s).y * (%s).y, (%s).z, (%s).w)",
                             S0, S1, S0, S1); break;
    case MZ_OP_SINCOS: snprintf(val, sizeof val, "vec4(cos((%s).x), sin((%s).x), 0.0, 0.0)", S0, S0); break;
    case MZ_OP_TEXCOORD:
        if (in->nsrc) snprintf(val, sizeof val, "vec4((%s).xyz, 1.0)", S0);
        else snprintf(val, sizeof val, "vec4(clamp(tc[%u].xyz, 0.0, 1.0), 1.0)", in->dst.index & 7);
        break;
    case MZ_OP_TEX: {
        mz_sb_t sb; mz_sb_init(&sb);
        if (p->major >= 2) emit_sample(g, &sb, in->src[1].index, S0, in->ctrl == 1, in->ctrl == 2, 0);
        else {
            uint32_t n = in->dst.index & 7;
            char tc[32];
            if (in->nsrc) emit_sample(g, &sb, n, S0, (g->variant.projected_mask >> n) & 1, 0, 0);
            else { snprintf(tc, sizeof tc, "tc[%u]", n);
                   emit_sample(g, &sb, n, tc, (g->variant.projected_mask >> n) & 1, 0, 0); }
        }
        snprintf(val, sizeof val, "%s", sb.data ? sb.data : "vec4(0.0)");
        mz_sb_free(&sb);
        break;
    }
    case MZ_OP_TEXLDL: {
        mz_sb_t sb; mz_sb_init(&sb);
        emit_sample(g, &sb, in->src[1].index, S0, 0, 0, 1);
        snprintf(val, sizeof val, "%s", sb.data ? sb.data : "vec4(0.0)");
        mz_sb_free(&sb);
        break;
    }
    /* Control flow: Montezuma's transformed fixed path has none, but keep the
     * simple cases so future shaders don't silently break. */
    case MZ_OP_REP:
        gindent(&g->body, g->depth);
        mz_sb_catf(&g->body, "for (int rep%d = 0, rep%d_end = clamp(int((%s).x), 0, 255); rep%d < rep%d_end; ++rep%d) {\n",
                   g->depth, g->depth, S0, g->depth, g->depth, g->depth);
        ++g->depth; goto done;
    case MZ_OP_ENDREP:
        if (g->depth <= 0) { gfail(g, "unbalanced endrep"); goto done; }
        --g->depth; gindent(&g->body, g->depth); mz_sb_cat(&g->body, "}\n"); goto done;
    case MZ_OP_IF:
        gindent(&g->body, g->depth); mz_sb_catf(&g->body, "if ((%s).x != 0.0) {\n", S0);
        ++g->depth; goto done;
    case MZ_OP_IFC: {
        const char *op = comparison(in->ctrl);
        if (!op) { gfail(g, "ifc comparison"); goto done; }
        gindent(&g->body, g->depth);
        mz_sb_catf(&g->body, "if ((%s).x %s (%s).x) {\n", S0, op, S1);
        ++g->depth; goto done;
    }
    case MZ_OP_ELSE:
        if (g->depth <= 0) { gfail(g, "else outside if"); goto done; }
        gindent(&g->body, g->depth - 1); mz_sb_cat(&g->body, "} else {\n"); goto done;
    case MZ_OP_ENDIF:
        if (g->depth <= 0) { gfail(g, "unbalanced endif"); goto done; }
        --g->depth; gindent(&g->body, g->depth); mz_sb_cat(&g->body, "}\n"); goto done;
    case MZ_OP_BREAK:
        gindent(&g->body, g->depth); mz_sb_cat(&g->body, "break;\n"); goto done;
    default: {
        char opmsg[64];
        snprintf(opmsg, sizeof opmsg, "instruction %u", (unsigned)in->op);
        gfail(g, opmsg);
        goto done;
    }
    }
    if (val[0]) emit_write(g, &in->dst, val);
done:
    free(s0); free(s1); free(s2);
#undef S0
#undef S1
#undef S2
}

static int generate_body(gen_t *g) {
    uint32_t k;
    mz_sb_init(&g->body);
    for (k = 0; k < g->p->ncode; ++k) instruction(g, &g->p->code[k]);
    if (!g->failed && g->depth != 0) gfail(g, "unclosed loop or if");
    return !g->failed;
}

static const char *kPrelude =
    "#version 450\n"
    "vec4 d9_dz(vec4 v) { return vec4(v.x / v.z, v.y / v.z, v.z, v.w); }\n"
    "vec4 d9_dw(vec4 v) { return vec4(v.x / v.w, v.y / v.w, v.z, v.w); }\n"
    "vec4 d9_lit(vec4 a) {\n"
    "    vec4 o = vec4(1.0, max(a.x, 0.0), 0.0, 1.0);\n"
    "    if (a.x > 0.0 && a.y > 0.0)\n"
    "        o.z = pow(a.y, clamp(a.w, -127.9961, 127.9961));\n"
    "    return o;\n"
    "}\n"
    "vec4 d9_nrm(vec4 a) {\n"
    "    float l = length(a.xyz);\n"
    "    return l > 0.0 ? a / l : vec4(0.0);\n"
    "}\n"
    "vec4 d9_round(vec4 v) { return sign(v) * floor(abs(v) + 0.5); }\n"
    "bool d9_cmp(int f, float a, float b) {\n"
    "    switch (f) {\n"
    "    case 1: return false;\n"
    "    case 2: return a < b;\n"
    "    case 3: return a == b;\n"
    "    case 4: return a <= b;\n"
    "    case 5: return a > b;\n"
    "    case 6: return a != b;\n"
    "    case 7: return a >= b;\n"
    "    default: return true;\n"
    "    }\n"
    "}\n";
static const char *kVaryingsOut =
    "layout(location = 0) out vec4 o_d0;\n"
    "layout(location = 1) out vec4 o_d1;\n"
    "layout(location = 2) out vec4 o_t[8];\n"
    "layout(location = 10) out float o_fog;\n"
    "layout(location = 11) out float o_fogz;\n";
static const char *kVaryingsIn =
    "layout(location = 0) in vec4 i_d0;\n"
    "layout(location = 1) in vec4 i_d1;\n"
    "layout(location = 2) in vec4 i_t[8];\n"
    "layout(location = 10) in float i_fog;\n"
    "layout(location = 11) in float i_fogz;\n";

static void collect_inputs(const mz_sm2_program_t *p, uint32_t *order, uint32_t *n) {
    uint32_t k; *n = 0;
    for (k = 0; k < p->ninputs; ++k) {
        uint32_t idx = p->inputs[k].index & 15, j, seen = 0;
        if (p->inputs[k].type != MZ_R_INPUT) continue;
        for (j = 0; j < *n; ++j) if (order[j] == idx) { seen = 1; break; }
        if (!seen && *n < 16) order[(*n)++] = idx;
    }
}

int mz_sm2_vertex_glsl(const mz_sm2_program_t *p, mz_sb_t *out, const char **why) {
    gen_t g; uint32_t order[16], norder, k;
    if (why) *why = 0;
    if (!p->ok || p->pixel) { if (why) *why = "not a vertex shader"; return 0; }
    memset(&g, 0, sizeof g); g.p = p; g.why = "unknown";
    g.const_limit = mz_sm2_constant_registers(p);
    if (!generate_body(&g)) { if (why) *why = g.why; mz_sb_free(&g.body); return 0; }

    mz_sb_cat(out, kPrelude);
    mz_sb_catf(out,
        "layout(std140, set = 0, binding = 0) uniform VSC { vec4 c[%u]; };\n"
        "layout(std140, set = 0, binding = 1) uniform VSP { vec4 halfpix; vec4 ascale[16]; ivec4 bgra; } P;\n",
        g.const_limit);
    collect_inputs(p, order, &norder);
    for (k = 0; k < norder; ++k)
        mz_sb_catf(out, "layout(location = %u) in vec4 v%u;\n", order[k], order[k]);
    mz_sb_cat(out, kVaryingsOut);
    mz_sb_cat(out,
        "void main() {\n"
        "    vec4 r[32];\n"
        "    for (int i_ = 0; i_ < 32; ++i_) r[i_] = vec4(0.0);\n"
        "    vec4 a0 = vec4(0.0);\n"
        "    int aL = 0;\n"
        "    vec4 opos = vec4(0.0), ofog = vec4(1.0), opsize = vec4(1.0);\n"
        "    vec4 od[2] = vec4[2](vec4(1.0), vec4(0.0));\n"
        "    vec4 ot[8];\n"
        "    for (int i_ = 0; i_ < 8; ++i_) ot[i_] = vec4(0.0);\n"
        "    vec4 vv[16];\n"
        "    for (int i_ = 0; i_ < 16; ++i_) vv[i_] = vec4(0.0);\n");
    for (k = 0; k < norder; ++k) {
        uint32_t i = order[k];
        mz_sb_catf(out,
            "    vv[%u] = (((P.bgra.x >> %u) & 1) != 0 ? v%u.bgra : v%u) * P.ascale[%u];\n",
            i, i, i, i, i);
    }
    mz_sb_cat(out, g.body.data ? g.body.data : "");
    mz_sb_cat(out,
        "    gl_Position = opos;\n"
        "    gl_Position.xy += P.halfpix.xy * opos.w;\n"
        "    gl_PointSize = 1.0;\n"
        "    o_d0 = clamp(od[0], 0.0, 1.0);\n"
        "    o_d1 = clamp(od[1], 0.0, 1.0);\n"
        "    o_t = ot;\n"
        "    o_fog = ofog.x;\n"
        "    o_fogz = opos.z;\n"
        "}\n");
    mz_sb_free(&g.body);
    return 1;
}

int mz_sm2_pixel_glsl(const mz_sm2_program_t *p, const mz_sm2_pixel_variant_t *v,
                      mz_sb_t *out, const char **why) {
    gen_t g; uint32_t st, i, colors;
    if (why) *why = 0;
    if (!p->ok || !p->pixel) { if (why) *why = "not a pixel shader"; return 0; }
    memset(&g, 0, sizeof g); g.p = p; g.why = "unknown";
    g.const_limit = mz_sm2_constant_registers(p);
    if (v) g.variant = *v;
    if (!generate_body(&g)) { if (why) *why = g.why; mz_sb_free(&g.body); return 0; }

    mz_sb_cat(out, kPrelude);
    mz_sb_catf(out,
        "layout(std140, set = 0, binding = 2) uniform PSC { vec4 c[%u]; };\n"
        "layout(std140, set = 0, binding = 3) uniform PSP {\n"
        "    float alpha_ref; int alpha_func; int fog_mode; int pad0;\n"
        "    vec4 fog_color;\n"
        "    float fog_start; float fog_end; float fog_density; float pad1;\n"
        "} P;\n", g.const_limit);
    for (st = 0; st < 16; ++st)
        if (g.stages >> st & 1) {
            const char *type = is_depth(&g, st) ? "sampler2DShadow"
                             : kind_of(&g, st) == 3 ? "samplerCube" : "sampler2D";
            mz_sb_catf(out, "layout(set = 0, binding = %u) uniform %s tx%u;\n", 4u + st, type, st);
        }
    mz_sb_cat(out, kVaryingsIn);
    colors = p->major >= 2 ? (g.color_outputs | 1u) : 1u;
    for (i = 0; i < 4; ++i)
        if (colors >> i & 1) mz_sb_catf(out, "layout(location = %u) out vec4 o_c%u;\n", i, i);
    mz_sb_cat(out,
        "void main() {\n"
        "    vec4 r[32];\n"
        "    for (int i_ = 0; i_ < 32; ++i_) r[i_] = vec4(0.0);\n"
        "    vec4 tc[8] = i_t;\n"
        "    vec4 t[8] = i_t;\n"
        "    vec4 iv[2] = vec4[2](i_d0, i_d1);\n"
        "    vec4 oc[4] = vec4[4](vec4(0.0), vec4(0.0), vec4(0.0), vec4(0.0));\n"
        "    int aL = 0;\n"
        "    vec4 odepth = vec4(gl_FragCoord.z);\n");
    mz_sb_cat(out, g.body.data ? g.body.data : "");
    mz_sb_cat(out,
        "    vec4 col = oc[0];\n"
        "    if (P.alpha_func != 8 &&\n"
        "        !d9_cmp(P.alpha_func, floor(clamp(col.a, 0.0, 1.0) * 255.0 + 0.5), floor(P.alpha_ref * 255.0 + 0.5)))\n"
        "        discard;\n"
        "    if (P.fog_mode != 0) {\n"
        "        float f;\n"
        "        float z = i_fogz;\n"
        "        if (P.fog_mode == 1) f = i_fog;\n"
        "        else if (P.fog_mode == 2) f = (P.fog_end - z) / (P.fog_end - P.fog_start);\n"
        "        else if (P.fog_mode == 3) f = exp(-P.fog_density * z);\n"
        "        else f = exp(-(P.fog_density * z) * (P.fog_density * z));\n"
        "        col.rgb = mix(P.fog_color.rgb, col.rgb, clamp(f, 0.0, 1.0));\n"
        "    }\n"
        "    o_c0 = col;\n");
    for (i = 1; i < 4; ++i)
        if (colors >> i & 1) mz_sb_catf(out, "    o_c%u = oc[%u];\n", i, i);
    if (g.writes_depth) mz_sb_cat(out, "    gl_FragDepth = odepth.x;\n");
    mz_sb_cat(out, "}\n");
    mz_sb_free(&g.body);
    return 1;
}
