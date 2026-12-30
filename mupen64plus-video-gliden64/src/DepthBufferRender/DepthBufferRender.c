/***************************************************************** */
/* */
/* Software rendering into N64 depth buffer */
/* Idea and N64 depth value format by Orkin */
/* Polygon rasterization algorithm is taken from FATMAP2 engine by Mats Byggmastar, mri@penti.sit.fi */
/* */
/* Created by Gonetz, Dec 2004 */
/* */
/***************************************************************** */

/***************************************************************** */
/* */
/* Adopted for GLideN64 by Gonetz, Dec 2016 */
/* */
/***************************************************************** */

#include <retro_miscellaneous.h>
#include <retro_inline.h>
#include "N64.h"
#include "gDP.h"
#include "DepthBufferRender.h"
#include <stdlib.h>

/* Inner loop of gli_Rasterize_in, 4 pixels at a time, same results as the scalar loop. With an even base the lanes are swapped in pairs (vrev32) because of the ^1. */
#if defined(__aarch64__)
#include <arm_neon.h>
static inline void tief_spanne(u16 *destptr, int shift, int width, int z, int dzdx, const u16 *zLUT)
{
	int x = 0;
	/* odd base: one scalar pixel first */
	if (((shift + x) & 1) && x < width) {
		int t = z / 8192;
		u16 e;
		int idx = (shift + x) ^ 1;
		if (t < 0) t = 0;
		e = zLUT[t];
		if (e < destptr[idx]) destptr[idx] = e;
		z = (int)((unsigned)z + (unsigned)dzdx);
		x++;
	}
	if (width - x >= 4) {
		const int32x4_t schritt = vmulq_n_s32((int32x4_t){0, 1, 2, 3}, dzdx);
		const int32x4_t null = vdupq_n_s32(0);
		const int32x4_t d4 = vdupq_n_s32((int)((unsigned)dzdx * 4u));
		int32x4_t zv = vaddq_s32(vdupq_n_s32(z), schritt);
		for (; width - x >= 4; x += 4) {
			int32x4_t t = vmaxq_s32(vshrq_n_s32(zv, 13), null);
			uint16x4_t e = vdup_n_u16(0), d, m;
			u16 *p = destptr + shift + x;   /* even base */
			e = vld1_lane_u16(zLUT + vgetq_lane_s32(t, 0), e, 1);
			e = vld1_lane_u16(zLUT + vgetq_lane_s32(t, 1), e, 0);
			e = vld1_lane_u16(zLUT + vgetq_lane_s32(t, 2), e, 3);
			e = vld1_lane_u16(zLUT + vgetq_lane_s32(t, 3), e, 2);
			d = vld1_u16(p);
			m = vmin_u16(d, e);
			vst1_u16(p, m);
			zv = vaddq_s32(zv, d4);
		}
		z = vgetq_lane_s32(zv, 0);
	}
	for (; x < width; x++) {
		int t = z / 8192;
		u16 e;
		int idx = (shift + x) ^ 1;
		if (t < 0) t = 0;
		e = zLUT[t];
		if (e < destptr[idx]) destptr[idx] = e;
		z = (int)((unsigned)z + (unsigned)dzdx);
	}
}
#define TIEF_SPANNE_NEON 1
#endif

 


static vertexi * max_vtx;                   /* Max y vertex (ending vertex) */
static vertexi * start_vtx, *end_vtx;      /* First and last vertex in array */
static vertexi * right_vtx, *left_vtx;     /* Current right and left vertex */

static int right_height, left_height;
static int right_x, right_dxdy, left_x, left_dxdy;
static int left_z, left_dzdy;

static INLINE int imul16(int x, int y)        /* (x * y) >> 16 */
{
	return (((s64)x) * ((s64)y)) >> 16;
}

static INLINE int imul14(int x, int y)        /* (x * y) >> 14 */
{
	return (((s64)x) * ((s64)y)) >> 14;
}
static INLINE int idiv16(int x, int y)        /* (x << 16) / y */
{
	x = (((s64)x) << 16) / ((s64)y);
	return x;
}

static INLINE int iceil(int x)
{
	x += 0xffff;
	return (x >> 16);
}

static
void RightSection(void)
{
	int prestep;
	/* Walk backwards trough the vertex array */

	vertexi * v2, *v1 = right_vtx;
	if (right_vtx > start_vtx)
		v2 = right_vtx - 1;
	else
		v2 = end_vtx;         /* Wrap to end of array */
	right_vtx = v2;

	/* v1 = top vertex */
	/* v2 = bottom vertex */

	/* Calculate number of scanlines in this section */

	right_height = iceil(v2->y) - iceil(v1->y);
	if (right_height <= 0)
		return;

	/* Guard against possible div overflows */

	if (right_height > 1) {
		/* OK, no worries, we have a section that is at least */
		/* one pixel high. Calculate slope as usual. */

		int height = v2->y - v1->y;
		right_dxdy = idiv16(v2->x - v1->x, height);
	} else {
		/* Height is less or equal to one pixel. */
		/* Calculate slope = width * 1/height */
		/* using 18:14 bit precision to avoid overflows. */

		int inv_height = (0x10000 << 14) / (v2->y - v1->y);
		right_dxdy = imul14(v2->x - v1->x, inv_height);
	}

	/* Prestep initial values */

	prestep = (iceil(v1->y) << 16) - v1->y;
	right_x = v1->x + imul16(prestep, right_dxdy);
}

static
void LeftSection(void)
{
	int prestep;
	/* Walk forward trough the vertex array */

	vertexi * v2, *v1 = left_vtx;
	if (left_vtx < end_vtx)
		v2 = left_vtx + 1;
	else
		v2 = start_vtx;      /* Wrap to start of array */
	left_vtx = v2;

	/* v1 = top vertex */
	/* v2 = bottom vertex */

	/* Calculate number of scanlines in this section */

	left_height = iceil(v2->y) - iceil(v1->y);
	if (left_height <= 0)
		return;

	/* Guard against possible div overflows */

	if (left_height > 1) {
		/* OK, no worries, we have a section that is at least */
		/* one pixel high. Calculate slope as usual. */

		int height = v2->y - v1->y;
		left_dxdy = idiv16(v2->x - v1->x, height);
		left_dzdy = idiv16(v2->z - v1->z, height);
	} else {
		/* Height is less or equal to one pixel. */
		/* Calculate slope = width * 1/height */
		/* using 18:14 bit precision to avoid overflows. */

		int inv_height = (0x10000 << 14) / (v2->y - v1->y);
		left_dxdy = imul14(v2->x - v1->x, inv_height);
		left_dzdy = imul14(v2->z - v1->z, inv_height);
	}

	/* Prestep initial values */

	prestep = (iceil(v1->y) << 16) - v1->y;
	left_x = v1->x + imul16(prestep, left_dxdy);
	left_z = v1->z + imul16(prestep, left_dzdy);
}


/* takes the target and scissor as arguments, so the depth thread (TiefFaden.c) can call it with the saved state. gli_Rasterize below uses gDP and RDRAM. */
void gli_Rasterize_in(vertexi * vtx, int vertices, int dzdx, const u16 * zLUT, u32 depthBufferWidth, u16 * destptr_in,
	f32 sc_ulx, f32 sc_uly, f32 sc_lrx, f32 sc_lry)
{
	vertexi * min_vtx;
	int min_y;
	int max_y;
	int n;
	u16 * destptr;
	int y1;
	int shift;
	start_vtx = vtx;        /* First vertex in array */

	/* Search trough the vtx array to find min y, max y */
	/* and the location of these structures. */

	min_vtx = vtx;
	max_vtx = vtx;

	min_y = vtx->y;
	max_y = vtx->y;

	vtx++;

	for (n = 1; n < vertices; n++) {
		if (vtx->y < min_y) {
			min_y = vtx->y;
			min_vtx = vtx;
		} else if (vtx->y > max_y) {
			max_y = vtx->y;
			max_vtx = vtx;
		}
		vtx++;
	}

	/* OK, now we know where in the array we should start and */
	/* where to end while scanning the edges of the polygon */

	left_vtx = min_vtx;    /* Left side starting vertex */
	right_vtx = min_vtx;    /* Right side starting vertex */
	end_vtx = vtx - 1;      /* Last vertex in array */

	/* Search for the first usable right section */

	do {
		if (right_vtx == max_vtx)
			return;
		RightSection();
	} while (right_height <= 0);

	/* Search for the first usable left section */

	do {
		if (left_vtx == max_vtx)
			return;
		LeftSection();
	} while (left_height <= 0);

	destptr = destptr_in;
	y1 = iceil(min_y);
	if (y1 >= (int)sc_lry)
		return;

	for (;;) {
		int width;
		int x1 = iceil(left_x);
		if (x1 < (int)sc_ulx)
			x1 = (int)sc_ulx;
		width = iceil(right_x) - x1;
		if (x1 + width >= (int)sc_lrx)
			width = (int)(sc_lrx - x1 - 1);

		if (width > 0 && y1 >= (int)sc_uly) {
			int trueZ;
			int idx;
			u16 encodedZ;
			int x;

			/* Prestep initial z */

			int prestep = (x1 << 16) - left_x;
			int z = left_z + imul16(prestep, dzdx);

			shift = x1 + y1*depthBufferWidth;
#ifdef TIEF_SPANNE_NEON
			
			tief_spanne(destptr, shift, width, z, dzdx, zLUT);
			width = 0;   /* skips the scalar loop below */
#endif
			/*draw to depth buffer */
			for (x = 0; x < width; x++)	{
				trueZ = z / 8192;
				if (trueZ < 0)
					trueZ = 0;
				encodedZ = zLUT[trueZ];
				idx = (shift + x) ^ 1;
				if (encodedZ < destptr[idx])
					destptr[idx] = encodedZ;
				z = MIN(z + dzdx, 0x7fffffff);
			}
		}

		/*destptr += rdp.zi_width; */
		y1++;
		if (y1 >= (int)sc_lry)
			return;

		/* Scan the right side */

		if (--right_height <= 0) {               /* End of this section? */
			do {
				if (right_vtx == max_vtx)
					return;
				RightSection();
			} while (right_height <= 0);
		} else
			right_x += right_dxdy;

		/* Scan the left side */

		if (--left_height <= 0) {                /* End of this section? */
			do {
				if (left_vtx == max_vtx)
					return;
				LeftSection();
			} while (left_height <= 0);
		} else {
			left_x += left_dxdy;
			left_z += left_dzdy;
		}
	}
}

void gli_Rasterize(vertexi * vtx, int vertices, int dzdx, const u16 * zLUT, u32 depthBufferWidth)
{
	gli_Rasterize_in(vtx, vertices, dzdx, zLUT, depthBufferWidth, (u16*)(RDRAM + gDP.depthImageAddress),
		gDP.scissor.ulx, gDP.scissor.uly, gDP.scissor.lrx, gDP.scissor.lry);
}
