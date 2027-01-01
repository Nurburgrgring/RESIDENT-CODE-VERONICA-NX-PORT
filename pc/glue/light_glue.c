/* Vertex and per-pixel lighting, wet surfaces, and tactical aim-only sodium-lamp warm flashlight */
#include "../../decomp/include/ps2/veronica/prog/types.h"
#include "../../decomp/include/ps2/veronica/prog/ps2_NaMatrix.h"
#include "../../decomp/include/ps2/veronica/prog/ps2_Vu1Strip.h"
#include "../../decomp/include/ps2/veronica/prog/main.h"
#include <math.h>
#include "../src/gs/stream.h"
#include "../src/host/tps.h"
#include "pc_rules.h"
#include <stdlib.h>
#include <string.h>
uint64_t SDL_GetTicks(void);
int pc_light_falloff(void);
int pc_light_soft(void);
int pc_light_main(void);
int pc_light_ambient(void);
int pc_light_pixel(void);
int pc_light_wet(void);
void pc_flashlight_config(int* brightness, int* range, int* beam);
int pc_flashlight_enabled(void);
int pc_in_play(const BH_PWORK* p, int scope);
int pc_has_firearm(void);
int pc_extra_lighter_glint(float* x, float* y, float* z);


extern CNK_LIGHTING* pNaCnkCrntLighting;

static int flash_on, flash_made;
static int raining;
int pc_wet_active(void) { return raining && pc_light_wet() > 0; }

#define FLASH_EASE 0.45f
static float flash_dir[3];
static int flash_aimed;
static float flash[16];

/* stream_submit, once per game frame: tactical flashlight turns on strictly while aiming */
void pc_light_frame(void)
{
    int play = pc_in_play(&ply, 0);
    int aiming = play && (ply.mode1 == 1 || (tps_cam_active && g_tps.aiming) || ((sys->pad_ps & 0x10) != 0) || ((sys->pad_on & 0x10) != 0));
    flash_on = aiming && pc_flashlight_enabled();
    flash_made = 0;
    raining = 0;
    for (int i = 0; i < 512 && !raining; i++) raining = (eff[i].flg & 1) && eff[i].id == 100;
}

int pc_flashlight_battery(float* level, int* on)
{
    *level = 1.0f;
    *on = flash_on;
    return 0;
}

int pc_flashlight_lit(void) { return flash_on && plp == &ply && pc_in_play(&ply, 0); }

static void flash_make(void)
{
    const float* m = (const float*)P32(float (*)[16], cam.mtx);
    int brightness, range, beam;
    float a, s, c, o[3], d[3], k;
    flash_made = 1;
    memset(flash, 0, sizeof(flash));
    if (!pc_flashlight_lit()) { flash_aimed = 0; return; }
    pc_flashlight_config(&brightness, &range, &beam);
    a = plp->ay * (3.14159265f / 32768.0f); s = sinf(a); c = cosf(a);
    o[0] = plp->px - s * 4.0f; o[1] = plp->py + 12.0f; o[2] = plp->pz - c * 4.0f;
    if (plp->mode1 == 1 || (tps_cam_active && g_tps.aiming)) {
        NJS_MATRIX mx;
        NJS_VECTOR v = { 0, 0, -1.0f }, vv;
        njUnitMatrix(&mx);
        njRotateXYZ(&mx, plp->wax, plp->ay, 0);
        njCalcVector(&mx, &v, &vv);
        d[0] = vv.x; d[1] = vv.y; d[2] = vv.z;
    } else {
        d[0] = -s * 0.940f; d[1] = -0.342f; d[2] = -c * 0.940f;
    }
    if (flash_aimed) {
        float l;
        for (int i = 0; i < 3; i++) d[i] = flash_dir[i] + (d[i] - flash_dir[i]) * FLASH_EASE;
        l = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (l > 1e-4f) for (int i = 0; i < 3; i++) d[i] /= l;
    }
    memcpy(flash_dir, d, sizeof(flash_dir));
    flash_aimed = 1;
    for (int i = 0; i < 3; i++) {
        flash[i] = m[i] * o[0] + m[4 + i] * o[1] + m[8 + i] * o[2] + m[12 + i];
        flash[4 + i] = m[i] * d[0] + m[4 + i] * d[1] + m[8 + i] * d[2];
    }
    k = 1.0f / sqrtf(flash[4] * flash[4] + flash[5] * flash[5] + flash[6] * flash[6]);
    flash[4] *= k; flash[5] *= k; flash[6] *= k;
    flash[3] = 1.0f;
    flash[7] = (float)range;
    k = brightness / 100.0f * 1.85f;   /* warm sodium-lamp (DNaT) amber-yellow ~2000K */
    flash[8] = 1.0f * k; flash[9] = 0.58f * k; flash[10] = 0.16f * k;
    flash[11] = (0.35f * range) * (0.35f * range);
    flash[12] = cosf(beam * 0.6f * 3.14159265f / 180.0f); flash[13] = cosf(beam * 3.14159265f / 180.0f);
    flash[14] = 0.15f; flash[15] = 60.0f;
}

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
    if (!flash_made) flash_make();
    memcpy(s + 88, flash, sizeof(flash));
    return stream_light_set(s);
}

int pc_flash_light(float* out)
{
    if (!flash_made) flash_make();
    memcpy(out, flash, sizeof(flash));
    return flash[3] > 0.0f;
}

int pc_light_points(float* out, int max)
{
    const CNK_LIGHT* l = P32(struct CNK_LIGHT *, pNaCnkCrntLighting->pLightTop);
    int n = 0;
    float gx, gy, gz;
    for (int k = 0; k < pNaCnkCrntLighting->lLightMax && n < max; k++, l++) {
        if (!l->ulState || l->ulMode == 0 || !(l->fFarRR > 0.0f)) continue;
        float* o = out + 8 * n++;
        o[0] = l->fCx; o[1] = l->fCy; o[2] = l->fCz; o[3] = l->fFarRR;
        o[4] = l->fR; o[5] = l->fG; o[6] = l->fB; o[7] = l->fNearRR;
    }
    /* Small warm flickering dynamic glint on uncollected extra lighter: 1.5s interval, 400ms burn */
    if (n < max && pc_extra_lighter_glint(&gx, &gy, &gz)) {
        uint32_t ms = SDL_GetTicks();
        uint32_t phase = ms % 1900u;   /* 1500 ms off + 400 ms on */
        if (phase >= 1500u) {
            float t = (phase - 1500u) / 400.0f;
            float env = sinf(t * 3.14159265f);   /* smooth rise and fade */
            float flicker = 0.85f + 0.15f * sinf(ms * 0.09f);
            float intensity = env * flicker * 1.4f;
            float* o = out + 8 * n++;
            o[0] = gx; o[1] = gy; o[2] = gz; o[3] = 14.0f * 14.0f;   /* small 14-unit radius */
            o[4] = 1.0f * intensity; o[5] = 0.65f * intensity; o[6] = 0.22f * intensity;
            o[7] = 1.0f;
        }
    }
    return n;
}
