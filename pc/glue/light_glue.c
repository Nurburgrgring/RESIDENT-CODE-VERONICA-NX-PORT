/* Vertex and per-pixel lighting, wet surfaces (flashlight removed in favor of quick lighter) */
#include "../../decomp/include/ps2/veronica/prog/types.h"
#include "../../decomp/include/ps2/veronica/prog/ps2_NaMatrix.h"
#include "../../decomp/include/ps2/veronica/prog/ps2_Vu1Strip.h"
#include "../../decomp/include/ps2/veronica/prog/main.h"
#include <math.h>
#include "../src/gs/stream.h"
#include "pc_rules.h"
#include <stdlib.h>
#include <string.h>

int pc_light_falloff(void);
int pc_light_soft(void);
int pc_light_main(void);
int pc_light_ambient(void);
int pc_light_pixel(void);
int pc_light_wet(void);

extern CNK_LIGHTING* pNaCnkCrntLighting;

static int raining;
int pc_wet_active(void) { return raining && pc_light_wet() > 0; }

void pc_light_frame(void)
{
    raining = 0;
    for (int i = 0; i < 512 && !raining; i++) raining = (eff[i].flg & 1) && eff[i].id == 100;
}

int pc_flashlight_battery(float* level, int* on)
{
    *level = 1.0f;
    *on = 0;
    return 0;
}

int pc_flashlight_lit(void) { return 0; }

static int options(void) { return pc_light_falloff() || pc_light_soft() > 0 || pc_light_main() != 100; }

int pc_light_on(void) { return options() || pc_light_pixel(); }

void pc_light_ambient_scale(const VU1_COLOR* in, VU1_COLOR* out)
{
    const float k = pc_light_ambient() / 100.0f;
    *out = *in;
    out->fR *= k; out->fG *= k; out->fB *= k;
}

static float (*vnorm)[4];
static int nvnorm, chunk_lights;

static void vnorm_grow(int n)
{
    if (n <= nvnorm) return;
    vnorm = realloc(vnorm, (size_t)n * sizeof(*vnorm));
    memset(vnorm + nvnorm, 0, (size_t)(n - nvnorm) * sizeof(*vnorm));
    nvnorm = n;
}

void pc_light_relight(const float* in, int stride, int nofs, VU1_STRIP_BUF* out, int first, int n, int max_lights)
{
    const float* m = (const float*)pNaMatMatrixStuckPtr;
    const float wrap = pc_light_soft() / 100.0f;
    const float main_k = pc_light_main() / 100.0f;
    const int smooth = pc_light_falloff(), relight = options(), pixel = pc_light_pixel();
    const int nl = pNaCnkCrntLighting->lLightMax < max_lights ? pNaCnkCrntLighting->lLightMax : max_lights;
    chunk_lights = nl;
    if (pixel) vnorm_grow(first + n);
    for (int i = 0; i < n; i++, in += stride, out++) {
        const float* s = in + nofs;
        const float nv[3] = { m[0] * s[0] + m[4] * s[1] + m[8] * s[2], m[1] * s[0] + m[5] * s[1] + m[9] * s[2], m[2] * s[0] + m[6] * s[1] + m[10] * s[2] };
        if (relight) {
            const float p[3] = { out->fVx, out->fVy, out->fVz };
            float rgb[3];
            pc_light_vertex(P32(struct CNK_LIGHT *, pNaCnkCrntLighting->pLightTop), nl, p, nv, wrap, smooth, main_k, rgb);
            out->fIr = rgb[0]; out->fIg = rgb[1]; out->fIb = rgb[2];
        }
        if (pixel) { float* v = vnorm[first + i]; v[0] = nv[0]; v[1] = nv[1]; v[2] = nv[2]; v[3] = 1.0f; }
    }
}

void pc_light_forget(int first, int n)
{
    if (!pc_light_pixel()) return;
    vnorm_grow(first + n);
    for (int i = 0; i < n; i++) vnorm[first + i][3] = 0.0f;
}

int pc_light_normal(int idx, float n[3])
{
    if (idx < 0 || idx >= nvnorm || vnorm[idx][3] == 0.0f) return 0;
    n[0] = vnorm[idx][0]; n[1] = vnorm[idx][1]; n[2] = vnorm[idx][2];
    return 1;
}

uint32_t pc_light_set(int color_mode)
{
    float s[STREAM_LSET];
    const CNK_LIGHT* l = P32(struct CNK_LIGHT *, pNaCnkCrntLighting->pLightTop);
    int nl = chunk_lights > 6 ? 6 : chunk_lights;
    if (!pc_light_pixel() || color_mode == 1 || color_mode == 2) return 0;
    memset(s, 0, sizeof(s));
    s[0] = (float)color_mode; s[1] = (float)nl;
    s[4] = vu1Ambient.fR; s[5] = vu1Ambient.fG; s[6] = vu1Ambient.fB;
    s[8] = vu1Diffuse.fR; s[9] = vu1Diffuse.fG; s[10] = vu1Diffuse.fB;
    s[12] = vu1Specula.fR; s[13] = vu1Specula.fG; s[14] = vu1Specula.fB;
    if (pc_wet_active()) {
        const float* m = (const float*)P32(float (*)[16], cam.mtx);
        float k = 1.0f / sqrtf(m[4] * m[4] + m[5] * m[5] + m[6] * m[6]);
        s[2] = pc_light_wet() / 100.0f;
        s[7] = m[4] * k; s[11] = m[5] * k; s[15] = m[6] * k;
    }
    for (int k = 0; k < nl; k++, l++) {
        float* o = s + 16 + 12 * k;
        o[0] = l->fCx; o[1] = l->fCy; o[2] = l->fCz; o[3] = !l->ulState ? -1.0f : l->ulMode == 0 ? 0.0f : 1.0f;
        o[4] = l->fNearRR; o[5] = l->fFarRR; o[6] = l->fI;
        o[8] = l->fR; o[9] = l->fG; o[10] = l->fB;
    }
    return stream_light_set(s);
}

int pc_flash_light(float* out)
{
    memset(out, 0, 16 * sizeof(float));
    return 0;
}

int pc_light_points(float* out, int max)
{
    const CNK_LIGHT* l = P32(struct CNK_LIGHT *, pNaCnkCrntLighting->pLightTop);
    int n = 0;
    for (int k = 0; k < pNaCnkCrntLighting->lLightMax && n < max; k++, l++) {
        if (!l->ulState || l->ulMode == 0 || !(l->fFarRR > 0.0f)) continue;
        float* o = out + 8 * n++;
        o[0] = l->fCx; o[1] = l->fCy; o[2] = l->fCz; o[3] = l->fFarRR;
        o[4] = l->fR; o[5] = l->fG; o[6] = l->fB; o[7] = l->fNearRR;
    }
    return n;
}
