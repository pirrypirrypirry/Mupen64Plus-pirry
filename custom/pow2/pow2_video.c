/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus-Next - pow2_video.c                                       *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/* foir's video output for libretro, in place of its gl_out.c: the frame foir
 * presents is converted to XRGB8888 and handed to the frontend by retro_run().
 * Scaling, filtering and vsync are the frontend's. */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "../../mupen64plus-rdp-foir/src/gl_out.h"
#include "pow2_host.h"

extern bool libretro_swap_buffer;

static uint32_t l_pixels[POW2_VIDEO_MAX_WIDTH * POW2_VIDEO_MAX_HEIGHT];
/* NEON version of the video conversion, same output as the scalar loop */
static inline uint32_t vid_px16(uint32_t p)
{
    uint32_t r = (p >> 11) & 31, g = (p >> 6) & 31, b = (p >> 1) & 31;
    r = (r << 3) | (r >> 2);
    g = (g << 3) | (g >> 2);
    b = (b << 3) | (b >> 2);
    return (r << 16) | (g << 8) | b;
}
static inline uint32_t vid_px32(uint32_t p) { return ((p & 0xff) << 16) | (p & 0xff00) | ((p >> 16) & 0xff); }
static struct pow2_frame l_frame;
static bool l_active, l_widescreen;

bool gl_out_init(void *core, const struct gl_out_params *p)
{
    (void)core;
    l_widescreen = p->widescreen;
    l_active = true;
    return true;
}

void gl_out_shutdown(void)
{
    l_active = false;
}

bool gl_out_active(void) { return l_active; }
void gl_out_set_filter(bool on) { (void)on; }
void gl_out_set_widescreen(bool on) { l_widescreen = on; }
void gl_out_resize(int w, int h) { (void)w; (void)h; }
void gl_out_toggle_fullscreen(void) { }

/* rgba: RGBA8888 (R in the low byte) or, with raw16, the VI's RGBA5551
 * halfwords. screen_w / screen_h: the part of the 4:3 (or 16:9) screen
 * the image covers, for a VI that does not scan out the whole screen. */
void gl_out_present(const void *rgba, bool raw16, int w, int h, float screen_w, float screen_h, void (*pre_swap_cb)(int))
{
    size_t i, n;

    if (!l_active)
        return;

    if (!rgba || w <= 0 || h <= 0)
    {
        /* no image (VI blanked): keep the size, show black */
        if (!l_frame.pixels)
        {
            w = 320;
            h = 240;
        }
        else
        {
            w = (int)l_frame.width;
            h = (int)l_frame.height;
        }
        memset(l_pixels, 0, (size_t)w * (size_t)h * sizeof(uint32_t));
        screen_w = screen_h = 1.0f;
    }
    else
    {
        if (w > POW2_VIDEO_MAX_WIDTH)
            w = POW2_VIDEO_MAX_WIDTH;
        if (h > POW2_VIDEO_MAX_HEIGHT)
            h = POW2_VIDEO_MAX_HEIGHT;
        n = (size_t)w * (size_t)h;

        if (raw16)
        {
            const uint16_t *src = (const uint16_t *)rgba;
            i = 0;
#if defined(__aarch64__)
            {
                const uint16x8_t m31 = vdupq_n_u16(31);
                const uint8x8_t z = vdup_n_u8(0);
                for (; i + 8 <= n; i += 8)
                {
                    uint16x8_t p = vld1q_u16(src + i);
                    uint16x8_t r = vshrq_n_u16(p, 11);
                    uint16x8_t g = vandq_u16(vshrq_n_u16(p, 6), m31);
                    uint16x8_t b = vandq_u16(vshrq_n_u16(p, 1), m31);
                    uint8x8x4_t o;
                    r = vorrq_u16(vshlq_n_u16(r, 3), vshrq_n_u16(r, 2));
                    g = vorrq_u16(vshlq_n_u16(g, 3), vshrq_n_u16(g, 2));
                    b = vorrq_u16(vshlq_n_u16(b, 3), vshrq_n_u16(b, 2));
                    o.val[0] = vmovn_u16(b);
                    o.val[1] = vmovn_u16(g);
                    o.val[2] = vmovn_u16(r);
                    o.val[3] = z;
                    vst4_u8((uint8_t *)(l_pixels + i), o);
                }
            }
#endif
            for (; i < n; i++)
                l_pixels[i] = vid_px16(src[i]);
        }
        else
        {
            const uint32_t *src = (const uint32_t *)rgba;
            i = 0;
#if defined(__aarch64__)
            {
                const uint8x8_t z = vdup_n_u8(0);
                for (; i + 8 <= n; i += 8)
                {
                    uint8x8x4_t c = vld4_u8((const uint8_t *)(src + i)), o;
                    o.val[0] = c.val[2];
                    o.val[1] = c.val[1];
                    o.val[2] = c.val[0];
                    o.val[3] = z;
                    vst4_u8((uint8_t *)(l_pixels + i), o);
                }
            }
#endif
            for (; i < n; i++)
                l_pixels[i] = vid_px32(src[i]);
        }
    }

    l_frame.pixels = l_pixels;
    l_frame.width = (unsigned)w;
    l_frame.height = (unsigned)h;
    l_frame.pitch = (size_t)w * sizeof(uint32_t);
    l_frame.aspect = (l_widescreen ? 16.0f / 9.0f : 4.0f / 3.0f) * screen_w / screen_h;

    if (pre_swap_cb)
        pre_swap_cb(1);
    libretro_swap_buffer = true;
}

const struct pow2_frame *pow2_video_frame(void)
{
    return &l_frame;
}
