#include <math.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include <boolean.h>

#include "Types.h"
#include "GBI.h"
#include "RSP.h"
#include "gDP.h"
#include "gSP.h"
#include "gli_drawer.h"
#include "gli_tri_clip.h"
#include "Graphics/gli_context.h"

void gli_drawer_add_triangle(s32 _v0, s32 _v1, s32 _v2)
{
	SPVertex *vertices = gli_tris.vertices;
	u16 *elements = gli_tris.elements;
	const u32 firstIndex = gli_tris.num;
	u32 num = firstIndex;
	u32 i;

	elements[num++] = (u16)_v0;
	elements[num++] = (u16)_v1;
	elements[num++] = (u16)_v2;
	gli_tris.num = num;
	if (gli_tris.maxElement < _v0)
		gli_tris.maxElement = _v0;
	if (gli_tris.maxElement < _v1)
		gli_tris.maxElement = _v1;
	if (gli_tris.maxElement < _v2)
		gli_tris.maxElement = _v2;

	gli_tris.modify |= vertices[_v0].modify | vertices[_v1].modify | vertices[_v2].modify;

	if ((gSP.geometryMode & G_LIGHTING) == 0) {
		if ((gSP.geometryMode & G_SHADE) == 0) {
			/* Prim shading */
			for (i = firstIndex; i < num; ++i) {
				SPVertex *vtx = &vertices[elements[i]];
				vtx->flat_r = gDP.primColor.r;
				vtx->flat_g = gDP.primColor.g;
				vtx->flat_b = gDP.primColor.b;
				vtx->flat_a = gDP.primColor.a;
			}
		} else if ((gSP.geometryMode & G_SHADING_SMOOTH) == 0) {
			/* Flat shading */
			const SPVertex *vtx0 = &vertices[elements[firstIndex + (((RSP.w1 >> 24) & 3) % 3)]];
			const f32 r = vtx0->r, g = vtx0->g, b = vtx0->b, a = vtx0->a;
			for (i = firstIndex; i < num; ++i) {
				SPVertex *vtx = &vertices[elements[i]];
				vtx->r = vtx->flat_r = r;
				vtx->g = vtx->flat_g = g;
				vtx->b = vtx->flat_b = b;
				vtx->a = vtx->flat_a = a;
			}
		}
	}

	if (gDP.otherMode.depthSource == G_ZS_PRIM) {
		for (i = firstIndex; i < num; ++i) {
			SPVertex *vtx = &vertices[elements[i]];
			vtx->z = gDP.primDepth.z * vtx->w;
		}
	}

	if (!gli_ctx.clipControl) {
		if (gli_GBI->NoN && gDP.otherMode.depthCompare == 0 && gDP.otherMode.depthUpdate == 0) {
			for (i = firstIndex; i < num; ++i)
				vertices[elements[i]].z = 0.0f;
		}
	}

	for (i = firstIndex; i < num && gli_tris.clip == 0; ++i)   /* the result is only 0 or 1, stop at the first hit */
		gli_tris.clip |= gli_tri_clip_vertex_outside(&vertices[elements[i]]);
}

bool gli_drawer_is_rejected(s32 _v0, s32 _v1, s32 _v2)
{
	static gDPScissor rejectBox;
	s32 verts[3];
	f32 ySign;
	u32 i;
#if defined(__aarch64__)
	float32x4_t mal, rand4;
#endif

	if (!gli_GBI->Rej || gSP.clipRatio < 2)
		return false;

	if ((gDP.changed & CHANGED_REJECT_BOX) != 0) {
		const f32 scissorWidth2 = (gDP.scissor.lrx - gDP.scissor.ulx) * (gSP.clipRatio - 1) * 0.5f;
		const f32 scissorHeight2 = (gDP.scissor.lry - gDP.scissor.uly) * (gSP.clipRatio - 1) * 0.5f;
		rejectBox.ulx = gDP.scissor.ulx - scissorWidth2;
		rejectBox.lrx = gDP.scissor.lrx + scissorWidth2;
		rejectBox.uly = gDP.scissor.uly - scissorHeight2;
		rejectBox.lry = gDP.scissor.lry + scissorHeight2;
		gDP.changed ^= CHANGED_REJECT_BOX;
	}
	verts[0] = _v0;
	verts[1] = _v1;
	verts[2] = _v2;
	ySign = gli_GBI->negativeY ? -1.0f : 1.0f;
#if defined(__aarch64__)
	{
		const f32 a[4] = { gSP.viewport.vscale[0], -gSP.viewport.vscale[0], gSP.viewport.vscale[1] * ySign, -gSP.viewport.vscale[1] * ySign };
		const f32 b[4] = { gSP.viewport.vtrans[0] - rejectBox.ulx, rejectBox.lrx - gSP.viewport.vtrans[0],
			gSP.viewport.vtrans[1] - rejectBox.uly, rejectBox.lry - gSP.viewport.vtrans[1] };
		mal = vld1q_f32(a);
		rand4 = vld1q_f32(b);
	}
#endif
	for (i = 0; i < 3; ++i) {
		const SPVertex *v = &gli_tris.vertices[verts[i]];
		f32 sx, sy;
#if defined(__aarch64__)
		/* Distance to all four sides times w, without a division. If it is clearly inside or outside, that's enough. */
		if (v->w > 1e-6f && v->w < 1e12f) {
			const float32x2_t xy = vld1_f32(&v->x);
			const float32x4_t d = vfmaq_n_f32(vmulq_f32(vcombine_f32(vdup_lane_f32(xy, 0), vdup_lane_f32(xy, 1)), mal), rand4, v->w);
			const f32 kl = vminvq_f32(d), rd = v->w * 0.5f;
			if (kl > rd)
				continue;
			if (kl < -rd)
				return true;
		}
#endif
		sx = gSP.viewport.vtrans[0] + (v->x / v->w) * gSP.viewport.vscale[0];
		if (sx < rejectBox.ulx)
			return true;
		if (sx > rejectBox.lrx)
			return true;
		sy = gSP.viewport.vtrans[1] + (v->y / v->w) * gSP.viewport.vscale[1] * ySign;
		if (sy < rejectBox.uly)
			return true;
		if (sy > rejectBox.lry)
			return true;
	}
	return false;
}

/* Screen space position of vertex @_v */
static void line_end(SPVertex *_out, const SPVertex *_v, f32 _ySign)
{
	*_out = *_v;
	_out->x = _out->x / _out->w * gSP.viewport.vscale[0] + gSP.viewport.vtrans[0];
	_out->y = _ySign * _out->y / _out->w * gSP.viewport.vscale[1] + gSP.viewport.vtrans[1];
	_out->z = _out->z / _out->w * gSP.viewport.vscale[2] + gSP.viewport.vtrans[2];
}

void gli_drawer_thick_line(SPVertex *_out, u32 _v0, u32 _v1, f32 _halfWidth, u32 _flag)
{
	SPVertex *vertices = gli_tris.vertices;
	const f32 ySign = gli_GBI->negativeY ? -1.0f : 1.0f;

	if ((gSP.geometryMode & G_LIGHTING) == 0) {
		SPVertex *vtx1 = &vertices[_v0];
		SPVertex *vtx2 = &vertices[_v1];
		if ((gSP.geometryMode & G_SHADE) == 0) {
			vtx1->flat_r = vtx2->flat_r = gDP.primColor.r;
			vtx1->flat_g = vtx2->flat_g = gDP.primColor.g;
			vtx1->flat_b = vtx2->flat_b = gDP.primColor.b;
			vtx1->flat_a = vtx2->flat_a = gDP.primColor.a;
		} else if ((gSP.geometryMode & G_SHADING_SMOOTH) == 0) {
			/* flat shading takes the color of vertex @_flag */
			const SPVertex *vtx0 = &vertices[_flag];
			const f32 r = vtx0->r, g = vtx0->g, b = vtx0->b, a = vtx0->a;
			vtx1->r = vtx1->flat_r = r;
			vtx1->g = vtx1->flat_g = g;
			vtx1->b = vtx1->flat_b = b;
			vtx1->a = vtx1->flat_a = a;
			vtx2->r = vtx2->flat_r = r;
			vtx2->g = vtx2->flat_g = g;
			vtx2->b = vtx2->flat_b = b;
			vtx2->a = vtx2->flat_a = a;
		}
	}

	line_end(&_out[0], &vertices[_v0], ySign);
	_out[1] = _out[0];
	line_end(&_out[2], &vertices[_v1], ySign);
	_out[3] = _out[2];

	if (fabs(_out[0].y - _out[2].y) < 0.0001) {
		const f32 y = _out[0].y;
		_out[0].y = _out[2].y = y - _halfWidth;
		_out[1].y = _out[3].y = y + _halfWidth;
	} else if (fabs(_out[0].x - _out[2].x) < 0.0001) {
		const f32 x = _out[0].x;
		_out[0].x = _out[2].x = x - _halfWidth;
		_out[1].x = _out[3].x = x + _halfWidth;
	} else {
		const f32 x0 = _out[0].x, y0 = _out[0].y;
		const f32 x1 = _out[2].x, y1 = _out[2].y;
		const f32 dx = x1 - x0;
		const f32 dy = y1 - y0;
		const f32 len = sqrtf(dx * dx + dy * dy);
		const f32 wx = dy * _halfWidth / len;
		const f32 wy = dx * _halfWidth / len;
		_out[0].x = x0 + wx; _out[0].y = y0 - wy;
		_out[1].x = x0 - wx; _out[1].y = y0 + wy;
		_out[2].x = x1 + wx; _out[2].y = y1 - wy;
		_out[3].x = x1 - wx; _out[3].y = y1 + wy;
	}
}
