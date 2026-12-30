#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
/*
 * mupen64plus-rdp-foir - vi.c
 *
 * Copyright (C) 2026 foir contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "vi.h"
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(FOIR_NEON)
#include <arm_neon.h>
#endif

/* no VI filters (anti-aliasing, divot, gamma, dither): crop to the active region and expand to RGBA8888 */
static void row16(const struct rdp *r, uint32_t base, int w, uint32_t *dst)
{
    int x = 0;
#if defined(FOIR_NEON) && FOIR_HALF_XOR == 1
    base &= RDRAM_MASK >> 1;
    /* pixel i lives at host halfword i ^ 1; consume an even-aligned run with vector loads */
    if (((base + (uint32_t)w + 16) << 1) <= r->rdram_size) {
        const uint16_t *h = (const uint16_t *)r->rdram;
        for (; x < w && ((base + (uint32_t)x) & 1); x++) {
            uint16_t p = h[(base + (uint32_t)x) ^ 1];
            uint32_t cr = (p >> 11) & 31, cg = (p >> 6) & 31, cb = (p >> 1) & 31;
            cr = (cr << 3) | (cr >> 2); cg = (cg << 3) | (cg >> 2); cb = (cb << 3) | (cb >> 2);
            dst[x] = 0xff000000u | (cb << 16) | (cg << 8) | cr;
        }
        for (; x + 8 <= w; x += 8) {
            uint16x8_t p = vrev32q_u16(vld1q_u16(h + base + (uint32_t)x));
            uint16x8_t r5 = vshrq_n_u16(p, 11);
            uint16x8_t g5 = vandq_u16(vshrq_n_u16(p, 6), vdupq_n_u16(31));
            uint16x8_t b5 = vandq_u16(vshrq_n_u16(p, 1), vdupq_n_u16(31));
            uint8x8x4_t o;
            o.val[0] = vmovn_u16(vorrq_u16(vshlq_n_u16(r5, 3), vshrq_n_u16(r5, 2)));
            o.val[1] = vmovn_u16(vorrq_u16(vshlq_n_u16(g5, 3), vshrq_n_u16(g5, 2)));
            o.val[2] = vmovn_u16(vorrq_u16(vshlq_n_u16(b5, 3), vshrq_n_u16(b5, 2)));
            o.val[3] = vdup_n_u8(0xff);
            vst4_u8((uint8_t *)(dst + x), o);
        }
    }
#endif
    for (; x < w; x++) {
        uint16_t p = rdram_rd16(r, base + (uint32_t)x);
        uint32_t cr = (p >> 11) & 31, cg = (p >> 6) & 31, cb = (p >> 1) & 31;
        cr = (cr << 3) | (cr >> 2); cg = (cg << 3) | (cg >> 2); cb = (cb << 3) | (cb >> 2);
        dst[x] = 0xff000000u | (cb << 16) | (cg << 8) | cr;
    }
}

static void row16_raw(const struct rdp *r, uint32_t base, int w, uint16_t *dst)
{
    int x = 0;
    base &= RDRAM_MASK >> 1;
#if defined(FOIR_NEON) && FOIR_HALF_XOR == 1
    if (((base + (uint32_t)w + 16) << 1) <= r->rdram_size) {
        const uint16_t *h = (const uint16_t *)r->rdram;
        for (; x < w && ((base + (uint32_t)x) & 1); x++) dst[x] = h[(base + (uint32_t)x) ^ 1];
        for (; x + 8 <= w; x += 8) vst1q_u16(dst + x, vrev32q_u16(vld1q_u16(h + base + (uint32_t)x)));
    }
#endif
    for (; x < w; x++) dst[x] = rdram_rd16(r, base + (uint32_t)x);
}

static void row32(const struct rdp *r, uint32_t base, int w, uint32_t *dst)
{
    int x = 0;
#if defined(FOIR_NEON)
    base &= RDRAM_MASK >> 2;
    if (((base + (uint32_t)w + 4) << 2) <= r->rdram_size) {
        const uint32_t *p = (const uint32_t *)r->rdram + base;
        const uint8x16_t alpha = vreinterpretq_u8_u32(vdupq_n_u32(0xff000000u));
        for (; x + 4 <= w; x += 4) {
            uint8x16_t v = vrev32q_u8(vreinterpretq_u8_u32(vld1q_u32(p + x)));
            vst1q_u32(dst + x, vreinterpretq_u32_u8(vorrq_u8(v, alpha)));
        }
    }
#endif
    for (; x < w; x++) {
        uint32_t p = rdram_rd32(r, base + (uint32_t)x);
        dst[x] = 0xff000000u | (((p >> 8) & 0xff) << 16) | (((p >> 16) & 0xff) << 8) | (p >> 24);
    }
}

void vi_render(const struct rdp *r, const struct vi_regs *regs, struct vi_frame *out)
{
    vi_render_ex(r, regs, out, false);
}

bool vi_scan_range(const struct vi_regs *regs, uint32_t *lo, uint32_t *hi)
{
    int type = regs->status & 3;
    int hstart = (regs->h_start >> 16) & 0x3ff, hend = regs->h_start & 0x3ff;
    int vstart = (regs->v_start >> 16) & 0x3ff, vend = regs->v_start & 0x3ff;
    int xscale = regs->x_scale & 0xfff, yscale = regs->y_scale & 0xfff;
    int stride = (int)(regs->width & 0xfff);
    if (type < 2 || hend <= hstart || vend <= vstart || xscale == 0 || yscale == 0 || stride == 0) return false;
    int w = ((hend - hstart) * xscale) >> 10;
    int h = (((vend - vstart) >> 1) * yscale) >> 10;
    if (w <= 0 || h <= 0) return false;
    if (h > VI_MAX_H) h = VI_MAX_H;
    uint32_t bpp = type == 3 ? 4 : 2, origin = regs->origin & 0xffffff;
    *lo = origin;
    *hi = origin + (uint32_t)stride * bpp * (uint32_t)(h + 1);      /* one more row: the weave / filters read a neighbour */
    return true;
}

/* convert the VI lines in bands on helper threads */
struct vib_job {
    const struct rdp *r;
    const struct vi_filter_ctx *fc;
    uint8_t *base;
    size_t px;
    uint32_t origin;
    int stride, cx, cy, ow, oh, type, field;
    bool raw, filt, fieldhack;
};
#define VIB_BAND 8
static struct vib_job g_vj;
static atomic_int g_vnext;
/* mode 1: idle workers help */
static atomic_int g_vaktiv, g_vfertig;
static int g_vmodus;
void mt_vi_wake(void *mt);
static int g_vnbands, g_vactive, g_vhelfer = -1;
static unsigned g_vgen;
static pthread_mutex_t g_vmx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_vcv = PTHREAD_COND_INITIALIZER, g_vdone = PTHREAD_COND_INITIALIZER;

static void vib_rows(const struct vib_job *j, uint8_t *base, int y0, int y1)
{
    for (int y = y0; y < y1; y++) {
        int yy = y + j->cy;
        if (j->fieldhack && (yy & 1) != j->field) continue;
        uint8_t *dst = base + (size_t)y * (size_t)j->ow * j->px;
        if (j->raw) row16_raw(j->r, (j->origin >> 1) + (uint32_t)(yy * j->stride + j->cx), j->ow, (uint16_t *)dst);
        else if (j->filt) vi_filter_row(j->r, j->fc, yy, j->cx, j->ow, (uint32_t *)dst);
        else if (j->type == 2)
            row16(j->r, (j->origin >> 1) + (uint32_t)(yy * j->stride + j->cx), j->ow, (uint32_t *)dst);
        else row32(j->r, (j->origin >> 2) + (uint32_t)(yy * j->stride + j->cx), j->ow, (uint32_t *)dst);
    }
}
static void vib_work(void)
{
    int b;
    while ((b = atomic_fetch_add(&g_vnext, 1)) < g_vnbands) {
        int y1 = (b + 1) * VIB_BAND; if (y1 > g_vj.oh) y1 = g_vj.oh;
        vib_rows(&g_vj, g_vj.base, b * VIB_BAND, y1);
        atomic_fetch_add_explicit(&g_vfertig, 1, memory_order_release);
    }
}
/* called from the idle loop of the workers (mt.c), returns 1 if there was something to do */
int vi_bands_pending(void) { return atomic_load_explicit(&g_vaktiv, memory_order_acquire); }
int vi_bands_help(void)
{
    if (!atomic_load_explicit(&g_vaktiv, memory_order_acquire)) return 0;
    vib_work();
    return 1;
}
static void *vib_thread(void *arg)
{
    unsigned seen = 0; (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_vmx);
        while (g_vgen == seen) pthread_cond_wait(&g_vcv, &g_vmx);
        seen = g_vgen;
        pthread_mutex_unlock(&g_vmx);
        vib_work();
        pthread_mutex_lock(&g_vmx);
        if (--g_vactive == 0) pthread_cond_signal(&g_vdone);
        pthread_mutex_unlock(&g_vmx);
    }
    return NULL;
}
static void vib_init(void)
{
    int n = 1;     /* 1 = idle workers help */
    if (n < 0) n = 0;
    if (n > 3) n = 3;
    g_vmodus = n;
    if (n == 1) {                      /* no extra threads */
        g_vhelfer = 1;
        return;
    }
    n = n == 2 ? 2 : n;
    int ok = 0;
    for (int i = 0; i < n; i++) {
        pthread_t t;
        if (pthread_create(&t, NULL, vib_thread, NULL) != 0) break;
        cpu_set_t cs;
        CPU_ZERO(&cs);
        CPU_SET(0, &cs);
        CPU_SET(1, &cs);
        CPU_SET(2, &cs);
        pthread_setaffinity_np(t, sizeof cs, &cs);
        pthread_setname_np(t, "foir-vi");
        pthread_detach(t);
        ok++;
    }
    g_vhelfer = ok;
}
static void vib_run(const struct vib_job *j)
{
    g_vj = *j;
    g_vnbands = (j->oh + VIB_BAND - 1) / VIB_BAND;
    if (g_vmodus == 1) {
        atomic_store(&g_vfertig, 0);
        atomic_store(&g_vnext, 0);
        atomic_store_explicit(&g_vaktiv, 1, memory_order_release);
        if (j->r->mt) mt_vi_wake(j->r->mt);
        vib_work();
        while (atomic_load_explicit(&g_vfertig, memory_order_acquire) < g_vnbands) __asm__ volatile("yield");
        atomic_store_explicit(&g_vaktiv, 0, memory_order_release);
        goto pruef;
    }
    atomic_store(&g_vnext, 0);
    pthread_mutex_lock(&g_vmx);
    g_vactive = g_vhelfer;
    g_vgen++;
    pthread_cond_broadcast(&g_vcv);
    pthread_mutex_unlock(&g_vmx);
    vib_work();
    pthread_mutex_lock(&g_vmx);
    while (g_vactive > 0) pthread_cond_wait(&g_vdone, &g_vmx);
    pthread_mutex_unlock(&g_vmx);
pruef:
}

void vi_render_ex(const struct rdp *r, const struct vi_regs *regs, struct vi_frame *out, bool allow_raw16)
{
    int type = regs->status & 3;
    out->valid = false;
    out->raw16 = false;
    out->width = out->height = 0;
    out->screen_w = out->screen_h = 1.0f;

    int hstart = (regs->h_start >> 16) & 0x3ff, hend = regs->h_start & 0x3ff;
    int vstart = (regs->v_start >> 16) & 0x3ff, vend = regs->v_start & 0x3ff;
    int xscale = regs->x_scale & 0xfff, yscale = regs->y_scale & 0xfff;
    int stride = (int)(regs->width & 0xfff);

    if (type < 2 || hend <= hstart || vend <= vstart || xscale == 0 || yscale == 0 || stride == 0)
        return;

    int w = ((hend - hstart) * xscale) >> 10;
    int h = (((vend - vstart) >> 1) * yscale) >> 10;
    if (w <= 0 || h <= 0) return;
    {
        int hscr = hend - hstart, vlines = (vend - vstart) >> 1;
        float fw = hscr / 640.0f, fh = vlines / (vlines > 250 ? 288.0f : 240.0f);
        out->screen_w = fw >= 0.94f ? 1.0f : (fw < 0.25f ? 0.25f : fw);
        out->screen_h = fh >= 0.94f ? 1.0f : (fh < 0.25f ? 0.25f : fh);
    }
    if (w > VI_MAX_W) w = VI_MAX_W;
    if (h > VI_MAX_H) h = VI_MAX_H;

    /* display-only overscan crop: fewer columns / lines are converted, nothing else changes */
    int cx = 0, cy = 0;
    if (r->cfg.crop_h) { cx = VI_CROP_H * (w >= 512 ? 2 : 1); if (w - 2 * cx < 32) cx = 0; }
    if (r->cfg.crop_v) { cy = VI_CROP_V * (h >= 360 ? 2 : 1); if (h - 2 * cy < 32) cy = 0; }
    const int ow = w - 2 * cx, oh = h - 2 * cy;

    uint32_t origin = regs->origin & 0xffffff;
    /* InterlaceHack: a buffer the game draws one field at a time holds one fresh field and the previous one's rows in between; weaving would show both,
     * so keep the fresh rows where they are and interpolate the others from them. Only for a buffer scanned out row by row (a VI stride wider than the
     * buffer skips rows: it already shows one field) and only while it is drawn in fields (the scissor's field bit is state, not a property of the frame) */
    int field = 0, roff = 0;
    const struct fld_buf *fb = r->cfg.interlace_hack && (regs->status & 0x40) && h >= 2 ? rdp_fld_find(r, origin, &roff) : NULL;
    const bool fieldhack = fb && stride <= fb->width;
    if (fieldhack) field = (fb->odd ^ roff) & 1;
    struct vi_filter_ctx fc;
    const bool any_opt = r->cfg.vi_aa || r->cfg.vi_divot || r->cfg.vi_dedither || r->cfg.vi_gamma;
    const bool filt = any_opt && vi_filter_setup(r, regs, &fc);
    const bool raw = allow_raw16 && type == 2 && !filt;
    const size_t px = raw ? 2 : 4;
    uint8_t *base = (uint8_t *)out->pixels;
#define ROWP(y) (base + (size_t)(y) * (size_t)ow * px)
#define CONV(sy, dst) do { \
        if (raw) row16_raw(r, (origin >> 1) + (uint32_t)((sy) * stride + cx), ow, (uint16_t *)(dst)); \
        else if (filt) vi_filter_row(r, &fc, (sy), cx, ow, (uint32_t *)(dst)); \
        else if (type == 2) row16(r, (origin >> 1) + (uint32_t)((sy) * stride + cx), ow, (uint32_t *)(dst)); \
        else row32(r, (origin >> 2) + (uint32_t)((sy) * stride + cx), ow, (uint32_t *)(dst)); } while (0)
    if (g_vhelfer < 0) vib_init();
    if (g_vhelfer > 0 && oh >= 2 * VIB_BAND) {
        struct vib_job j = { r, &fc, base, px, origin, stride, cx, cy, ow, oh, type, field, raw, filt, fieldhack };
        vib_run(&j);
    } else
    for (int y = 0; y < oh; y++) {
        int yy = y + cy;       /* line of the uncropped image */
        if (!fieldhack || (yy & 1) == field) CONV(yy, ROWP(y));
    }
    if (fieldhack) {
        /* the other lines: the mean of the fresh lines above and below (at the edge of the image, or of the crop, the one that exists) */
        uint8_t edge[2][VI_MAX_W * 4];
        for (int y = 0; y < oh; y++) {
            int yy = y + cy;
            if ((yy & 1) == field) continue;
            const uint8_t *up = NULL, *dn = NULL;
            if (yy >= 1)     { if (y >= 1)       up = ROWP(y - 1); else { CONV(yy - 1, edge[0]); up = edge[0]; } }
            if (yy + 1 < h)  { if (y + 1 < oh)   dn = ROWP(y + 1); else { CONV(yy + 1, edge[1]); dn = edge[1]; } }
            uint8_t *d = ROWP(y);
            if (!up) up = dn;
            if (!dn) dn = up;
            if (raw) {
                const uint16_t *a = (const uint16_t *)up, *b = (const uint16_t *)dn; uint16_t *o = (uint16_t *)d;
                for (int x = 0; x < ow; x++) o[x] = (uint16_t)((a[x] & b[x]) + (((a[x] ^ b[x]) & 0xf7bcu) >> 1));   /* per 5-bit channel, alpha bit kept by the and */
            } else {
                const uint32_t *a = (const uint32_t *)up, *b = (const uint32_t *)dn; uint32_t *o = (uint32_t *)d;
                for (int x = 0; x < ow; x++) o[x] = (a[x] & b[x]) + (((a[x] ^ b[x]) & 0xfefefefeu) >> 1);
            }
        }
    }
#undef CONV
#undef ROWP
    out->raw16 = raw;
    out->width = ow;
    out->height = oh;
    out->valid = true;
}
