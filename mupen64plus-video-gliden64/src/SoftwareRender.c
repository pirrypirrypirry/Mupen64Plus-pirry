#include <assert.h>
#include <stdio.h>   
#include <stdlib.h>
#include <retro_inline.h>
#include "DepthBufferRender/ClipPolygon.h"
#include "DepthBufferRender/DepthBufferRender.h"
#include "gSP.h"
#include "gDP.h"   
#include "SoftwareRender.h"

static INLINE
void clipTest(vertexclip * _vtx)
{
	_vtx->visible = 0;
	if (_vtx->x > gSP.viewport.width)
		_vtx->visible |= RIGHT;
	if (_vtx->x < 0)
		_vtx->visible |= LEFT;
	if (_vtx->y > gSP.viewport.height)
		_vtx->visible |= TOP;
	if (_vtx->y < 0)
		_vtx->visible |= BOT;
}

static
bool calcScreenCoordinates(const SPVertex * const * _vsrc, vertexclip * _vclip, u32 _numVertex, bool * _clockwise)
{
	u32 i;
	float x1;
	float y1;
	float x2;
	float y2;
	u32 cullMode;
	for (i = 0; i < _numVertex; ++i) {
		const SPVertex * v = _vsrc[i];

		if ((v->modify & MODIFY_XY) == 0) {
			_vclip[i].x = gSP.viewport.vtrans[0] + (v->x / v->w) * gSP.viewport.vscale[0];
			_vclip[i].y = gSP.viewport.vtrans[1] + (v->y / v->w) * -gSP.viewport.vscale[1];
		} else {
			_vclip[i].x = v->x;
			_vclip[i].y = v->y;
		}

		if ((v->modify & MODIFY_Z) == 0) {
			_vclip[i].z = (gSP.viewport.vtrans[2] + (v->z / v->w) * gSP.viewport.vscale[2]) * 32767.0f;
		} else {
			_vclip[i].z = v->z * 32767.0f;
		}

		clipTest(&_vclip[i]);
	}

	if (_numVertex > 3) /* Don't cull w-clipped vertices */
		return true;

	/* Check culling */
	x1 = _vclip[0].x - _vclip[1].x;
	y1 = _vclip[0].y - _vclip[1].y;
	x2 = _vclip[2].x - _vclip[1].x;
	y2 = _vclip[2].y - _vclip[1].y;

	*_clockwise = (x1*y2 - y1*x2) >= 0.0f;

	cullMode = (gSP.geometryMode & G_CULL_BOTH);

	if (cullMode == G_CULL_FRONT) {
		if (*_clockwise) /*clockwise, negative */
			return false;
	} else if (cullMode == G_CULL_BACK) {
		if (!*_clockwise) /*counter-clockwise, positive */
			return false;
	}

	return true;
}

static INLINE
int floatToFixed16(double _v)
{
	return (int)(_v * 65536.0);
}

static
int calcDzDx(vertexclip * _v)
{
	double X0 = _v[0].x;
	double Y0 = _v[0].y;
	double X1 = _v[1].x;
	double Y1 = _v[1].y;
	double X2 = _v[2].x;
	double Y2 = _v[2].y;
	double diffy_02 = Y0 - Y2;
	double diffy_12 = Y1 - Y2;
	double diffx_02 = X0 - X2;
	double diffx_12 = X1 - X2;

	double denom = (diffx_02 * diffy_12 - diffx_12 * diffy_02);
	if(denom*denom > 0.0) {
		double diffz_02 = _v[0].z - _v[2].z;
		double diffz_12 = _v[1].z - _v[2].z;
		double fdzdx = (diffz_02 * diffy_12 - diffz_12 * diffy_02) / denom;
		return floatToFixed16(fdzdx);
	}
	return 0;
}

static
int calcDzDx2(const SPVertex ** _vsrc)
{
	double X1;
	double Y1;
	double Z1;
	double X2;
	double Y2;
	double Z2;
	double diffy_02;
	double diffy_12;
	double diffx_02;
	double diffx_12;
	double denom;
	const SPVertex * v = _vsrc[0];
	double X0 = gSP.viewport.vtrans[0] + (v->x / v->w) * gSP.viewport.vscale[0];
	double Y0 = gSP.viewport.vtrans[1] + (v->y / v->w) * -gSP.viewport.vscale[1];
	double Z0 = (gSP.viewport.vtrans[2] + (v->z / v->w) * gSP.viewport.vscale[2]) * 32767.0f;
	v = _vsrc[1];
	X1 = gSP.viewport.vtrans[0] + (v->x / v->w) * gSP.viewport.vscale[0];
	Y1 = gSP.viewport.vtrans[1] + (v->y / v->w) * -gSP.viewport.vscale[1];
	Z1 = (gSP.viewport.vtrans[2] + (v->z / v->w) * gSP.viewport.vscale[2]) * 32767.0f;
	v = _vsrc[2];
	X2 = gSP.viewport.vtrans[0] + (v->x / v->w) * gSP.viewport.vscale[0];
	Y2 = gSP.viewport.vtrans[1] + (v->y / v->w) * -gSP.viewport.vscale[1];
	Z2 = (gSP.viewport.vtrans[2] + (v->z / v->w) * gSP.viewport.vscale[2]) * 32767.0f;
	diffy_02 = Y0 - Y2;
	diffy_12 = Y1 - Y2;
	diffx_02 = X0 - X2;
	diffx_12 = X1 - X2;

	denom = (diffx_02 * diffy_12 - diffx_12 * diffy_02);
	if (denom*denom > 0.0) {
		double diffz_02 = Z0 - Z2;
		double diffz_12 = Z1 - Z2;
		double fdzdx = (diffz_02 * diffy_12 - diffz_12 * diffy_02) / denom;
		return floatToFixed16(fdzdx);
	}
	return 0;
}

static INLINE
void copyVertex(SPVertex * _dst, const SPVertex * _src)
{
	_dst->x = _src->x;
	_dst->y = _src->y;
	_dst->z = _src->z;
	_dst->w = _src->w;
	_dst->modify = _src->modify;
}

/* A triangle wholly in front of the near plane is lent as it is; only one that
 * crosses it is copied, to make room for the new vertices. */
static
u32 clipW(const SPVertex ** _vsrc, SPVertex * _vdst, const SPVertex ** _vout)
{
	u32 dsti = 0;
	u32 i;
	int n;

	if (_vsrc[0]->w >= 0.01f && _vsrc[1]->w >= 0.01f && _vsrc[2]->w >= 0.01f) {
		_vout[0] = _vsrc[0];
		_vout[1] = _vsrc[1];
		_vout[2] = _vsrc[2];
		return 3;
	}

	for (n = 0; n < 3; ++n) {
		const SPVertex * src1 = _vsrc[n];               /* current vertex */
		const SPVertex * src2 = _vsrc[n + 1];           /* next vertex */
		f32 a;
		f32 ima;
		if (src1->w >= 0.01f) {
			copyVertex(&_vdst[dsti++], src1);          /* add visible vertex to list */
			if (src2->w >= 0.01f)
				continue;
		} else if (src2->w < 0.01f)
			continue;
		a = (-src1->w) / (src2->w - src1->w);
		ima = 1.0f - a;
		/* create new vertex */
		_vdst[dsti].x = src1->x*ima + src2->x*a;
		_vdst[dsti].y = src1->y*ima + src2->y*a;
		_vdst[dsti].z = src1->z*ima + src2->z*a;
		_vdst[dsti].w = 0.01f;
		_vdst[dsti].modify = 0;
		dsti++;
	}

	for (i = 0; i < dsti; ++i)
		_vout[i] = &_vdst[i];

	return dsti;
}

static INLINE
void setDrawVertex(vertexi * _dst, const vertexclip * _src)
{
	_dst->x = floatToFixed16(_src->x);
	_dst->y = floatToFixed16(_src->y);
	_dst->z = floatToFixed16(_src->z);
}

/* batch for the depth thread, if it can't be queued rasterize it here in the same order */

static pow2_tf_stueck tfs_st[POW2_TF_STAPEL_MAX];   /* only one thread at a time is in GLideN64 */
static void tfs_raus(int * ns, const u16 * zLUT, u32 depthWidth)
{
	int i;
	if (*ns <= 0) return;
	if (!pow2_tf_stapel(tfs_st, *ns, zLUT, depthWidth)) {
		extern unsigned long long pow2_tfa_anfang(void); extern void pow2_tfa_ende(unsigned long long);   
		unsigned long long tfa_t0 = pow2_tfa_anfang();
		for (i = 0; i < *ns; i++)
			gli_Rasterize(tfs_st[i].v, tfs_st[i].n, tfs_st[i].dzdx, zLUT, depthWidth);
		pow2_tfa_ende(tfa_t0);
	}
	*ns = 0;
}

/* Without the software rasterizer only the lowest Y counts, and only for gli_fb_set_changed: height = min(max(height, (u32)maxY), (u32)scissor.lry). Start at the height that is already there and stop at the scissor. A triangle without a lower vertex can't change anything. */
static f32 maxy_nur(const SPVertex * _pVertices, const u16 * _pElements, u32 _numElements)
{
	const u32 kante = (u32)gDP.scissor.lry;
	const f32 trans = gSP.viewport.vtrans[1];
	const f32 scale = gSP.viewport.vscale[1];
	f32 maxY = (f32)gDP.colorImage.height;
	u32 i;

	for (i = 0; i < _numElements; i += 3) {
		const SPVertex * vsrc[4];
		const SPVertex * vlent[6];
		SPVertex vdata[6];
		vertexclip vclip[16];
		bool clockwise = true;
		u32 orbits;
		u32 numVertex;
		u32 k;

		if ((u32)maxY >= kante)
			return maxY;
		if (_pElements != NULL) {
			vsrc[0] = &_pVertices[_pElements[i]];
			vsrc[1] = &_pVertices[_pElements[i + 1]];
			vsrc[2] = &_pVertices[_pElements[i + 2]];
		} else {
			vsrc[0] = &_pVertices[i];
			vsrc[1] = &_pVertices[i + 1];
			vsrc[2] = &_pVertices[i + 2];
		}
		vsrc[3] = vsrc[0];
		orbits = vsrc[0]->clip | vsrc[1]->clip | vsrc[2]->clip;

		if (((vsrc[0]->modify | vsrc[1]->modify | vsrc[2]->modify) & MODIFY_XY) == 0 &&
		    vsrc[0]->w >= 0.01f && vsrc[1]->w >= 0.01f && vsrc[2]->w >= 0.01f) {
			const f32 y0 = trans + (vsrc[0]->y / vsrc[0]->w) * -scale;
			const f32 y1 = trans + (vsrc[1]->y / vsrc[1]->w) * -scale;
			const f32 y2 = trans + (vsrc[2]->y / vsrc[2]->w) * -scale;
			/* (u32)maxY only changes at the next full line. Leave some room for rounding, half a line with clipping. */
			const f32 g = (f32)((u32)maxY + 1) - (orbits == 0 ? 0.01f : 0.5f);
			if (y0 < g && y1 < g && y2 < g && (orbits == 0 || (y0 > -1.0e5f && y1 > -1.0e5f && y2 > -1.0e5f)))
				continue;
		}

		numVertex = clipW(vsrc, vdata, vlent);
		if (!calcScreenCoordinates(vlent, vclip, numVertex, &clockwise))
			continue;
		if (orbits == 0 && numVertex == 3) {
			for (k = 0; k < 3; ++k)
				if (maxY < vclip[k].y)
					maxY = vclip[k].y;
		} else {
			vertexclip ** vtx;
			numVertex = gli_ClipPolygon(&vtx, vclip, numVertex);
			if (numVertex < 3)
				continue;
			for (k = 0; k < numVertex; ++k)
				if (maxY < vtx[k]->y)
					maxY = vtx[k]->y;
		}
	}
	return maxY;
}

f32 gli_renderTriangles(const SPVertex * _pVertices, const u16 * _pElements, u32 _numElements)
{
	f32 maxY;
	u32 i;
	vertexclip vclip[16];
	vertexi vdraw[12];
	const SPVertex * vsrc[4];
	const SPVertex * vlent[6];
	SPVertex vdata[6];
	const u16 * zLUT = NULL;
	u32 depthWidth = 0;
	/* neither can change while this draw runs: ask once, not per triangle */
	const bool rasterize = gDP.otherMode.depthUpdate != 0 &&
		gli_depthbuffer_software_target(&zLUT, &depthWidth);
	int tfs_n = 0;   
	vertexi * vd = vdraw;
	int tfs_ring;
	
	if (!rasterize)
		return maxy_nur(_pVertices, _pElements, _numElements);   
	tfs_ring = rasterize && pow2_tf_stapel_bereit();   /* only batch with the ring */
	maxY = 0.0f;

	for (i = 0; i < _numElements; i += 3) {
		u32 orbits = 0;
		u32 j;
		u32 numVertex;
		bool clockwise = true;
		int dzdx;

		if (_pElements != NULL) {
			for (j = 0; j < 3; ++j) {
				vsrc[j] = &_pVertices[_pElements[i + j]];
				orbits |= vsrc[j]->clip;
			}
		} else {
			for (j = 0; j < 3; ++j) {
				vsrc[j] = &_pVertices[i + j];
				orbits |= vsrc[j]->clip;
			}
		}
		vsrc[3] = vsrc[0];
		vd = tfs_ring ? tfs_st[tfs_n].v : vdraw;   /* directly into the slot of the batch */

		numVertex = clipW(vsrc, vdata, vlent);

		if (!calcScreenCoordinates(vlent, vclip, numVertex, &clockwise))
			continue;

		dzdx = ((orbits & CLIP_W) == 0) ? calcDzDx(vclip) : calcDzDx2(vsrc);

		/* A cleared clip flag can leave a near-plane split with no orbits. */
		if (orbits == 0 && numVertex == 3) {
			u32 k;
			for (k = 0; k < 3; ++k) {
				const u32 idx = clockwise ? k : 3 - k - 1;
				/* maxY first: a NaN must not replace it */
				if (maxY < vclip[idx].y)
					maxY = vclip[idx].y;
				if (rasterize)
					setDrawVertex(&vd[k], &vclip[idx]);
			}
		} else {
			vertexclip ** vtx;
			u32 k;
			numVertex = gli_ClipPolygon(&vtx, vclip, numVertex);
			if (numVertex < 3)
				continue;

			for (k = 0; k < numVertex; ++k) {
				const u32 idx = clockwise ? k : numVertex - k - 1;
				if (maxY < vtx[idx]->y)
					maxY = vtx[idx]->y;
				if (rasterize)
					setDrawVertex(&vd[k], vtx[idx]);
			}
		}

		if (tfs_ring && numVertex >= 3 && numVertex <= 12) {   /* only with the ring */
			tfs_st[tfs_n].n = (int)numVertex; tfs_st[tfs_n].dzdx = dzdx;
			if (++tfs_n == (int)POW2_TF_STAPEL_MAX)
				tfs_raus(&tfs_n, zLUT, depthWidth);
		} else if (rasterize) {
			tfs_raus(&tfs_n, zLUT, depthWidth);   /* send the collected ones first to keep the order */
			if (!pow2_tf_rasterize(vd, numVertex, dzdx, zLUT, depthWidth)) {   
					extern unsigned long long pow2_tfa_anfang(void); extern void pow2_tfa_ende(unsigned long long);   /* raster time in the GL thread */
					unsigned long long tfa_t0 = pow2_tfa_anfang();
					gli_Rasterize(vd, numVertex, dzdx, zLUT, depthWidth);
					pow2_tfa_ende(tfa_t0);
				}
		}
	}
	tfs_raus(&tfs_n, zLUT, depthWidth);   
	return maxY;
}
