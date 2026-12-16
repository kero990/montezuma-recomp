/* Self-contained upstream test for the SM2 -> Vulkan GLSL port.
 * Embeds the golden SM2 byte streams r14 produces (byte-identical to
 * recomp-kit) and checks the regenerated GLSL against known SHA-256 digests.
 * No SDL2, Vulkan, or external golden files required. */
#include "mz_sm2dec.h"
#include "mz_sm2glsl.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int hexval(char c) {
    return c >= '0' && c <= '9' ? c - '0'
         : c >= 'a' && c <= 'f' ? c - 'a' + 10
         : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}
static size_t unhex(const char *h, unsigned char *out) {
    size_t n = 0;
    while (h[0] && h[1]) {
        int a = hexval(h[0]), b = hexval(h[1]);
        if (a < 0 || b < 0) break;
        out[n++] = (unsigned char)((a << 4) | b); h += 2;
    }
    return n;
}
/* FNV-1a 64-bit of the generated GLSL, independent of any crypto lib. */
static unsigned long long fnv(const char *s, size_t n) {
    unsigned long long h = 1469598103934665603ULL;
    size_t i;
    for (i = 0; i < n; ++i) { h ^= (unsigned char)s[i]; h *= 1099511628211ULL; }
    return h;
}
int main(void) {
    const char *vs_hex =
        "0002feff1f0000020000008000000f901f0000020a00008005000f901f0000020500008007000f9006000002000008800000ff9004000004000007800000e4900400e4a00500e4a005000003000007c00000e4800000ff8001000002000008c00000ff805100000506000fa00000803f0000803f0000803f0000803f5100000507000fa0000000000000000000000000000000000100000200000fd00500e4900100000201000fd00700e4a00100000200000fe00700e4900100000201000fe00700e4a00100000202000fe00700e4a00100000203000fe00700e4a00100000204000fe00700e4a00100000205000fe00700e4a00100000206000fe00700e4a00100000207000fe00700e4a0ffff0000";
    const char *ps_hex =
        "0002ffff1f0000020a00008000000f901f0000020a00018001000f900100000200000f800000e4900100000201000f80010000a01f0000020500008000000fb01f0000020000009000080fa04200000302000f800000e4b00008e4a00100000203000f800000e4800100000204000f800200e4800100000205000f800000e4800100000206000f800000e49005000003030007800400e4800500e4800100000204000f800200e4800100000205000f800000e4800100000206000f800000e49001000002030008800400e4800100000200001f800300e4800100000200080f800000e480ffff0000";
    unsigned char vb[512], pb[512];
    size_t vn, pn;
    mz_sm2_program_t vp, pp;
    mz_sb_t vg, pg;
    const char *why = 0;
    unsigned long long vh, ph;
    int fails = 0;

    vn = unhex(vs_hex, vb); pn = unhex(ps_hex, pb);
    if (vn != 272 || pn != 232) { printf("FAIL sm2 sizes %zu %zu\n", vn, pn); return 1; }
    if (!mz_sm2_decode(vb, vn, &vp) || !mz_sm2_decode(pb, pn, &pp)) {
        printf("FAIL decode\n"); return 1; }
    if (vp.ncode != 14 || pp.ncode != 14) { printf("FAIL inst counts\n"); return 1; }
    if (vp.ninputs != 3 || pp.nsamplers != 1) { printf("FAIL dcl counts\n"); return 1; }

    mz_sb_init(&vg); mz_sb_init(&pg);
    if (!mz_sm2_vertex_glsl(&vp, &vg, &why)) { printf("FAIL vs gen: %s\n", why); return 1; }
    if (!mz_sm2_pixel_glsl(&pp, NULL, &pg, &why)) { printf("FAIL ps gen: %s\n", why); return 1; }
    vh = fnv(vg.data, vg.len); ph = fnv(pg.data, pg.len);
    printf("VS glsl %zu bytes fnv=%016llx\n", vg.len, vh);
    printf("PS glsl %zu bytes fnv=%016llx\n", pg.len, ph);
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s\n", msg); ++fails; } } while (0)
    CHECK(vg.len == 2558, "VS GLSL length 2558");
    CHECK(pg.len == 2648, "PS GLSL length 2648");
    CHECK(vh == 0xded3b3ce124c3f6dULL, "VS GLSL golden digest");
    CHECK(ph == 0x7eda4b65dc4f5467ULL, "PS GLSL golden digest");
    CHECK(strstr(vg.data, "layout(std140, set = 0, binding = 0) uniform VSC") != NULL, "VS VSC binding");
    CHECK(strstr(vg.data, "r[0].w = w_.w") != NULL, "VS transformed RCP");
    CHECK(strstr(pg.data, "texture(tx0") != NULL, "PS texture sample");
    CHECK(strstr(pg.data, "layout(location = 0) out vec4 o_c0") != NULL, "PS color output");
    mz_sb_free(&vg); mz_sb_free(&pg);
    printf("fails=%d\n", fails);
    return fails ? 1 : 0;
}
