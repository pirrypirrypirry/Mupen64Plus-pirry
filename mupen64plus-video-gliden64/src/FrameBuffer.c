/* The frame buffer list: the buffers the game draws into, in their fixed
 * slots, made, found, cut and dropped as the colour image moves; the
 * overscan buffer; and what the VI shows, drawn into the window. C89. */
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "FrameBuffer.h"
#include "StereoFrames.h"
#include "gSP.h"
#include "DepthBuffer.h"
#include "N64.h"
#include "RSP.h"
#include "RDP.h"
#include "gDP.h"
#include "VI.h"
#include "Config.h"
#include "PostProcessor.h"
#include "FrameBufferInfo.h"
#include "TexrectDrawer.h"
#include "DisplayWindow.h"
#include "gli_framebuffer.h"
#include "gli_textures.h"
#include "gli_combiner.h"
#include "gli_drawer.h"

#include "BufferCopy/ColorBufferToRDRAM.h"
#include "BufferCopy/DepthBufferToRDRAM.h"
#include "BufferCopy/RDRAMtoColorBuffer.h"

#include "Graphics/gli_context.h"
#include "Graphics/VulkanContext/vk_device.h"
#include "Graphics/VulkanContext/vk_ContextImpl.h"
static u32 pow2_sfb_gezeigt[4] = { 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu };   /* LRU without duplicates */
static void sfb_gezeigt_merken(u32 adr)
{
	int i, k = 3;
	for (i = 0; i < 4; ++i) if (pow2_sfb_gezeigt[i] == adr) { k = i; break; }
	for (i = k; i > 0; --i) pow2_sfb_gezeigt[i] = pow2_sfb_gezeigt[i - 1];
	pow2_sfb_gezeigt[0] = adr;
}
extern int pow2_rdram_bootcode(u32 adr, u32 len) __attribute__((weak));   /* savestates.c */

#define BIND_FB(_target, _name) gli_ctx.ops->bindFramebuffer(gli_ctx.impl, (_target), (_name))
#define CLEAR_COLOR() gli_ctx.ops->clearColorBuffer(gli_ctx.impl, 0.0f, 0.0f, 0.0f, 0.0f)

/* The overscan buffer: what the VI shows is drawn into it, and it into the
 * window cut by the overscan */
typedef struct overscan_buffer
{
	s32 hOffset;
	s32 vOffset;
	f32 scale;
	u32 drawingWidth;
	u32 bufferWidth;
	u32 bufferHeight;
	int enabled;

	u32 FBO;
	gli_tex *pTexture;
} overscan_buffer;

/* the buffers live in fixed slots; the C list keeps their order */
static gli_fb_list s_fbs;
static FrameBuffer s_storage[GLI_FB_MAX];
static FrameBuffer *s_pCurrent;
static FrameBuffer *s_pCopy;
static overscan_buffer s_overscan = { 0, 0, 1.0f, 0, 0, 0, 0, 0, NULL };
static gli_vi_state s_rdpUpdate;

extern uint32_t RemoveFBBlackBars;

#define SLOT(_slot) (&s_storage[_slot])
#define AT(_pos) SLOT(gli_fb_list_at(&s_fbs, _pos))
#define OLDEST() AT(s_fbs.count - 1)

/* Buffers created at the depth address: is their color content ever needed? If not, the copy from
 * RDRAM can be skipped. Tracked per slot, until the slot is used again. */
/* 0 = nothing, 1 = open, 2 = needed, 3 = completely covered by the first draw, 4 = skipped */
static u8 s_r2cf[GLI_FB_MAX];
static u8 s_r2cf_erst[GLI_FB_MAX], s_r2cf_k[GLI_FB_MAX];
static u32 s_r2cf_ka[8], s_r2cf_kw[8], s_r2cf_folge[8], s_r2cf_max[8], s_r2cf_kn;
/* skipped, done later, too late, covered, tile, background */
static unsigned s_r2cf_weg_offen;
static FrameBuffer *list_find(u32 _startAddress);
static FrameBuffer *list_get(u32 _startAddress);
static void r2cf_nachholen(FrameBuffer *p)
{
	static int innen;
	extern void gli_r2cb_nachholen(struct FrameBuffer *);
	if (innen) { return; }   /* called again while copying, only count it */
	innen = 1;
	gli_texrect_draw();   /* flush the collected rectangles first */
	/* never put this copy into the texrect batch */
	{ extern bool gli_drawer_get_background_mode(void); extern void gli_drawer_set_background_mode(bool);
		bool bg = gli_drawer_get_background_mode(); if (bg) gli_drawer_set_background_mode(0);
		gli_r2cb_nachholen(p);
		if (bg) gli_drawer_set_background_mode(1); }
	gDP.changed |= CHANGED_TMEM;   /* don't leave the copy texture bound */
	innen = 0;
}
static void r2cf_ende(u32 slot)
{
	u32 k = s_r2cf_k[slot];
	if (!s_r2cf[slot]) return;
	if (s_r2cf[slot] == 4 && s_r2cf_weg_offen) s_r2cf_weg_offen--;
	if (s_r2cf[slot] == 1 || s_r2cf[slot] == 3 || s_r2cf[slot] == 4) {
		if (k < 8 && ++s_r2cf_folge[k] > s_r2cf_max[k])
			s_r2cf_max[k] = s_r2cf_folge[k];
	}
	s_r2cf[slot] = 0;
}
static int r2cf_vormerken(FrameBuffer *p, u32 adr, u32 w)
{
	u32 slot = (u32)(p - s_storage), k;
	for (k = 0; k < s_r2cf_kn; k++) if (s_r2cf_ka[k] == adr && s_r2cf_kw[k] == w) break;
	if (k == s_r2cf_kn) {
		if (s_r2cf_kn < 8) {
			s_r2cf_ka[k] = adr;
			s_r2cf_kw[k] = w;
			s_r2cf_folge[k] = s_r2cf_max[k] = 0;
			s_r2cf_kn++;
		} else
			k = 8;
	}
	s_r2cf[slot] = 1;
	s_r2cf_erst[slot] = 0;
	s_r2cf_k[slot] = (u8)k;
	if (k < 8 && s_r2cf_folge[k] >= 60 &&
	    config.graphics2D.enableNativeResTexrects == 0) { /* never skip with native resolution texrects */
		s_r2cf[slot] = 4;
		s_r2cf_weg_offen++;
		return 1;
	}
	return 0;
}
void pow2_r2cf_bedarf(const void *pv, int grund)   /* pv: FrameBuffer or gli_fb (first member), NULL = current buffer */
{
	const FrameBuffer *p = pv ? (const FrameBuffer *)pv : s_pCurrent; u32 slot, k;
	if (p == NULL || p < s_storage || p >= s_storage + GLI_FB_MAX) return;
	slot = (u32)(p - s_storage);
	if (s_r2cf[slot] == 4) {   /* was skipped, copy it before it is used */
		if (s_r2cf_weg_offen) s_r2cf_weg_offen--;
		s_r2cf[slot] = 1;   /* set this before copying, the function may be called again */
		if (grund != 9) r2cf_nachholen((FrameBuffer *)p);
	}
	if (s_r2cf[slot] != 1) return;
	s_r2cf[slot] = 2;
	for (k = 0; k < s_r2cf_kn; k++) s_r2cf_folge[k] = 0;
}
/* bounding box of the drawn content per buffer (draw area within the scissor), used to cut the
 * black border */
static f32 s_ir[GLI_FB_MAX][4]; static u8 s_ir_da[GLI_FB_MAX];
static int s_ir_an = 1, s_ir_hat, s_ir_gleich;
static s32 s_ir_akt[4], s_ir_kand[4];
unsigned long long pow2_irz[6];   /* frames, with a box, cut, changes, rejected, marks */
static void inhalt_merken(int art, s32 ulx, s32 uly, s32 lrx, s32 lry)
{
	FrameBuffer *p = s_pCurrent;
	u32 slot;
	f32 x0, y0, x1, y1;
	if (!s_ir_an || p == NULL || p < s_storage || p >= s_storage + GLI_FB_MAX) return;
	if (art == 0) {
		const f32 sx = gSP.viewport.vscale[0] < 0 ? -gSP.viewport.vscale[0] : gSP.viewport.vscale[0];
		const f32 sy = gSP.viewport.vscale[1] < 0 ? -gSP.viewport.vscale[1] : gSP.viewport.vscale[1];
		x0 = gSP.viewport.vtrans[0] - sx; x1 = gSP.viewport.vtrans[0] + sx;
		y0 = gSP.viewport.vtrans[1] - sy; y1 = gSP.viewport.vtrans[1] + sy;
	} else {
		if (art == 1 && gDP.otherMode.cycleType == G_CYC_FILL) {
			f32 c[4]; gli_gDPGetFillColor(c);
			if (c[0] < 0.04f && c[1] < 0.04f && c[2] < 0.04f)
				return; /* a black fill is a clear or a border, no content */
		}
		x0 = (f32)ulx;
		y0 = (f32)uly;
		x1 = (f32)lrx;
		y1 = (f32)lry;
	}
	if (x0 < gDP.scissor.ulx) x0 = gDP.scissor.ulx;
	if (y0 < gDP.scissor.uly) y0 = gDP.scissor.uly;
	if (x1 > gDP.scissor.lrx) x1 = gDP.scissor.lrx;
	if (y1 > gDP.scissor.lry) y1 = gDP.scissor.lry;
	if (x1 <= x0 || y1 <= y0) return;
	slot = (u32)(p - s_storage);
	if (!s_ir_da[slot]) {
		s_ir[slot][0] = x0;
		s_ir[slot][1] = y0;
		s_ir[slot][2] = x1;
		s_ir[slot][3] = y1;
		s_ir_da[slot] = 1;
	} else {
		if (x0 < s_ir[slot][0]) s_ir[slot][0] = x0;
		if (y0 < s_ir[slot][1]) s_ir[slot][1] = y0;
		if (x1 > s_ir[slot][2]) s_ir[slot][2] = x1;
		if (y1 > s_ir[slot][3]) s_ir[slot][3] = y1;
	}
	pow2_irz[5]++;
}
/* Cut src (buffer pixels * scale) to the content box. Growing is applied at once, shrinking after
 * 30 equal frames. */
static void inhalt_zuschnitt(FrameBuffer *pb, s32 *src)
{
	const u32 slot = (u32)(pb - s_storage);
	const f32 sc = pb->fb.m_scale;
	const s32 tol = (s32)(2 * sc + 0.5f);
	s32 b[4]; int i;
	if (!s_ir_an || pb < s_storage || pb >= s_storage + GLI_FB_MAX) return;
	pow2_irz[0]++;
	if (s_ir_da[slot]) {
		s_ir_da[slot] = 0; pow2_irz[1]++;
		for (i = 0; i < 4; i++) b[i] = (s32)(s_ir[slot][i] * sc + (i < 2 ? 0.f : 0.5f));
		if (b[0] < src[0]) b[0] = src[0];
		if (b[1] < src[1]) b[1] = src[1];
		if (b[2] > src[2]) b[2] = src[2];
		if (b[3] > src[3]) b[3] = src[3];
		if ((b[2] - b[0]) * 2 < (src[2] - src[0]) || (b[3] - b[1]) * 2 < (src[3] - src[1])) pow2_irz[4]++;
		else {
			if (!s_ir_hat || b[0] < s_ir_akt[0] - tol || b[1] < s_ir_akt[1] - tol ||
			    b[2] > s_ir_akt[2] + tol || b[3] > s_ir_akt[3] + tol) {
				for (i = 0; i < 4; i++) s_ir_akt[i] = s_ir_kand[i] = b[i];
				s_ir_hat = 1;
				s_ir_gleich = 0;
				pow2_irz[3]++;
			} else {
				int gleich = 1;
				for (i = 0; i < 4; i++) if (b[i] < s_ir_kand[i] - tol || b[i] > s_ir_kand[i] + tol) gleich = 0;
				if (!gleich) { for (i = 0; i < 4; i++) s_ir_kand[i] = b[i]; s_ir_gleich = 0; }
				else if (++s_ir_gleich == 30) {
					int anders = 0;
					for (i = 0; i < 4; i++) if (s_ir_kand[i] != s_ir_akt[i]) anders = 1;
					if (anders) { for (i = 0; i < 4; i++) s_ir_akt[i] = s_ir_kand[i]; pow2_irz[3]++; }
				}
			}
		}
	}
	if (s_ir_hat) {
		s32 n[4];
		n[0] = s_ir_akt[0] > src[0] ? s_ir_akt[0] : src[0];
		n[1] = s_ir_akt[1] > src[1] ? s_ir_akt[1] : src[1];
		n[2] = s_ir_akt[2] < src[2] ? s_ir_akt[2] : src[2];
		n[3] = s_ir_akt[3] < src[3] ? s_ir_akt[3] : src[3];
		if (n[2] - n[0] > 8 && n[3] - n[1] > 8 &&
		    (n[0] != src[0] || n[1] != src[1] || n[2] != src[2] || n[3] != src[3])) {
			for (i = 0; i < 4; i++) src[i] = n[i];
			pow2_irz[2]++;
		}
	}
	if ((pow2_irz[0] % 600) == 0) {
		int k_;
		for (k_ = 0; k_ < 4; k_++) {
		}
	}
}
/* art: 0 = triangle, 1 = rect or fill (with coordinates), 2 = texrect */
void pow2_r2cf_draw(int art, s32 ulx, s32 uly, s32 lrx, s32 lry)
{
	FrameBuffer *p = s_pCurrent; u32 slot;
	inhalt_merken(art, ulx, uly, lrx, lry);   /* before any return */
	/* the tile points to a buffer whose copy was skipped */
	if (s_r2cf_weg_offen) { int t; for (t = 0; t < 2; t++) { const gDPTile *tl = gSP.textureTile[t];
			if (tl != NULL && (tl->textureMode == TEXTUREMODE_FRAMEBUFFER ||
			                   tl->textureMode == TEXTUREMODE_FRAMEBUFFER_BG)) {
				FrameBuffer *q =
				    list_get(tl->frameBufferAddress); /* exact start address like in activate_texture */
				if (q != NULL && s_r2cf[q - s_storage] == 4) {
					pow2_r2cf_bedarf(q, 5);
				}
			}
		}
	}
	if (p == NULL || p < s_storage || p >= s_storage + GLI_FB_MAX) return;
	slot = (u32)(p - s_storage);
	if (s_r2cf[slot] == 4) {   /* drawing into a buffer whose copy was skipped, do the copy now */
		if (!s_r2cf_erst[slot]) { s_r2cf_erst[slot] = 1; }
		pow2_r2cf_bedarf(p, art == 0 ? 3 : 4); return;
	}
	if (s_r2cf[slot] == 0 || s_r2cf[slot] == 2) return;
	if (!s_r2cf_erst[slot]) {
		s_r2cf_erst[slot] = 1;
		if (art == 1 && gDP.otherMode.cycleType == G_CYC_FILL && ulx <= 0 && uly <= 0 &&
		    (u32)lrx >= p->fb.m_width && (u32)lry >= p->fb.m_height && p->fb.m_height > 1 &&
		    gDP.scissor.ulx <= 0 && gDP.scissor.uly <= 0 && gDP.scissor.lrx >= (f32)p->fb.m_width &&
		    gDP.scissor.lry >= (f32)p->fb.m_height) {
			s_r2cf[slot] = 3; return;
		}
	}
	if (s_r2cf[slot] == 1) pow2_r2cf_bedarf(p, art == 0 ? 3 : 4);
}

static void list_remove_buffer(u32 _address);

/*---------------the overscan buffer-------------*/

static s32 overscan_h_offset(void)
{
	if (s_overscan.enabled)
		return 0;
	return s_overscan.hOffset;
}

static s32 overscan_v_offset(void)
{
	if (s_overscan.enabled)
		return 0;
	return s_overscan.vOffset;
}

static f32 overscan_scale_y(u32 _fullHeight)
{
	if (s_overscan.enabled)
		return s_overscan.scale;
	return (float)g_window.height / (float)_fullHeight;
}

static void overscan_init(void)
{
	s_overscan.enabled = config.frameBufferEmulation.enableOverscan != 0;
	if (s_overscan.enabled)
		s_overscan.FBO = gli_ctx.ops->createFramebuffer(gli_ctx.impl);

	s_overscan.hOffset = (g_window.screenWidth - g_window.width) / 2;
	s_overscan.vOffset = (g_window.screenHeight - g_window.height) / 2;
	s_overscan.scale = g_window.scaleX;
	s_overscan.drawingWidth = g_window.width;
	s_overscan.bufferWidth = g_window.screenWidth;
	s_overscan.bufferHeight = g_window.screenHeight + g_window.heightOffset;
}

static void overscan_destroy(void)
{
	gli_ctx.ops->deleteFramebuffer(gli_ctx.impl, s_overscan.FBO);
	s_overscan.FBO = 0;
	gli_textures_remove_fb(s_overscan.pTexture);
	s_overscan.pTexture = NULL;
}

static void overscan_set_input_buffer(const gli_fb *_pBuffer)
{
	const gli_tex *pSrcTexture;

	if (!s_overscan.enabled)
		return;

	if (s_overscan.pTexture != NULL &&
		s_overscan.pTexture->width == _pBuffer->m_pTexture->width &&
		s_overscan.pTexture->height == _pBuffer->m_pTexture->height &&
		s_overscan.scale == _pBuffer->m_scale)
		return;

	gli_textures_remove_fb(s_overscan.pTexture);
	s_overscan.pTexture = gli_textures_add_fb(GLI_TT_TEXTURE_2D);
	pSrcTexture = _pBuffer->m_pTexture;
	gli_fb_attach_texture(s_overscan.pTexture, s_overscan.FBO, (u16)_pBuffer->m_width,
		gli_VI_GetMaxBufferHeight((u16)_pBuffer->m_width),
		_pBuffer->m_scale, pSrcTexture->format, pSrcTexture->size);
	s_overscan.scale = _pBuffer->m_scale;
	s_overscan.drawingWidth = s_overscan.bufferWidth = s_overscan.pTexture->width;
	s_overscan.bufferHeight = s_overscan.pTexture->height;
}

static void overscan_activate(void)
{
	if (!s_overscan.enabled) {
		BIND_FB(gli_ctx.drawFramebuffer, 0);
		return;
	}
	BIND_FB(gli_ctx.drawFramebuffer, s_overscan.FBO);
}

/* draws into the window at _x, of _windowWidth, clearing it first when _clear */
static void overscan_draw(u32 _fullHeight, int _PAL, s32 _x, u32 _windowWidth, int _clear)
{
	gli_copy_params copy;
	s32 left, right, top, bottom;

	if (!s_overscan.enabled)
		return;

	BIND_FB(gli_ctx.drawFramebuffer, 0);
	memset(&copy, 0, sizeof(copy));
	if (_PAL) {
		left = (s32)(config.frameBufferEmulation.overscanPAL.left * s_overscan.scale);
		right = (s32)(config.frameBufferEmulation.overscanPAL.right * s_overscan.scale);
		top = (s32)(config.frameBufferEmulation.overscanPAL.top * s_overscan.scale);
		bottom = (s32)(config.frameBufferEmulation.overscanPAL.bottom * s_overscan.scale);
	} else {
		left = (s32)(config.frameBufferEmulation.overscanNTSC.left * s_overscan.scale);
		right = (s32)(config.frameBufferEmulation.overscanNTSC.right * s_overscan.scale);
		top = (s32)(config.frameBufferEmulation.overscanNTSC.top * s_overscan.scale);
		bottom = (s32)(config.frameBufferEmulation.overscanNTSC.bottom * s_overscan.scale);
	}
	copy.r.srcX0 = left;
	copy.r.srcY0 = (s32)(_fullHeight * s_overscan.scale) - bottom;
	copy.r.srcX1 = s_overscan.bufferWidth - right;
	copy.r.srcY1 = top;
	copy.r.srcWidth = s_overscan.pTexture->realWidth;
	copy.r.srcHeight = s_overscan.pTexture->realHeight;
	copy.r.dstX0 = _x + s_overscan.hOffset;
	copy.r.dstY0 = s_overscan.vOffset + g_window.heightOffset;
	copy.r.dstX1 = _x + s_overscan.hOffset + g_window.width;
	copy.r.dstY1 = s_overscan.vOffset + g_window.height + g_window.heightOffset;
	copy.r.dstWidth = _windowWidth;
	copy.r.dstHeight = g_window.screenHeight + g_window.heightOffset;
	copy.filter = GLI_TP_FILTER_LINEAR;
	copy.tex[0] = s_overscan.pTexture;
	copy.combiner = gli_cmb.texrectCopy;
	copy.r.invertY = 0;

	if (_clear)
		CLEAR_COLOR();
	gli_drawer_copy(&copy);
}

/*---------------the list-------------*/

static FrameBuffer *list_find(u32 _startAddress)
{
	const u32 slot = gli_fb_list_find(&s_fbs, _startAddress);
	return slot != GLI_FB_MAX ? SLOT(slot) : NULL;
}

static FrameBuffer *list_get(u32 _startAddress)
{
	const u32 slot = gli_fb_list_get(&s_fbs, _startAddress);
	return slot != GLI_FB_MAX ? SLOT(slot) : NULL;
}

static void list_init(void)
{
	s_pCurrent = NULL;
	s_pCopy = NULL;
	BIND_FB(gli_ctx.drawFramebuffer, 0);
	overscan_init();
	gli_vi_state_init(&s_rdpUpdate);
}

static void list_destroy(void)
{
	BIND_FB(GLI_BT_FRAMEBUFFER, 0);
	while (s_fbs.count != 0)
		gli_fb_free(&SLOT(gli_fb_list_remove_at(&s_fbs, 0))->fb);
	gli_fb_list_free_copies(&s_fbs);
	gli_StereoFrames_destroy();
	s_pCurrent = NULL;
	s_pCopy = NULL;
	overscan_destroy();
}

static void list_set_current_draw_buffer(void)
{
	if (s_pCurrent != NULL)
		BIND_FB(gli_ctx.drawFramebuffer, s_pCurrent->fb.m_FBO);
	else if (s_fbs.count != 0)
		BIND_FB(gli_ctx.drawFramebuffer, OLDEST()->fb.m_FBO);
}

/* new buffers, truncated, removed because of size, list full, overlap removed, removed by
 * texture_use, not found */
static FrameBuffer *list_add_front(void)
{
	FrameBuffer *pBuffer;
	u32 slot = gli_fb_list_free_slot(&s_fbs);
	if (slot == GLI_FB_MAX) {
		/* every slot in use: the oldest buffer other than the current one goes */
		u32 pos = s_fbs.count;
		while (pos-- > 0 && AT(pos) == s_pCurrent)
			;
		slot = gli_fb_list_remove_at(&s_fbs, pos);
		if (SLOT(slot) == s_pCopy)
			s_pCopy = NULL;
		gli_fb_free(&SLOT(slot)->fb);
	}
	pBuffer = SLOT(slot);
	r2cf_ende(slot);   /* the old content of this slot ends here */
	gli_fb_make(&pBuffer->fb);
	gli_fb_list_push_front(&s_fbs, slot, &pBuffer->fb);
	return pBuffer;
}

/* destroys the buffers taken out of the list, forgetting the current one */
static void list_destroy_removed(const u8 *_removed, u32 _count)
{
	u32 i;
	for (i = 0; i < _count; ++i) {
		FrameBuffer *pBuffer = SLOT(_removed[i]);
		if (pBuffer == s_pCurrent) {
			s_pCurrent = NULL;
			BIND_FB(gli_ctx.drawFramebuffer, 0);
		}
		gli_fb_free(&pBuffer->fb);
	}
}

static void list_remove_intersections(void)
{
	u8 removed[GLI_FB_MAX];
	const u32 count = gli_fb_list_remove_intersections(&s_fbs, &s_pCurrent->fb, removed);
	u32 i;
	for (i = 0; i < count; ++i)
		gli_fb_free(&SLOT(removed[i])->fb);
}

static void list_update_current_end_address(void)
{
	if (s_pCurrent == NULL)
		return;
	gli_fb_update_end_address(&s_pCurrent->fb);
	list_remove_intersections();
}

static void list_create_screen_size_buffer(void)
{
	FrameBuffer *pBuffer;
	if (VI.height == 0)
		return;
	pBuffer = list_add_front();
	gli_fb_init(&pBuffer->fb, &s_fbs, VI.width * 2, G_IM_FMT_RGBA, G_IM_SIZ_16b, (u16)VI.width, 0);
}

/* Attach the depth buffer before the copy from RDRAM, otherwise the pass ends right after it. The
 * copy draws without a depth test, so this doesn't change it. */
static void list_attach_depth_buffer(void)
{
	FrameBuffer *pCurrent = config.frameBufferEmulation.enable == 0 ?
		(s_fbs.count != 0 ? OLDEST() : NULL) : s_pCurrent;
	DepthBuffer *pDepthBuffer;
	gli_fb *cur;

	if (pCurrent == NULL)
		return;
	cur = &pCurrent->fb;

	pDepthBuffer = gli_depth_current_buffer();
	{   /* replace a depth buffer that is too small before attaching it */
		extern struct DepthBuffer * gli_depth_groesse_pruefen(struct DepthBuffer *, struct FrameBuffer *);
		pDepthBuffer = gli_depth_groesse_pruefen(pDepthBuffer, pCurrent);
	}

	if (cur->m_FBO != 0 && pDepthBuffer != NULL) {
		int goodDepthBufferTexture = 0;

		gli_depth_init_image_texture(pDepthBuffer, cur);
		gli_depth_init_texture(pDepthBuffer, cur);

		if (gli_ctx.depthFramebufferTextures) {
			if (gli_ctx.weakBlitFramebuffer)
				goodDepthBufferTexture = pDepthBuffer->m_pDepthBufferTexture->width == cur->m_pTexture->realWidth;
			else
				goodDepthBufferTexture = pDepthBuffer->m_pDepthBufferTexture->width >= cur->m_pTexture->realWidth ||
					abs((s32)(cur->m_width - pDepthBuffer->m_width)) < 2;
		} else {
			goodDepthBufferTexture = pDepthBuffer->m_depthRenderbufferWidth == cur->m_pTexture->realWidth;
		}

		if (goodDepthBufferTexture) {
			cur->m_pDepthBuffer = pDepthBuffer;
			gli_depth_set_attachment(pDepthBuffer, cur->m_FBO, gli_ctx.drawFramebuffer);
			if (config.frameBufferEmulation.N64DepthCompare != 0)
				gli_depth_bind_image_texture(pDepthBuffer, cur->m_FBO);
		} else
			cur->m_pDepthBuffer = NULL;
	} else
		cur->m_pDepthBuffer = NULL;

	assert(!gli_ctx.ops->isFramebufferError(gli_ctx.impl));
}

/* the game may have put a fresh raw tile into RDRAM behind an auxiliary buffer before drawing on it
 * again (Top Gear Hyper-Bike, ground tiles). Reading checked the mark already (gli_fb_texture_use),
 * drawing did not */
int gli_r2cb_copy_changed(struct FrameBuffer *_pBuffer);
static u32 s_standfb_lade; static int s_standfb_geladen;
u8 *gli_rdram_fuer(u32 a, u32 n);
int pow2_g19_seit_laden(void) { return s_standfb_geladen && g_window.buffersSwapCount - s_standfb_lade < 600; }
u32 pow2_g19_summe(u32 adr, u32 len, u32 *nn)   /* FNV-1a over 16-bit words, *nn = words that aren't 0 */
{
	const u16 *p; u32 i, h = 2166136261u, n = 0;
	*nn = 0;
	if (adr > RDRAMSize || len < 2) return 0;
	if (adr + len > RDRAMSize + 1) len = RDRAMSize + 1 - adr;
	p = (const u16 *)(gli_rdram_fuer(adr, len) + adr);
	for (i = 0; i < len / 2; ++i) { h = (h ^ p[i]) * 16777619u; n += p[i] != 0; }
	*nn = n;
	return h;
}
/* list of buffers in the savestate */
typedef struct {
	u32 adr;
	u16 w, h;
	u8 size, benutzt, res[2];
	u32 summe;
} pow2_gfb_e;                     /* 16 bytes */
#define GFB_KENNUNG 0x31424647u   /* "GFB1" */
#define GFB_MAX 9
static pow2_gfb_e s_gfb_stand[GFB_MAX], s_gfb_lade[GFB_MAX]; static u32 s_gfb_stand_n, s_gfb_lade_n;
void gli_r2cb_copy_buffer_rows(struct FrameBuffer *_pBuffer, u32 _rows);
static int gfb_vorbelegen(FrameBuffer *_p, u32 _adr, u16 _w, u16 _size, int _cfb, int _neu)
{
	u32 k, nn;
	if (!s_gfb_lade_n || _cfb || _size < G_IM_SIZ_16b || _adr == gDP.depthImageAddress ||
	    !pow2_g19_seit_laden())
		return 0;
	for (k = 0; k < s_gfb_lade_n; ++k) {
		pow2_gfb_e *e = &s_gfb_lade[k];
		if (e->adr != _adr || e->w != _w || e->size != _size) continue;
		if (!_neu && e->benutzt) return 0;   /* only when it becomes the target for the first time after loading */
		if (pow2_g19_summe(_adr, (u32)(e->w << e->size >> 1) * e->h, &nn) != e->summe) {
			e->adr = 0xffffffffu; return 0; }
		if (_p->fb.m_height < e->h) { _p->fb.m_height = e->h; gli_fb_update_end_address(&_p->fb); }
		gli_r2cb_copy_buffer_rows(_p, e->h);
		e->benutzt = 1;
		return 1;
	}
	return 0;
}
static int hilfsbild_veraltet(const gli_fb *_fb)
{
	if (_fb->m_cleared || !_fb->m_fingerprint || !gli_fb_is_auxiliary(_fb))
		return 0;
	if (_fb->m_RdramCopySize != 0)   /* the whole tile, not just its mark */
		return memcmp(RDRAM + _fb->m_startAddress, _fb->m_RdramCopy, _fb->m_RdramCopySize) != 0;
	return !gli_fb_rdram_mark_valid(_fb->m_startAddress);
}

/* Zelda OoT and Doubutsu no Mori (hack_subscreen) read the picture back for the pause menu. Copy it only
 * where the game needs it:
 * - a narrower target inside the screen buffer (the player in the menu) drops that buffer, and it is
 *   rebuilt from RDRAM afterwards
 * - the game draws the coverage of the edges into the screen buffer and filters all pixels which
 *   aren't fully covered on the CPU
 * - it saves the screen in the depth buffer */
static int pausebild_schirm(const gli_fb *_fb)
{
	return _fb->m_width == VI.width && _fb->m_size == G_IM_SIZ_16b && !_fb->m_isDepthBuffer &&
		!_fb->m_cfb && _fb->m_height > 1;
}

static void pausebild_retten(u32 _address, u32 _width)
{
	u32 pos;
	if (_width >= VI.width || _address == gDP.depthImageAddress)
		return;
	for (pos = 0; pos < s_fbs.count; ++pos) {
		const gli_fb *fb = &AT(pos)->fb;
		const u32 start = fb->m_startAddress;
		if (!pausebild_schirm(fb) || fb->m_copiedToRdram || _address < start ||
			_address >= start + fb->m_width * fb->m_height * 2u)
			continue;
		gli_texrect_draw();
		gli_c2r_copy_to_rdram(start, 1);
		return;
	}
}

static void pausebild_deckung(gli_fb *_fb)
{
	const u32 h = _fb->m_height > 1 && _fb->m_height < VI.height ? _fb->m_height : VI.height;
	const u32 bytes = _fb->m_width * h;
	if (_fb->m_size != G_IM_SIZ_8b || _fb->m_width != VI.width || _fb->m_startAddress + bytes > RDRAMSize)
		return;
	memset(gli_rdram_fuer(_fb->m_startAddress, bytes) + _fb->m_startAddress, 0xFF, bytes);
	_fb->m_copiedToRdram = 1;
	_fb->m_cleared = 0;
}

static void pausebild_sichern(const gli_fb *_quelle)
{
	static u32 zuletzt = 0xFFFFFFFFu;   /* once per frame */
	const u32 quelle = _quelle->m_startAddress, ziel = gDP.depthImageAddress;
	const u32 bytes = VI.width * VI.height * 2u;
	if (gDP.colorImage.address != ziel || gDP.colorImage.width != VI.width || !pausebild_schirm(_quelle) ||
		zuletzt == g_window.buffersSwapCount || quelle + bytes > RDRAMSize || ziel + bytes > RDRAMSize)
		return;
	zuletzt = g_window.buffersSwapCount;
	gli_c2r_copy_to_rdram(quelle, 1);
	memcpy(gli_rdram_fuer(ziel, bytes) + ziel, gli_rdram_fuer(quelle, bytes) + quelle, bytes);
}

static void list_save_buffer(u32 _address, u16 _format, u16 _size, u16 _width, int _cfb)
{
	int veraltet = 0;
	int bPrevIsDepth = 0;
	int tiefe_dran = 0;
	float scaleX;
	gli_fb *cur;

	if (_width > 640)
		return;

	if (_width == 512 && (config.generalEmulation.hacks & hack_RE2) != 0)
		_width = (u16)*REG.VI_WIDTH;

	if (config.frameBufferEmulation.enable == 0) {
		if (s_fbs.count == 0)
			list_create_screen_size_buffer();
		return;
	}

	/* stereoscopic 3D */
	if (s_pCurrent != NULL && !s_pCurrent->fb.m_isDepthBuffer && g_stereoFramesCapturing &&
		gli_StereoFrames_wasEntered(s_pCurrent->fb.m_startAddress)) {
		gli_StereoFrames_captureLeftEye(s_pCurrent);
		/* The copy binds the screen; leave the state as the walk had it */
		BIND_FB(gli_ctx.drawFramebuffer, s_pCurrent->fb.m_FBO);
	}

	if (s_pCurrent != NULL &&
		config.frameBufferEmulation.copyAuxToRDRAM != 0 &&
		(config.generalEmulation.hacks & hack_Snap) == 0) {
		if (gli_fb_is_auxiliary(&s_pCurrent->fb)) {
			gli_c2r_copy_to_rdram(s_pCurrent->fb.m_startAddress, 1);
			list_remove_buffer(s_pCurrent->fb.m_startAddress);
		}
	}

	if (s_pCurrent != NULL && (config.generalEmulation.hacks & hack_subscreen) != 0) {
		pausebild_retten(_address, _width);
		if (s_pCurrent->fb.m_startAddress != _address || s_pCurrent->fb.m_size != _size)
			pausebild_deckung(&s_pCurrent->fb);
	}

	if (s_pCurrent != NULL) {
		cur = &s_pCurrent->fb;
		bPrevIsDepth = cur->m_isDepthBuffer;
		cur->m_readable = 1;
		/* before it is marked again, and the copy taken anew */
		if (cur->m_startAddress == _address && hilfsbild_veraltet(cur)) veraltet = 2;
		gli_fb_update_end_address(cur);

		if (!cur->m_isDepthBuffer &&
			!cur->m_copiedToRdram &&
			!cur->m_cfb &&
			!cur->m_cleared &&
			cur->m_RdramCopySize == 0 &&
			cur->m_height > 1) {
			gli_fb_save_rdram(cur);
		}

		list_remove_intersections();
	}

	scaleX = config.frameBufferEmulation.nativeResFactor == 0 ?
		g_window.scaleX :
		(float)config.frameBufferEmulation.nativeResFactor;

	if (s_pCurrent == NULL || s_pCurrent->fb.m_startAddress != _address || s_pCurrent->fb.m_width != _width)
		s_pCurrent = list_find(_address);

	if (s_pCurrent != NULL) {
		cur = &s_pCurrent->fb;
		switch (gli_fb_reuse(cur, g_window.buffersSwapCount, _address, _width, _size, scaleX)) {
		case GLI_FB_REUSE_SUB:
			gSP.changed |= CHANGED_VIEWPORT;
			gDP.changed |= CHANGED_SCISSOR;
			return;
		case GLI_FB_REUSE_TRUNCATE:
			s_pCurrent = NULL;
			break;
		case GLI_FB_REUSE_REMOVE:
			list_remove_buffer(cur->m_startAddress);
			s_pCurrent = NULL;
			break;
		default:
			if (cur->m_startAddress == _address && veraltet == 0 && hilfsbild_veraltet(cur)) veraltet = 1;
			cur->m_resolved = 0;
			BIND_FB(GLI_BT_FRAMEBUFFER, cur->m_FBO);
			if (cur->m_size != _size) {
				f32 fillColor[4];
				gli_gDPGetFillColor(fillColor);
				gli_drawer_clear_color(fillColor);
				if (s_r2cf[(FrameBuffer *)cur - s_storage] == 4) {
					s_r2cf[(FrameBuffer *)cur - s_storage] = 3;
					if (s_r2cf_weg_offen)
						s_r2cf_weg_offen--;
				}
				cur->m_size = _size;
				cur->m_pTexture->format = _format;
				cur->m_pTexture->size = _size;
				if (cur->m_pResolveTexture != NULL) {
					cur->m_pResolveTexture->format = _format;
					cur->m_pResolveTexture->size = _size;
				}
				if (cur->m_copiedToRdram)
					gli_fb_save_rdram(cur);
			}
			break;
		}
	}
	if (s_pCurrent == NULL) {
		/* Wasn't found or removed, create a new one */
		s_pCurrent = list_add_front();
		gli_fb_init(&s_pCurrent->fb, &s_fbs, _address, _format, _size, _width, _cfb);
		int r2cf_weg = (_address == gDP.depthImageAddress && !_cfb) ? r2cf_vormerken(s_pCurrent, _address, _width) : 0;
		if (_address != gDP.depthImageAddress) { list_attach_depth_buffer(); tiefe_dran = 1; }
		if (!r2cf_weg && (!gfb_vorbelegen(s_pCurrent, _address, _width, _size, _cfb, 1)))
			gli_r2cb_copy_buffer_from_rdram(s_pCurrent);
		if (_cfb)
			gli_fb_save_rdram(&s_pCurrent->fb);
	} else if (gfb_vorbelegen(s_pCurrent, _address, _width, _size, _cfb, 0)) {
		/* loaded in a running game, replace the old texture with the content of the state */
	} else if (veraltet) {
		if (veraltet == 2 || !gli_r2cb_copy_changed(s_pCurrent)) {   /* 2: the copy already holds the new content */
			if (_address != gDP.depthImageAddress) { list_attach_depth_buffer(); tiefe_dran = 1; }
			gli_r2cb_copy_buffer_from_rdram(s_pCurrent);
		}
	}
	if (s_pCurrent->fb.m_fingerprint)
		s_pCurrent->fb.m_RdramCopySize = 0;   /* taken anew when it is left */
	cur = &s_pCurrent->fb;
	cur->m_sok = 0;   /* it becomes the draw target, so the partial copy is no longer valid */

	if (_address == gDP.depthImageAddress)
		gli_depth_save(_address);
	else if (!tiefe_dran)   /* already attached before the copy */
		list_attach_depth_buffer();

	if (gli_fb_is_auxiliary(cur) &&
		cur->m_pDepthBuffer != NULL &&
		bPrevIsDepth &&
		(config.generalEmulation.hacks&hack_LoadDepthTextures) == 0) {
		/* N64 games may use partial depth buffer clear for aux buffers
		 * It will not work for GL, so we have to force clear depth buffer for aux buffer */
		gli_drawer_clear_depth();
	}

	cur->m_isDepthBuffer = _address == gDP.depthImageAddress;
	/* Immersive mode */
	if (gli_gSPImmersiveClearsShownBuffers() && !cur->m_isDepthBuffer && !gli_fb_is_auxiliary(cur) &&
		cur->m_swapCount != g_window.buffersSwapCount) {
		BIND_FB(GLI_BT_FRAMEBUFFER, cur->m_FBO);
		CLEAR_COLOR();
	}
	if (config.stereo.mode == stereoBothEyes)
		gli_StereoFrames_noteEntered(cur->m_startAddress);
	cur->m_isPauseScreen = cur->m_isOBScreen = 0;
	cur->m_copied = 0;
	cur->m_swapCount = g_window.buffersSwapCount;
}

static void list_copy_aux(void)
{
	u32 pos;
	for (pos = 0; pos < s_fbs.count; ++pos) {
		const gli_fb *pBuffer = &AT(pos)->fb;
		if (gli_fb_is_auxiliary(pBuffer))
			gli_c2r_copy_to_rdram(pBuffer->m_startAddress, 1);
	}
}

static void list_remove_aux(void)
{
	u8 removed[GLI_FB_MAX];
	list_destroy_removed(removed, gli_fb_list_remove_aux(&s_fbs, removed));
}

static void list_remove_buffer(u32 _address)
{
	u32 pos;
	for (pos = 0; pos < s_fbs.count; ++pos)
		if (AT(pos)->fb.m_startAddress == _address) {
			u8 removed = (u8)gli_fb_list_remove_at(&s_fbs, pos);
			list_destroy_removed(&removed, 1);
			return;
		}
}

static void list_remove_buffers(u32 _width)
{
	u8 removed[GLI_FB_MAX];
	s_pCurrent = NULL;
	list_destroy_removed(removed, gli_fb_list_remove_width(&s_fbs, _width, removed));
}

/*---------------what the VI shows-------------*/

static void list_render_screen_size_buffer(void)
{
	FrameBuffer *pBuffer, *pFilteredBuffer;
	gli_blit_copy_params blitParams;
	s32 srcCoord[4], dstCoord[4];
	s32 hOffset, vOffset;
	const u32 wndWidth = g_window.width;
	const u32 wndHeight = g_window.height;
	const u32 screenWidth = g_window.screenWidth;
	const u32 screenHeight = g_window.screenHeight;
	const u32 wndHeightOffset = g_window.heightOffset;

	if (s_fbs.count == 0)
		return;

	pBuffer = OLDEST();
	pFilteredBuffer = gli_pp_run(pBuffer);

	srcCoord[0] = 0;
	srcCoord[1] = 0;
	srcCoord[2] = (s32)wndWidth;
	srcCoord[3] = (s32)wndHeight;
	hOffset = (screenWidth - wndWidth) / 2;
	vOffset = (screenHeight - wndHeight) / 2 + wndHeightOffset;
	dstCoord[0] = hOffset;
	dstCoord[1] = vOffset;
	dstCoord[2] = hOffset + (s32)wndWidth;
	dstCoord[3] = vOffset + (s32)wndHeight;
	if (gliden64_vulkan_enabled())
		gliden64_vulkan_shown(pBuffer->fb.m_startAddress, pBuffer->fb.m_width, pBuffer->fb.m_size,
			(u32)(pBuffer->fb.m_pTexture->realHeight / pBuffer->fb.m_scale), pBuffer->fb.m_scale, srcCoord, dstCoord);

	BIND_FB(gli_ctx.drawFramebuffer, 0);

	CLEAR_COLOR();

	memset(&blitParams, 0, sizeof(blitParams));
	blitParams.copy.r.srcX0 = srcCoord[0];
	blitParams.copy.r.srcY0 = srcCoord[3];
	blitParams.copy.r.srcX1 = srcCoord[2];
	blitParams.copy.r.srcY1 = srcCoord[1];
	blitParams.copy.r.srcWidth = wndWidth;
	blitParams.copy.r.srcHeight = wndHeight;
	blitParams.copy.r.dstX0 = dstCoord[0];
	blitParams.copy.r.dstY0 = dstCoord[1];
	blitParams.copy.r.dstX1 = dstCoord[2];
	blitParams.copy.r.dstY1 = dstCoord[3];
	blitParams.copy.r.dstWidth = screenWidth;
	blitParams.copy.r.dstHeight = screenHeight + wndHeightOffset;
	blitParams.copy.filter = GLI_TP_FILTER_LINEAR;
	blitParams.mask = GLI_BM_COLOR_BUFFER;
	blitParams.copy.tex[0] = pFilteredBuffer->fb.m_pTexture;
	blitParams.copy.combiner = gli_cmb.texrectCopy;
	blitParams.readBuffer = pFilteredBuffer->fb.m_FBO;

	gli_drawer_blit_or_copy(&blitParams);

	BIND_FB(gli_ctx.readFramebuffer, 0);

	if (config.stereo.mode != stereoOff)
		gli_gSPStereoEndFrame();
	gli_window_swap_buffers();
	BIND_FB(gli_ctx.drawFramebuffer, pBuffer->fb.m_FBO);
	if (config.frameBufferEmulation.forceDepthBufferClear != 0)
		gli_drawer_clear_depth();
	gDP.changed |= CHANGED_SCISSOR;
}

/* the buffer an eye reads, post-processed and resolved; the texture
 * copied from it */
static FrameBuffer *eye_source(FrameBuffer *_pSource, int _force, gli_tex **_pTexture)
{
	FrameBuffer *pEyeBuffer = gli_pp_run(_pSource);
	if (pEyeBuffer->fb.m_pTexture->frameBufferTexture == GLI_TEX_FB_MULTI_SAMPLE) {
		gli_fb_resolve_texture(&pEyeBuffer->fb, _force);
		*_pTexture = pEyeBuffer->fb.m_pResolveTexture;
	} else
		*_pTexture = pEyeBuffer->fb.m_pTexture;
	return pEyeBuffer;
}


/* VI shows an address without a buffer, VI off or black, shown normally */
int pow2_rand_opt = 1;   /* core option -randzuschnitt (libretro.c), 1 = stretch away the black VI border */
static void list_render_buffer(void)
{
	gli_vi_result rdpRes;
	gli_vi_source_rect src;
	gli_vi_present_in in;
	gli_vi_present_out rects;
	FrameBuffer *pBuffer, *pNextBuffer;
	const s32 *srcCoord;
	const s32 *dstCoord;
	u32 vFullHeight, stride, eyes, eye, lastLine;
	s32 hOffset, eyeWidth;
	int overscan;

	if (config.frameBufferEmulation.enable == 0) {
		list_render_screen_size_buffer();
		return;
	}

	if (!gli_vi_update(&s_rdpUpdate, &rdpRes)) {
		BIND_FB(gli_ctx.drawFramebuffer, 0);
		CLEAR_COLOR();
		gli_window_swap_buffers();
		if (s_pCurrent != NULL)
			BIND_FB(gli_ctx.drawFramebuffer, s_pCurrent->fb.m_FBO);
		return;
	}

	if (RemoveFBBlackBars && !rdpRes.vi_ispal)
	{
		rdpRes.vi_vres = 240;
		rdpRes.vi_minhpass = 0;
		rdpRes.vi_maxhpass = 0;
		rdpRes.vi_v_start = 0;
	}

	pBuffer = list_find(rdpRes.vi_origin);
	if (pBuffer == NULL) {
		return;
	}
	pow2_r2cf_bedarf(pBuffer, 7);   /* displayed */
	pBuffer->fb.m_isMainBuffer = 1;
	sfb_gezeigt_merken(pBuffer->fb.m_startAddress);   /* ring of the last displayed buffers */
	overscan_set_input_buffer(&pBuffer->fb);

	vFullHeight = rdpRes.vi_ispal ? 288 : 240;

	gli_vi_source(&rdpRes, pBuffer->fb.m_startAddress, pBuffer->fb.m_width, pBuffer->fb.m_height,
		pBuffer->fb.m_size, pBuffer->fb.m_scale, pBuffer->fb.m_pTexture->realHeight, &src);

	stride = pBuffer->fb.m_width << pBuffer->fb.m_size >> 1;
	lastLine = (u32)src.srcHeight - 1;
	if (pBuffer->fb.m_height - 1 < lastLine)
		lastLine = pBuffer->fb.m_height - 1;
	pNextBuffer = list_find(rdpRes.vi_origin + stride * lastLine - 1);
	if (pNextBuffer == pBuffer)
		pNextBuffer = NULL;
	if (pNextBuffer != NULL)
		pow2_r2cf_bedarf(pNextBuffer, 7);   /* the next buffer */
	if (pNextBuffer != NULL)
		sfb_gezeigt_merken(pNextBuffer->fb.m_startAddress);   /* the lower part of the picture comes from this buffer */

	/* post-processing keeps the buffer's scale and size, so the presented
	 * area is measured on it */
	in.bufScale = pBuffer->fb.m_scale;
	in.texSize[0] = pBuffer->fb.m_pTexture->realWidth;
	in.texSize[1] = pBuffer->fb.m_pTexture->realHeight;
	in.windowWidth = g_window.width;
	in.drawingWidth = s_overscan.drawingWidth;
	in.offset[0] = overscan_h_offset();
	in.offset[1] = overscan_v_offset();
	in.dstScaleY = overscan_scale_y(vFullHeight);
	in.bufferSize[0] = s_overscan.bufferWidth;
	in.bufferSize[1] = s_overscan.bufferHeight;
	in.hasNext = pNextBuffer != NULL;
	in.immersive = (config.stereo.immersive != 0 && !gli_gSPImmersiveIsFlat())
		|| pow2_rand_opt;   /* show the VI picture over the whole output (same target as immersive, see VIUpdate.c) */
	if (!gli_vi_present_rects(&rdpRes, &src, &in, &rects)) {
		list_remove_buffer(pBuffer->fb.m_startAddress);
		return;
	}
	if (gliden64_vulkan_enabled() && gliden64_upscaler_active()) {
		/* A temporal upscaler takes the buffer as it was drawn, pixel for
		 * pixel: without the VI's scaling or crop, which would smear the
		 * jitter it is drawn with */
		s32 width = (s32)pBuffer->fb.m_pTexture->realWidth;
		s32 height = (s32)pBuffer->fb.m_pTexture->realHeight;
		if ((s32)g_window.screenWidth < width)
			width = (s32)g_window.screenWidth;
		if ((s32)g_window.screenHeight < height)
			height = (s32)g_window.screenHeight;
		rects.src[0] = rects.dst[0] = 0;
		rects.src[1] = rects.dst[1] = 0;
		rects.src[2] = rects.dst[2] = width;
		rects.src[3] = rects.dst[3] = height;
		pNextBuffer = NULL;
	} else if (pNextBuffer == NULL) {
		/* Fill the whole window with the VI area instead of showing it with borders (PAL is
		 * fitted into 288 lines). Not with a partial buffer, that has its own target lines. */
		rects.dst[0] = 0;
		rects.dst[1] = 0;
		rects.dst[2] = (s32)g_window.screenWidth;
		rects.dst[3] = (s32)g_window.screenHeight;
		if (pow2_rand_opt) inhalt_zuschnitt(pBuffer, rects.src);   /* stretch away the border drawn by the game */
	}
	srcCoord = rects.src;
	dstCoord = rects.dst;
	hOffset = in.offset[0];
	if (gliden64_vulkan_enabled())
		gliden64_vulkan_shown(pBuffer->fb.m_startAddress, pBuffer->fb.m_width, pBuffer->fb.m_size,
			(u32)(pBuffer->fb.m_pTexture->realHeight / pBuffer->fb.m_scale), pBuffer->fb.m_scale, srcCoord, dstCoord);

	/* Stereoscopic 3D: GLideN64 draws for one eye's window; each eye is presented into its half */
	eyes = config.stereo.mode == stereoBothEyes ? 2U : 1U;
	eyeWidth = (s32)g_window.screenWidth;
	overscan = config.frameBufferEmulation.enableOverscan != 0;
	/* 2 = skip the window draw if VI bundling will never show this frame. libretro.c stops this for
	 * 600 VIs if a frame was missing. 1 = only count, 0 = off. */
	{
		extern int pow2_fs_weglassen(void) __attribute__((weak));
		if (eyes == 1 && !overscan && pow2_fs_weglassen && pow2_fs_weglassen()) eyes = 0;
	}
	{  /* the copy covers the whole window, so don't clear or load the old content */
	}
	for (eye = 0; eye < eyes; ++eye) {
		const s32 eyeOffset = (s32)eye * eyeWidth;
		const s32 dstOffset = overscan ? 0 : eyeOffset;
		const u32 dstWidth = overscan ? s_overscan.bufferWidth : s_overscan.bufferWidth * eyes;
		FrameBuffer *pSource = pBuffer;
		gli_tex *pEyeTexture;
		gli_copy_params copy;

		/* The left eye from the copy its pass left, through the same post-processing */
		if (eyes == 2 && eye == 0) {
			FrameBuffer *pLeftEye = gli_StereoFrames_leftEye(pBuffer);
			if (pLeftEye != NULL)
				pSource = pLeftEye;
		}
		eye_source(pSource, 1, &pEyeTexture);
		{  /* make the source readable before CLEAR_COLOR, then clear and copy are in one pass */
			extern void gliden64_vulkan_lesebereit(unsigned);
			if (gliden64_vulkan_enabled() && pEyeTexture != NULL)
				gliden64_vulkan_lesebereit((unsigned)pEyeTexture->name);
		}
		{  /* 1 = only count */
		}

		overscan_activate();
		/* The window holds both eyes: only the first clears it */
		if ((overscan || eye == 0))
			CLEAR_COLOR();

		memset(&copy, 0, sizeof(copy));
		copy.r.srcX0 = srcCoord[0];
		copy.r.srcY0 = srcCoord[1];
		copy.r.srcX1 = srcCoord[2];
		copy.r.srcY1 = srcCoord[3];
		copy.r.srcWidth = pEyeTexture->realWidth;
		copy.r.srcHeight = pEyeTexture->realHeight;
		copy.r.dstX0 = dstCoord[0] + dstOffset;
		copy.r.dstY0 = dstCoord[1];
		copy.r.dstX1 = dstCoord[2] + dstOffset;
		copy.r.dstY1 = dstCoord[3];
		copy.r.dstWidth = dstWidth;
		copy.r.dstHeight = s_overscan.bufferHeight;
		copy.filter = GLI_TP_FILTER_LINEAR;
		copy.tex[0] = pEyeTexture;
		copy.combiner = gli_cmb.texrectCopy;
		copy.r.invertY = !overscan;

		gli_drawer_copy(&copy);

		if (pNextBuffer != NULL) {
			FrameBuffer *pEyeBuffer;
			s32 srcY1;
			pNextBuffer->fb.m_isMainBuffer = 1;
			pSource = pNextBuffer;
			if (eyes == 2 && eye == 0) {
				FrameBuffer *pLeftEye = gli_StereoFrames_leftEye(pNextBuffer);
				if (pLeftEye != NULL)
					pSource = pLeftEye;
			}
			pEyeBuffer = eye_source(pSource, 0, &pEyeTexture);
			/* The post-processors draw into their own buffer */
			overscan_activate();

			srcY1 = (s32)pEyeBuffer->fb.m_pTexture->realHeight;
			copy.r.srcY0 = 0;
			copy.r.srcY1 = srcY1 < rects.nextSrcY1 ? srcY1 : rects.nextSrcY1;
			copy.r.srcWidth = pEyeTexture->realWidth;
			copy.r.srcHeight = pEyeTexture->realHeight;
			copy.r.dstY0 = rects.nextDstY[0];
			copy.r.dstY1 = rects.nextDstY[1];
			copy.tex[0] = pEyeTexture;

			gli_drawer_copy(&copy);
		}

		BIND_FB(gli_ctx.readFramebuffer, 0);
		overscan_draw(vFullHeight, rdpRes.vi_ispal, eyeOffset, (u32)eyeWidth * eyes, eye == 0);
	}

	if (config.stereo.mode != stereoOff)
		gli_gSPStereoEndFrame();
	/* Immersive mode: tell the headset which head pose this picture was drawn for */
	gli_gSPImmersivePresent(pBuffer->fb.m_startAddress);
	gli_window_swap_buffers();
	if (s_pCurrent != NULL)
		BIND_FB(gli_ctx.drawFramebuffer, s_pCurrent->fb.m_FBO);
	/* Resident Evil 2 draws its characters with the depth test on and never
	 * clears the depth buffer, so from the second frame on every character
	 * fails GL_LESS against its own previous depth and only the 2D quads
	 * reach the screen. Clear it between frames, as forceDepthBufferClear
	 * does. The test is on the hack rather than on the config field because
	 * the core reloads its options after ROM load and resets the
	 * frameBufferEmulation fields, while generalEmulation.hacks survives.
	 * Excluded whenever the depth map lives in what would be cleared: under
	 * N64DepthCompare the N64 depth image textures back the background
	 * occlusion, and under enableFragmentDepthWrite the map is written into
	 * the GL depth attachment itself. */
	if (config.frameBufferEmulation.forceDepthBufferClear != 0 ||
	    ((config.generalEmulation.hacks & hack_RE2) != 0 &&
	     config.frameBufferEmulation.N64DepthCompare == 0 &&
	     config.generalEmulation.enableFragmentDepthWrite == 0)) {
		gli_drawer_clear_depth();
	}

	gli_ctx.ops->setScissor(gli_ctx.impl, hOffset, (s32)g_window.heightOffset,
		(s32)g_window.width, (s32)g_window.height);
	gDP.changed |= CHANGED_SCISSOR;
}

/*---------------the C calls-------------*/

void gli_fb_emulation_init(void)
{
	list_init();
	if (config.frameBufferEmulation.enable != 0) {
		gli_c2r_init();
		gli_d2r_init();
		gli_r2cb_init();
	}
}

void gli_fb_emulation_destroy(void)
{
	gli_r2cb_destroy();
	gli_d2r_destroy();
	gli_c2r_destroy();
	list_destroy();
}

void gli_fb_activate_texture(u32 t, u32 _frameBufferAddress)
{
	gli_tex *pTexture;
	FrameBuffer *pBuffer = list_get(_frameBufferAddress);
	if (pBuffer == NULL)
		return;

	pow2_r2cf_bedarf(pBuffer, 9);   /* too late to copy it now */
	/* color content of a depth buffer used as a texture */
	pTexture = gli_fb_get_texture(&pBuffer->fb, t, pBuffer == s_pCurrent);
	if (pTexture == NULL)
		return;

	gli_textures_activate(t, pTexture);
	gDP.changed |= CHANGED_FB_TEXTURE;
}

void gli_fb_activate_texture_bg(u32 t, u32 _frameBufferAddress)
{
	gli_tex *pTexture;
	FrameBuffer *pBuffer = list_get(_frameBufferAddress);
	if (pBuffer == NULL)
		return;

	pow2_r2cf_bedarf(pBuffer, 9);
	pTexture = gli_fb_get_texture_bg(&pBuffer->fb, t, pBuffer == s_pCurrent);
	if (pTexture == NULL)
		return;

	gli_textures_activate(t, pTexture);
	gDP.changed |= CHANGED_FB_TEXTURE;
}

bool gli_fb_copy_depth(u32 _address)
{
	FrameBuffer *pCopyBuffer = s_pCopy;
	if (pCopyBuffer != NULL) {
		/* This code is mainly to emulate Zelda MM camera. */
		gli_c2r_copy_to_rdram(pCopyBuffer->fb.m_startAddress, 1);
		pCopyBuffer->fb.m_RdramCopySize = 0; /* To disable validity check by RDRAM content. CPU may change
		                                        content of the buffer for some unknown reason. */
		s_pCopy = NULL;
		return 1;
	}

	if (gli_d2r_copy_to_rdram(_address)) {
		FrameBuffer *pCurrentDepthBuffer = list_find(gDP.depthImageAddress);
		if (pCurrentDepthBuffer != NULL)
			gli_fb_save_rdram(&pCurrentDepthBuffer->fb);
		return 1;
	}

	return 0;
}

void gli_fb_coords_scales(const FrameBuffer *_pBuffer, f32 *_x, f32 *_y)
{
	const u32 bufferWidth = _pBuffer != NULL ? _pBuffer->fb.m_width : VI.width;
	const u32 bufferHeight = gli_VI_GetMaxBufferHeight((u16)bufferWidth);
	*_x = 1.0f / (f32)bufferWidth;
	*_y = 1.0f / (f32)bufferHeight;
}

/* gDP's way into the list */
void gli_fb_set_color_image(u32 _address, u32 _format, u32 _size, u32 _width)
{
	list_save_buffer(_address, (u16)_format, (u16)_size, (u16)_width, 0);
}

void gli_fb_fill_rdram(s32 _ulx, s32 _uly, s32 _lrx, s32 _lry)
{
	if (s_pCurrent == NULL)
		return;

	if (config.frameBufferEmulation.copyFromRDRAM != 0 && !s_pCurrent->fb.m_isDepthBuffer)
		/* Do not write to RDRAM color buffer if copyFromRDRAM enabled. */
		return;

	gli_fb_rdram_fill_buffer(&s_pCurrent->fb, _ulx, _uly, _lrx, _lry);
}

void gli_fb_set_changed(f32 _maxY)
{
	const u32 maxY = (u32)_maxY;
	const u32 lry = (u32)gDP.scissor.lry;
	gDP.colorImage.changed = TRUE;
	if (gDP.colorImage.height < maxY)
		gDP.colorImage.height = maxY;
	if (lry < gDP.colorImage.height)
		gDP.colorImage.height = lry;
	if (s_pCurrent != NULL) {
		gli_fb *cur = &s_pCurrent->fb;
		if (cur->m_height < gDP.colorImage.height)
			cur->m_height = gDP.colorImage.height;
		cur->m_cfb = 0;
		cur->m_changed = 1;
		cur->m_copiedToRdram = 0;
	}
}

void gli_fb_stereo_sync(void)
{
	gli_texrect_draw();
	list_update_current_end_address();
}

void gli_fb_full_sync(bool _lle)
{
	if (config.frameBufferEmulation.copyAuxToRDRAM != 0) {
		list_copy_aux();
		list_remove_aux();
	}

	gli_texrect_draw();

	list_update_current_end_address();

	if ((config.generalEmulation.hacks & hack_subscreen) != 0 && s_pCurrent != NULL)
		pausebild_deckung(&s_pCurrent->fb);

	if (config.frameBufferEmulation.copyToRDRAM != ctDisable &&
	    !gli_FBInfo_supported() && s_pCurrent != NULL && !gli_fb_is_auxiliary(&s_pCurrent->fb))
		gli_c2r_copy_to_rdram(gDP.colorImage.address, config.frameBufferEmulation.copyToRDRAM == ctSync);

	if (_lle) {
		if (config.frameBufferEmulation.copyDepthToRDRAM != cdDisable && !gli_FBInfo_supported())
			gli_fb_copy_depth(gDP.colorImage.address);
	}
}

bool gli_fb_check_texture(u32 _address, u32 _width, u32 _bytes)
{
	FrameBuffer *pBuffer;
	bool bRes = 0;

	gli_fb_texture_reset();
	if (!config.frameBufferEmulation.enable)
		return 0;

	pBuffer = list_find(_address);
	if (pBuffer != NULL && (config.generalEmulation.hacks & hack_subscreen) != 0)
		pausebild_sichern(&pBuffer->fb);
	if (pBuffer != NULL && pBuffer->fb.m_readable) {
		int remove;
		pow2_r2cf_bedarf(pBuffer, 5);   /* texture load from a buffer */
		bRes = gli_fb_texture_use(&pBuffer->fb, s_pCurrent != NULL ? &s_pCurrent->fb : NULL,
			_address, _width, _bytes, g_window.buffersSwapCount, &remove) != 0;
		if (remove) {
			list_remove_buffer(pBuffer->fb.m_startAddress);
		}
	}
	gli_fb_texture_tiles();
	return bRes;
}

/* VI's way in */
FrameBuffer *gli_fb_find(u32 _address)
{
	return list_find(_address);
}

u32 gli_fb_width(const FrameBuffer *_pBuffer)
{
	return _pBuffer->fb.m_width;
}

bool gli_fb_is_valid_scanout(FrameBuffer *_pBuffer)
{
	/* the check stamps the swap it ran in */
	return gli_fb_is_valid(&_pBuffer->fb, 1, g_window.buffersSwapCount) != 0;
}

/* is there a color buffer in the visible range [_von,_bis) that was drawn by the RDP and never
 * copied to RDRAM? */
int pow2_fb_gerendert_im_bereich(u32 _von, u32 _bis)
{
	u32 i;
	for (i = 0; i < s_fbs.count; ++i) {
		FrameBuffer *b = AT(i);
		if (!b->fb.m_isDepthBuffer && b->fb.m_startAddress >= _von && b->fb.m_startAddress < _bis &&
		    gli_fb_rendered_uncopied(b))
			return (int)b->fb.m_startAddress;
	}
	return 0;
}

unsigned pow2_dl_nr;
gli_fb *pow2_fb_aktuell(void) { return s_pCurrent != NULL ? &s_pCurrent->fb : NULL; }

bool gli_fb_rendered_uncopied(const FrameBuffer *_pBuffer)
{
	return !_pBuffer->fb.m_cfb && !_pBuffer->fb.m_copiedToRdram;
}

/* was the color buffer at _addr drawn but never copied? */
int pow2_fb_ungeholt(u32 _addr)
{
	u32 i;
	for (i = 0; i < s_fbs.count; ++i) {
		FrameBuffer *b = AT(i);
		if (!b->fb.m_isDepthBuffer && b->fb.m_startAddress == _addr) return gli_fb_rendered_uncopied(b) ? 1 : 0;
	}
	return 0;
}

void gli_fb_copy_rdram(FrameBuffer *_pBuffer)
{
	gli_fb_save_rdram(&_pBuffer->fb);
}

void gli_fb_resolve(FrameBuffer *_pBuffer)
{
	gli_fb_resolve_texture(&_pBuffer->fb, 0);
}

bool gli_fb_depth_width_differs(u32 _address, u32 _width)
{
	FrameBuffer *pBuffer = list_find(_address);
	DepthBuffer *pDepthBuffer = pBuffer != NULL ? pBuffer->fb.m_pDepthBuffer : NULL;
	return pDepthBuffer != NULL && pDepthBuffer->m_width != _width;
}

/* After loading a state GLideN64 still has the buffers of the time before. Rebuild everything like
 * at the start. Called from savestates.c. */
/* RDP state for the savestate, a fresh process starts with scissor 0 and color image 0 */
#define GSD_KENNUNG 0x31445347u   /* "GSD1" */
typedef struct {
	u32 kennung, groesse;
	u64 otherMode; u64 combine;
	f32 fog[4], blend[4], env[4], rect[4], prim[6], primDepth[2], fillZ[2]; u32 fillColor;
	u32 ti[5];
	u32 ci[6];
	u32 depth;
	u32 scMode;
	f32 sc[4];
	s16 scI[4];
	s32 conv[6];
} pow2_gsd_t;
size_t pow2_gl_zustand_sichern(unsigned char *b, size_t max)
{
	pow2_gsd_t z;
	if (max < sizeof(z)) return 0;
	memset(&z, 0, sizeof(z));
	z.kennung = GSD_KENNUNG; z.groesse = sizeof(z);
	z.otherMode = gDP.otherMode._u64; memcpy(&z.combine, &gDP.combine, sizeof(z.combine));
	memcpy(z.fog, &gDP.fogColor, 16);
	memcpy(z.blend, &gDP.blendColor, 16);
	memcpy(z.env, &gDP.envColor, 16);
	memcpy(z.rect, &gDP.rectColor, 16);
	memcpy(z.prim, &gDP.primColor, 24); memcpy(z.primDepth, &gDP.primDepth, 8);
	z.fillZ[0] = gDP.fillColor.z;
	z.fillZ[1] = gDP.fillColor.dz;
	z.fillColor = gDP.fillColor.color;
	z.ti[0] = gDP.textureImage.format;
	z.ti[1] = gDP.textureImage.size;
	z.ti[2] = gDP.textureImage.width;
	z.ti[3] = gDP.textureImage.bpl;
	z.ti[4] = gDP.textureImage.address;
	z.ci[0] = gDP.colorImage.format;
	z.ci[1] = gDP.colorImage.size;
	z.ci[2] = gDP.colorImage.width;
	z.ci[3] = gDP.colorImage.height;
	z.ci[4] = gDP.colorImage.bpl;
	z.ci[5] = gDP.colorImage.address;
	z.depth = gDP.depthImageAddress;
	z.scMode = gDP.scissor.mode;
	z.sc[0] = gDP.scissor.ulx;
	z.sc[1] = gDP.scissor.uly;
	z.sc[2] = gDP.scissor.lrx;
	z.sc[3] = gDP.scissor.lry;
	z.scI[0] = gDP.scissor.xh;
	z.scI[1] = gDP.scissor.yh;
	z.scI[2] = gDP.scissor.xl;
	z.scI[3] = gDP.scissor.yl;
	memcpy(z.conv, &gDP.convert, sizeof(z.conv));
	memcpy(b, &z, sizeof(z));
	if (max >= sizeof(z) + 8 + sizeof(s_gfb_stand)) {
		const u32 h[2] = { GFB_KENNUNG, s_gfb_stand_n };
		memcpy(b + sizeof(z), h, 8); memcpy(b + sizeof(z) + 8, s_gfb_stand, sizeof(s_gfb_stand));
	}
	s_gfb_stand_n = 0;
	return sizeof(z);
}
/* read the RDP state from the savestate */
void pow2_gl_zustand_laden(const unsigned char *b, size_t len)
{
	static int an = -1;
	pow2_gsd_t z;
	s_standfb_geladen = 1; s_standfb_lade = g_window.buffersSwapCount;
	an = 0;   /* only logged, the scissor fix below is enough */
	if (len < sizeof(z)) return;
	s_gfb_lade_n = 0;   /* list from the state */
	if (len >= sizeof(z) + 8 + sizeof(s_gfb_lade)) { u32 h[2]; memcpy(h, b + sizeof(z), 8);
		if (h[0] == GFB_KENNUNG && h[1] <= GFB_MAX) {
			memcpy(s_gfb_lade, b + sizeof(z) + 8, sizeof(s_gfb_lade));
			s_gfb_lade_n = h[1];
			{
				u32 k;
				for (k = 0; k < s_gfb_lade_n; ++k)
					s_gfb_lade[k].benutzt = 0;
			}
		}
	    }
	memcpy(&z, b, sizeof(z));
	if (z.kennung != GSD_KENNUNG || z.groesse != sizeof(z)) { return; }
	if (an != 1) return;
	gDP.otherMode._u64 = z.otherMode; memcpy(&gDP.combine, &z.combine, sizeof(z.combine));
	memcpy(&gDP.fogColor, z.fog, 16);
	memcpy(&gDP.blendColor, z.blend, 16);
	memcpy(&gDP.envColor, z.env, 16);
	memcpy(&gDP.rectColor, z.rect, 16);
	memcpy(&gDP.primColor, z.prim, 24); memcpy(&gDP.primDepth, z.primDepth, 8);
	gDP.fillColor.z = z.fillZ[0];
	gDP.fillColor.dz = z.fillZ[1];
	gDP.fillColor.color = z.fillColor;
	gDP.textureImage.format = z.ti[0];
	gDP.textureImage.size = z.ti[1];
	gDP.textureImage.width = z.ti[2];
	gDP.textureImage.bpl = z.ti[3];
	gDP.textureImage.address = z.ti[4];
	memcpy(&gDP.convert, z.conv, sizeof(z.conv));
	if (z.depth != 0) gli_gDPSetDepthImage(z.depth);
	if (z.ci[5] != 0 && z.ci[2] != 0) gli_gDPSetColorImage(z.ci[0], z.ci[1], z.ci[2], z.ci[5]);
	gli_gDPSetScissor(z.scMode, z.scI[0], z.scI[1], z.scI[2], z.scI[3]);
	gDP.changed = 0xFFFFFFFFu;
}

void pow2_gl_nach_laden(void)
{
	/* A game may set the scissor only once. After loading a state in a fresh process it is 0 and
	 * nothing is drawn, so set it to the full picture. */
	{
		if (gDP.scissor.lrx <= 0.0f && gDP.scissor.lry <= 0.0f) {
			gDP.scissor.ulx = 0.0f; gDP.scissor.uly = 0.0f;
			gDP.scissor.lrx = (f32)(VI.width > 0 ? VI.width : 320);
			gDP.scissor.lry = (f32)(VI.height > 0 ? VI.height : 240);
			gDP.changed |= CHANGED_SCISSOR;
		}
	}
}

void gli_fb_vi_resized(u32 _widthPrev, u32 _width)
{
	list_remove_buffers(_widthPrev);
	list_remove_buffers(_width);
	gli_depth_list_destroy();
	gli_depth_list_init();
}

void gli_fb_save_cpu_buffer(u32 _address, u32 _size, u32 _width)
{
	list_save_buffer(_address, G_IM_FMT_RGBA, (u16)_size, (u16)_width, 1);
}

void gli_fb_copy_from_rdram(u32 _address, bool _useAlpha)
{
	gli_r2cb_copy_from_rdram(_address, _useAlpha);
}

void gli_fb_render(void)
{
	list_render_buffer();
}

void gli_fb_clear_changed(void)
{
	FrameBuffer *pBuffer;
	gDP.colorImage.changed = FALSE;
	pBuffer = list_find(*REG.VI_ORIGIN);
	if (pBuffer != NULL)
		pBuffer->fb.m_changed = 0;
}

FrameBuffer *gli_fb_current(void)
{
	return s_pCurrent;
}

void gli_fb_set_current(FrameBuffer *_pBuffer)
{
	s_pCurrent = _pBuffer;
}

FrameBuffer *gli_fb_drawn(void)
{
	if (s_pCurrent != NULL || config.frameBufferEmulation.enable != 0 || s_fbs.count == 0)
		return s_pCurrent;
	return OLDEST();
}

gli_fb *gli_fb_of(FrameBuffer *_pBuffer)
{
	return _pBuffer != NULL ? &_pBuffer->fb : NULL;
}

const gli_fb *gli_fb_current_info(void)
{
	return s_pCurrent != NULL ? &s_pCurrent->fb : NULL;
}

bool gli_fb_current_has_depth(void)
{
	return s_pCurrent != NULL && s_pCurrent->fb.m_pDepthBuffer != NULL;
}

bool gli_fb_is_at(u32 _address)
{
	return list_get(_address) != NULL;
}

u32 gli_fb_start_address(const FrameBuffer *_pBuffer)
{
	return _pBuffer->fb.m_startAddress;
}

void gli_fb_make_current(u32 _address)
{
	FrameBuffer *pBuffer = list_find(_address);
	if (pBuffer != NULL) {
		s_pCurrent = pBuffer;
		pBuffer->fb.m_sok = 0;
		list_set_current_draw_buffer();
	}
}

bool gli_fb_is_cpu(const FrameBuffer *_pBuffer)
{
	return _pBuffer->fb.m_cfb;
}

void gli_fb_remove(u32 _address)
{
	list_remove_buffer(_address);
}

void gli_fb_set_copy_buffer(FrameBuffer *_pBuffer)
{
	s_pCopy = _pBuffer;
}

FrameBuffer *gli_fb_find_tmp(u32 _address)
{
	const u32 slot = gli_fb_list_find_other(&s_fbs, _address);
	return slot != GLI_FB_MAX ? SLOT(slot) : NULL;
}

void gli_fb_bind_draw(const FrameBuffer *_pBuffer)
{
	BIND_FB(gli_ctx.drawFramebuffer, _pBuffer->fb.m_FBO);
}

void gli_fb_set_current_draw_buffer(void)
{
	list_set_current_draw_buffer();
}

void gli_fb_add_address(u32 _address, u32 _size)
{
	gli_r2cb_add_address(_address, _size);
}

bool gli_fb_is_depth(const FrameBuffer *_pBuffer)
{
	return _pBuffer->fb.m_isDepthBuffer;
}

void gli_fb_copy_depth_chunk(u32 _address)
{
	gli_d2r_copy_chunk_to_rdram(_address);
}

void gli_fb_copy_chunk(u32 _address)
{
	gli_c2r_copy_chunk_to_rdram(_address);
}

void gli_fb_copy_to_rdram(u32 _address, bool _sync)
{
	gli_c2r_copy_to_rdram(_address, _sync);
}

/* What GLideN64 draws is only on the GPU. If a game draws a buffer once and keeps using it (golf
 * course, status bar), it would be missing after loading a state. So write every color buffer to
 * RDRAM when saving. */
u8 *gli_rdram_fuer(u32 a, u32 n);   /* like in ColorBufferToRDRAM.c */
static u32 s_sfb_n, s_sfb_adr[GLI_FB_MAX], s_sfb_len[GLI_FB_MAX];   /* saved ranges of the live RDRAM */
static u8 *s_sfb_kopie[GLI_FB_MAX];
static struct {
	u32 adr, size;
	u8 c2r, cleared, fp, ok;
	u8 *abdruck;
} s_sfb_feld[GLI_FB_MAX];
static u32 s_sfb_feld_n;
void pow2_gl_fb_rdram_zurueck(void)
{   /* called right after the RDRAM was saved, the running game never sees the change */
	u32 i;
	for (i = 0; i < s_sfb_n; ++i) {
		memcpy(gli_rdram_fuer(s_sfb_adr[i], s_sfb_len[i]) + s_sfb_adr[i], s_sfb_kopie[i], s_sfb_len[i]);
		free(s_sfb_kopie[i]); s_sfb_kopie[i] = NULL;
	}
	{   /* put the buffer state back, so it matches the live RDRAM again */
		u32 k, pos;
		for (k = 0; k < s_sfb_feld_n; ++k) {
			for (pos = 0; pos < s_fbs.count; ++pos) {
				gli_fb *fb = &AT(pos)->fb;
				if (fb->m_isDepthBuffer || fb->m_startAddress != s_sfb_feld[k].adr)
					continue;
				fb->m_copiedToRdram = s_sfb_feld[k].c2r;
				fb->m_cleared = s_sfb_feld[k].cleared;
				fb->m_fingerprint = s_sfb_feld[k].fp;
				if (s_sfb_feld[k].ok && fb->m_RdramCopy != NULL && s_sfb_feld[k].size <= fb->m_RdramCopyCapacity) {
					if (s_sfb_feld[k].size) memcpy(fb->m_RdramCopy, s_sfb_feld[k].abdruck, s_sfb_feld[k].size);
					fb->m_RdramCopySize = s_sfb_feld[k].size;
				}
				break;
			}
			free(s_sfb_feld[k].abdruck); s_sfb_feld[k].abdruck = NULL;
		}
		s_sfb_feld_n = 0;
	}
	s_sfb_n = 0;
}
void pow2_gl_fb_ins_rdram(void)
{
	u32 pos, n = 0, adr[GLI_FB_MAX];
	extern void pow2_glf_warte(void);
	if (s_fbs.count == 0 || gli_FBInfo_supported())   /* games using FBInfo read it themselves */
		return;
	pow2_glf_warte();   /* never two threads in GLideN64 */
	pow2_gl_fb_rdram_zurueck();   /* clean up after an aborted save */
	for (pos = 0; pos < s_fbs.count && n < GLI_FB_MAX; ++pos) {
		gli_fb *fb = &AT(pos)->fb;
		if (fb->m_isDepthBuffer || fb->m_isOBScreen || fb->m_width == 0 || fb->m_height == 0)
			continue;
		/* never displayed, may contain code or data */
		if (pow2_rdram_bootcode &&
		    pow2_rdram_bootcode(fb->m_startAddress,
		                        (fb->m_width << fb->m_size >> 1) *
		                            fb->m_height)) { /* there is game code in this range, never write to it */
			continue;
		}
		/* only buffers drawn since the last load whose RDRAM still belongs to them */
		if (s_standfb_geladen && fb->m_swapCount <= s_standfb_lade) { continue; }
		{   /* only if it is certain, gli_fb_is_valid also returns 1 if it can't tell */
			const u32 stride = fb->m_width << fb->m_size >> 1;
			u32 len = stride * fb->m_height, beleg = 0, slen;
			if (fb->m_startAddress > RDRAMSize) { continue; }   /* RDRAMSize is the last address */
			if (fb->m_startAddress + len > RDRAMSize + 1) len = RDRAMSize + 1 - fb->m_startAddress;
			{   /* covers everything gli_c2r_copy_to_rdram may write */
				const u32 weiss = VI.width * VI.height * (fb->m_size == 3 ? 4 : 2)   /* 3 = G_IM_SIZ_32b */;
				slen = (len > weiss ? len : weiss) + 8;
				if (fb->m_startAddress + slen > RDRAMSize + 1) slen = RDRAMSize + 1 - fb->m_startAddress;
			}
			if (fb->m_cleared) beleg = gli_fb_rdram_cleared_valid(fb) ? 1 : 9;
			else if (fb->m_fingerprint) beleg = gli_fb_rdram_mark_valid(fb->m_startAddress) ? 2 : 9;
			else if (fb->m_RdramCopySize != 0) {
				if (fb->m_RdramCopySize < len)   /* the snapshot is from a smaller height, compare that part */
					beleg =
					    memcmp(gli_rdram_fuer(fb->m_startAddress, fb->m_RdramCopySize) + fb->m_startAddress,
						       fb->m_RdramCopy, fb->m_RdramCopySize) == 0
					        ? 4
					        : 9;
				else
					beleg = memcmp(gli_rdram_fuer(fb->m_startAddress, len) + fb->m_startAddress,
					               fb->m_RdramCopy, len) == 0
					            ? 3
					            : 9;
			}
			if (beleg == 0 || beleg >= 8) { continue; }
			if (s_sfb_n < GLI_FB_MAX) {   /* save the live RDRAM, pow2_gl_fb_rdram_zurueck writes it back */
				u8 *k = (u8 *)malloc(slen);
				if (!k) { continue; }
				memcpy(k, gli_rdram_fuer(fb->m_startAddress, slen) + fb->m_startAddress, slen);
				s_sfb_adr[s_sfb_n] = fb->m_startAddress;
				s_sfb_len[s_sfb_n] = slen;
				s_sfb_kopie[s_sfb_n++] = k;
			} else { continue; }
		}
		if (s_sfb_feld_n < GLI_FB_MAX) {   /* save the state before writing */
			const u32 sz = fb->m_RdramCopySize;
			s_sfb_feld[s_sfb_feld_n].adr = fb->m_startAddress; s_sfb_feld[s_sfb_feld_n].size = sz;
			s_sfb_feld[s_sfb_feld_n].c2r = fb->m_copiedToRdram;
			s_sfb_feld[s_sfb_feld_n].cleared = fb->m_cleared;
			s_sfb_feld[s_sfb_feld_n].fp = fb->m_fingerprint;
			s_sfb_feld[s_sfb_feld_n].abdruck = sz ? (u8 *)malloc(sz) : NULL;
			s_sfb_feld[s_sfb_feld_n].ok =
			    (sz == 0 || (s_sfb_feld[s_sfb_feld_n].abdruck != NULL && fb->m_RdramCopy != NULL));
			if (sz && s_sfb_feld[s_sfb_feld_n].ok) memcpy(s_sfb_feld[s_sfb_feld_n].abdruck, fb->m_RdramCopy, sz);
			s_sfb_feld_n++;
		}
		adr[n++] = fb->m_startAddress;
	}
	{   /* finish pending copies first, and leave the reader as it was */
		const int hatte = gli_c2r_stand_vor();
		for (pos = 0; pos < n; ++pos)
			gli_c2r_copy_to_rdram(adr[pos], 1);
		gli_c2r_stand_nach(hatte);
		s_gfb_stand_n = 0;
		for (pos = 0; pos < n && s_gfb_stand_n < GFB_MAX; ++pos) { FrameBuffer *b = list_find(adr[pos]); u32 nn;
			if (b == NULL || b->fb.m_cfb || b->fb.m_size < G_IM_SIZ_16b || b->fb.m_height < 2 ||
			    b->fb.m_width > 640)
				continue;
			{
				pow2_gfb_e *e = &s_gfb_stand[s_gfb_stand_n];
				memset(e, 0, sizeof(*e));
				e->adr = adr[pos];
				e->w = b->fb.m_width;
				e->h = (u16)b->fb.m_height;
				e->size = (u8)b->fb.m_size;
				e->summe = pow2_g19_summe(e->adr, (u32)(e->w << e->size >> 1) * e->h, &nn);
				if (nn)
					s_gfb_stand_n++;
			}
		}
	}
	gli_fb_set_current_draw_buffer();
}

void gli_fb_fill_info(void *_pinfo, u32 _size)
{
	FBInfoEntry *pInfo = (FBInfoEntry *)_pinfo;
	u32 idx = 0;
	u32 pos;
	for (pos = 0; pos < s_fbs.count; ++pos) {
		const gli_fb *pBuffer = &AT(pos)->fb;
		if (pBuffer->m_width == VI.width && !pBuffer->m_cfb && !pBuffer->m_isDepthBuffer) {
			pInfo[idx].addr = pBuffer->m_startAddress;
			pInfo[idx].width = pBuffer->m_width;
			pInfo[idx].height = pBuffer->m_height;
			pInfo[idx++].size = pBuffer->m_size;
			if (idx >= _size)
				return;
		}
	}
}

bool gli_depth_current(u32 *_address, u32 *_width)
{
	const DepthBuffer *pDepthBuffer = gli_depth_current_buffer();
	if (pDepthBuffer == NULL)
		return 0;
	*_address = pDepthBuffer->m_address;
	*_width = pDepthBuffer->m_width;
	return 1;
}

void gli_fb_clear_depth_buffer(DepthBuffer *_pDepthBuffer)
{
	u32 pos;
	for (pos = 0; pos < s_fbs.count; ++pos) {
		gli_fb *pBuffer = &AT(pos)->fb;
		if (pBuffer->m_pDepthBuffer == _pDepthBuffer)
			pBuffer->m_pDepthBuffer = NULL;
	}
}

void gli_fb_attach_depth_buffer(void)
{
	list_attach_depth_buffer();
}

void gli_fb_set_is_depth(FrameBuffer *_pBuffer)
{
	_pBuffer->fb.m_isDepthBuffer = 1;
}

bool gli_fb_has_texture(const FrameBuffer *_pBuffer)
{
	return _pBuffer->fb.m_pTexture != NULL;
}

/*---------------buffers of their own: the stereo left eye, post-processing-------------*/

static FrameBuffer *own_buffer_new(void)
{
	FrameBuffer *pBuffer = (FrameBuffer *)malloc(sizeof(FrameBuffer));
	if (pBuffer != NULL)
		gli_fb_make(&pBuffer->fb);
	return pBuffer;
}

static void own_buffer_delete(FrameBuffer *_pBuffer)
{
	if (_pBuffer == NULL)
		return;
	gli_fb_free(&_pBuffer->fb);
	free(_pBuffer);
}

/* a texture for a buffer of its own, attached to its frame buffer */
static void own_buffer_attach(FrameBuffer *_pBuffer, u32 _filter)
{
	gli_tex *pTexture = _pBuffer->fb.m_pTexture;
	gli_init_texture_params initParams = GLI_INIT_TEXTURE_PARAMS_DEFAULT;
	gli_tex_parameters setParams = GLI_TEX_PARAMETERS_DEFAULT;
	gli_fb_render_target bufTarget = GLI_FB_RENDER_TARGET_DEFAULT;

	initParams.handle = (u32)pTexture->name;
	initParams.width = pTexture->realWidth;
	initParams.height = pTexture->realHeight;
	initParams.internalFormat = gli_ctx.ops->convertInternalTextureFormat(gli_ctx.impl, GLI_ICF_RGBA8);
	initParams.format = GLI_CF_RGBA;
	initParams.dataType = GLI_DT_UNSIGNED_BYTE;
	gli_ctx.ops->init2DTexture(gli_ctx.impl, &initParams);

	setParams.handle = (u32)pTexture->name;
	setParams.target = GLI_TT_TEXTURE_2D;
	setParams.minFilter = _filter;
	setParams.magFilter = _filter;
	gli_ctx.ops->setTextureParameters(gli_ctx.impl, &setParams);

	bufTarget.bufferHandle = _pBuffer->fb.m_FBO;
	bufTarget.bufferTarget = gli_ctx.drawFramebuffer;
	bufTarget.attachment = GLI_BA_COLOR_ATTACHMENT0;
	bufTarget.textureTarget = GLI_TT_TEXTURE_2D;
	bufTarget.textureHandle = pTexture->name;
	gli_ctx.ops->addFrameBufferRenderTarget(gli_ctx.impl, &bufTarget);
}

/* the stereo left eye: a copy of the buffer's color image */
static FrameBuffer *create_stereo_buffer(const FrameBuffer *_pMainBuffer)
{
	FrameBuffer *pLeftEye = own_buffer_new();
	const gli_fb *main = &_pMainBuffer->fb;
	const gli_tex *pMainTexture = main->m_pTexture;
	gli_tex *pTexture;

	if (pLeftEye == NULL)
		return NULL;
	pTexture = pLeftEye->fb.m_pTexture;

	pLeftEye->fb.m_startAddress = main->m_startAddress;
	pLeftEye->fb.m_width = main->m_width;
	pLeftEye->fb.m_height = main->m_height;
	pLeftEye->fb.m_size = main->m_size;
	pLeftEye->fb.m_scale = main->m_scale;

	pTexture->format = G_IM_FMT_RGBA;
	pTexture->size = pMainTexture->size;
	pTexture->address = pMainTexture->address;
	pTexture->clampS = 1;
	pTexture->clampT = 1;
	pTexture->clampWidth = pMainTexture->clampWidth;
	pTexture->clampHeight = pMainTexture->clampHeight;
	pTexture->frameBufferTexture = GLI_TEX_FB_ONE_SAMPLE;
	pTexture->maskS = 0;
	pTexture->maskT = 0;
	pTexture->mirrorS = 0;
	pTexture->mirrorT = 0;
	pTexture->width = pMainTexture->width;
	pTexture->height = pMainTexture->height;
	pTexture->realWidth = pMainTexture->realWidth;
	pTexture->realHeight = pMainTexture->realHeight;
	pTexture->textureBytes = pTexture->realWidth * pTexture->realHeight * 4;

	own_buffer_attach(pLeftEye, GLI_TP_FILTER_LINEAR);
	return pLeftEye;
}

bool gli_fb_stereo_copy(FrameBuffer *_pBuffer, FrameBuffer **_ppLeftEye)
{
	const gli_tex *pSource = _pBuffer->fb.m_pTexture;
	FrameBuffer *pLeftEye = *_ppLeftEye;
	bool copied;
	gli_blit_params params = GLI_BLIT_PARAMS_DEFAULT;

	if (pLeftEye == NULL ||
		pLeftEye->fb.m_pTexture->realWidth != pSource->realWidth ||
		pLeftEye->fb.m_pTexture->realHeight != pSource->realHeight) {
		own_buffer_delete(pLeftEye);
		pLeftEye = create_stereo_buffer(_pBuffer);
		*_ppLeftEye = pLeftEye;
		if (pLeftEye == NULL)
			return 0;
	}

	params.readBuffer = _pBuffer->fb.m_FBO;
	if (pSource->frameBufferTexture == GLI_TEX_FB_MULTI_SAMPLE) {
		gli_fb_resolve_texture(&_pBuffer->fb, 1);
		params.readBuffer = _pBuffer->fb.m_resolveFBO;
	}

	params.drawBuffer = pLeftEye->fb.m_FBO;
	params.srcX0 = 0;
	params.srcY0 = 0;
	params.srcX1 = pSource->realWidth;
	params.srcY1 = pSource->realHeight;
	params.dstX0 = 0;
	params.dstY0 = 0;
	params.dstX1 = pLeftEye->fb.m_pTexture->realWidth;
	params.dstY1 = pLeftEye->fb.m_pTexture->realHeight;
	params.mask = GLI_BM_COLOR_BUFFER;
	params.filter = GLI_TP_FILTER_NEAREST;

	copied = gli_ctx.ops->blitFramebuffers(gli_ctx.impl, &params);

	BIND_FB(gli_ctx.drawFramebuffer, 0);
	return copied;
}

void gli_fb_stereo_delete(FrameBuffer *_pBuffer)
{
	own_buffer_delete(_pBuffer);
}

/* post-processing */
FrameBuffer *gli_fb_pp_create(const FrameBuffer *_pMainBuffer)
{
	FrameBuffer *pResultBuffer = own_buffer_new();
	const gli_tex *pMainTexture = _pMainBuffer->fb.m_pTexture;
	gli_tex *pTexture;

	if (pResultBuffer == NULL)
		return NULL;
	pResultBuffer->fb.m_width = _pMainBuffer->fb.m_width;
	pResultBuffer->fb.m_height = _pMainBuffer->fb.m_height;
	pResultBuffer->fb.m_scale = _pMainBuffer->fb.m_scale;

	pTexture = pResultBuffer->fb.m_pTexture;
	pTexture->format = G_IM_FMT_RGBA;
	pTexture->clampS = 1;
	pTexture->clampT = 1;
	pTexture->frameBufferTexture = GLI_TEX_FB_ONE_SAMPLE;
	pTexture->maskS = 0;
	pTexture->maskT = 0;
	pTexture->mirrorS = 0;
	pTexture->mirrorT = 0;
	pTexture->realWidth = pMainTexture->realWidth;
	pTexture->realHeight = pMainTexture->realHeight;
	pTexture->textureBytes = pTexture->realWidth * pTexture->realHeight * 4;

	own_buffer_attach(pResultBuffer, GLI_TP_FILTER_NEAREST);
	assert(!gli_ctx.ops->isFramebufferError(gli_ctx.impl));
	return pResultBuffer;
}

void gli_fb_pp_draw(FrameBuffer *_pBuffer, FrameBuffer *_pResult, struct gli_cprog *_pShader)
{
	gli_tex *pTextureOriginal;
	gli_tex *pDstTex;
	gli_copy_params copyParams;

	if (_pBuffer->fb.m_pTexture->frameBufferTexture == GLI_TEX_FB_MULTI_SAMPLE) {
		gli_fb_resolve_texture(&_pBuffer->fb, 1);
		pTextureOriginal = _pBuffer->fb.m_pResolveTexture;
	} else
		pTextureOriginal = _pBuffer->fb.m_pTexture;

	BIND_FB(gli_ctx.readFramebuffer, 0);
	BIND_FB(gli_ctx.drawFramebuffer, _pResult->fb.m_FBO);

	pDstTex = _pResult->fb.m_pTexture;
	memset(&copyParams, 0, sizeof(copyParams));
	copyParams.r.srcX0 = 0;
	copyParams.r.srcY0 = 0;
	copyParams.r.srcX1 = pTextureOriginal->realWidth;
	copyParams.r.srcY1 = pTextureOriginal->realHeight;
	copyParams.r.srcWidth = pTextureOriginal->realWidth;
	copyParams.r.srcHeight = pTextureOriginal->realHeight;
	copyParams.r.dstX0 = 0;
	copyParams.r.dstY0 = 0;
	copyParams.r.dstX1 = pDstTex->realWidth;
	copyParams.r.dstY1 = pDstTex->realHeight;
	copyParams.r.dstWidth = pDstTex->realWidth;
	copyParams.r.dstHeight = pDstTex->realHeight;
	copyParams.tex[0] = pTextureOriginal;
	copyParams.filter = GLI_TP_FILTER_NEAREST;
	copyParams.combiner = _pShader;

	gli_drawer_copy(&copyParams);

	BIND_FB(gli_ctx.drawFramebuffer, 0);

	gli_ctx.ops->resetShaderProgram(gli_ctx.impl);
}

void gli_fb_delete(FrameBuffer *_pBuffer)
{
	own_buffer_delete(_pBuffer);
}
