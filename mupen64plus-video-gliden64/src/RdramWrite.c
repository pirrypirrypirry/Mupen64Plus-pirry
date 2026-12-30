#include <math.h>

#include <retro_inline.h>

#include "Types.h"
#include "N64.h"
#include "GBI.h"
#include "VI.h"
#include "gli_textures.h"
#include "gli_rdram_write.h"
u8 *gli_rdram_fuer(u32 a, u32 n);

/* One loop per format with its conversion inlined, so a pixel costs no
 * call. A copy starting mid-row writes the rest of that row first; an
 * odd start backs up a pixel to keep the swapped pairs whole */
#define DEFINE_WRITE(name, TSrc, TDst, XOR, TEST, CONV) \
void name(const TSrc *_src, const gli_rdram_write *_w) \
{ \
	TDst *dst = (TDst *)(gli_rdram_fuer(_w->startAddress, (_w->numPixels + 2u) << (_w->size - 1)) + _w->startAddress); \
	u32 numPixels = _w->numPixels; \
	u32 chunkStart = ((_w->startAddress - _w->bufferAddress) >> (_w->size - 1)) % _w->width; \
	u32 numStored = 0, y = 0, dsty = 0, x; \
	TSrc c; \
	if (chunkStart % 2 != 0) { \
		--chunkStart; \
		--dst; \
		++numPixels; \
	} \
	if (chunkStart > 0) { \
		for (x = chunkStart; x < _w->width; ++x) { \
			c = _src[x]; \
			if (c != (TEST)) \
				dst[numStored ^ (XOR)] = CONV(c); \
			++numStored; \
		} \
		++y; \
		dst += numStored; \
	} \
	for (; y < _w->height; ++y) { \
		for (x = 0; x < _w->width && numStored < numPixels; ++x) { \
			c = _src[x + y * _w->srcStride]; \
			if (c != (TEST)) \
				dst[(x + dsty * _w->width) ^ (XOR)] = CONV(c); \
			++numStored; \
		} \
		++dsty; \
	} \
}

typedef union
{
	struct
	{
		u8 r, g, b, a;
	} c;
	u32 raw;
} rgba_px;

static INLINE u32 to_rgba32(u32 _c)
{
	rgba_px p;
	p.raw = _c;
	return ((u32)p.c.r << 24) | ((u32)p.c.g << 16) | ((u32)p.c.b << 8) | p.c.a;
}

static INLINE u16 to_rgba16(u32 _c)
{
	rgba_px p;
	p.raw = _c;
	return (u16)(((p.c.r >> 3) << 11) | ((p.c.g >> 3) << 6) | ((p.c.b >> 3) << 1) | (p.c.a == 0 ? 0 : 1));
}

#define TO_R8(c) (c)

u16 gli_depth_to_n64(f32 _z)
{
	static const u16 *zLUT = NULL;
	u32 idx = 0x3FFFF;
	if (zLUT == NULL)
		zLUT = gli_depth_zlut();
	if (_z < 0.0f) {
		idx = 0;
	} else if (_z < 1.0f) {
		u32 v;
		_z *= 262144.0f;
		v = (u32)(f32)floor((double)(_z + 0.5f));
		idx = v < 0x3FFFFU ? v : 0x3FFFFU;
	}
	return zLUT[idx];
}

DEFINE_WRITE(gli_rdram_write_rgba32, u32, u32, 0, 0, to_rgba32)
#if defined(__ARM_NEON) || defined(__aarch64__)
/* NEON loop for gli_rdram_write_rgba16, 8 pixels at a time: convert to 5551, mask pixels that are
 * not 0, swap the halfwords and blend with the old content. Start and end of the row are done like
 * before. */
#include <arm_neon.h>
void gli_rdram_write_rgba16(const u32 *_src, const gli_rdram_write *_w)
{
	u16 *dst = (u16 *)(gli_rdram_fuer(_w->startAddress, (_w->numPixels + 2u) << 1) + _w->startAddress);
	u32 numPixels = _w->numPixels;
	u32 chunkStart = ((_w->startAddress - _w->bufferAddress) >> (_w->size - 1)) % _w->width;
	u32 numStored = 0, y = 0, dsty = 0, x;
	u32 c;
	if (chunkStart % 2 != 0) {
		--chunkStart;
		--dst;
		++numPixels;
	}
	if (chunkStart > 0) {
		for (x = chunkStart; x < _w->width; ++x) {
			c = _src[x];
			if (c != 0)
				dst[numStored ^ 1] = to_rgba16(c);
			++numStored;
		}
		++y;
		dst += numStored;
	}
	for (; y < _w->height; ++y) {
		const u32 *s = _src + y * _w->srcStride;
		u32 b = dsty * _w->width;
		u32 lim = _w->width;
		x = 0;
		if (numStored >= numPixels)
			lim = 0;
		else if (numPixels - numStored < lim)
			lim = numPixels - numStored;
		if ((b & 1) == 0) {
			for (; x + 8 <= lim; x += 8) {
				uint8x8x4_t p = vld4_u8((const uint8_t *)(s + x));
				uint16x8_t r = vshlq_n_u16(vmovl_u8(vshr_n_u8(p.val[0], 3)), 11);
				uint16x8_t g = vshlq_n_u16(vmovl_u8(vshr_n_u8(p.val[1], 3)), 6);
				uint16x8_t bl = vshlq_n_u16(vmovl_u8(vshr_n_u8(p.val[2], 3)), 1);
				uint16x8_t a = vmovl_u8(vand_u8(vtst_u8(p.val[3], p.val[3]), vdup_n_u8(1)));
				uint16x8_t v = vorrq_u16(vorrq_u16(r, g), vorrq_u16(bl, a));
				uint8x8_t o = vorr_u8(vorr_u8(p.val[0], p.val[1]), vorr_u8(p.val[2], p.val[3]));
				uint16x8_t m = vreinterpretq_u16_s16(vmovl_s8(vreinterpret_s8_u8(vtst_u8(o, o))));
				uint16_t *d = dst + b + x;
				uint16x8_t alt = vld1q_u16(d);
				vst1q_u16(d, vbslq_u16(vrev32q_u16(m), vrev32q_u16(v), alt));
			}
		}
		for (; x < lim; ++x) {
			c = s[x];
			if (c != 0)
				dst[(x + b) ^ 1] = to_rgba16(c);
		}
		numStored += lim;
		++dsty;
	}
}
#else
DEFINE_WRITE(gli_rdram_write_rgba16, u32, u16, 1, 0, to_rgba16)
#endif
DEFINE_WRITE(gli_rdram_write_r8, u8, u8, 3, 0, TO_R8)
DEFINE_WRITE(gli_rdram_write_depth, f32, u16, 1, 2.0f, gli_depth_to_n64)
