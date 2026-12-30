/***************************************************************** */
/* */
/* Software rendering to N64 depth buffer */
/* Created by Gonetz, Dec 2004 */
/* */
/***************************************************************** */

#ifndef DEPTH_BUFFER_RENDER_H
#define DEPTH_BUFFER_RENDER_H

#include "Types.h"

typedef struct vertexi
{
	int x, y;      /* Screen position in 16:16 bit fixed point */
	int z;         /* z value in 16:16 bit fixed point */
} vertexi;

#ifdef __cplusplus
extern "C" {
#endif


void gli_Rasterize(vertexi * vtx, int vertices, int dzdx, const u16 * zLUT, u32 depthBufferWidth);
void gli_Rasterize_in(vertexi * vtx, int vertices, int dzdx, const u16 * zLUT, u32 depthBufferWidth, u16 * destptr_in,
	f32 sc_ulx, f32 sc_uly, f32 sc_lrx, f32 sc_lry);   
int pow2_tf_rasterize(vertexi * vtx, int vertices, int dzdx, const u16 * zLUT, u32 depthBufferWidth);   /* 0 = off */
/* one triangle of a batch (n = 3..12) */
typedef struct { vertexi v[12]; int n, dzdx; } pow2_tf_stueck;
#define POW2_TF_STAPEL_MAX 64
int pow2_tf_stapel(const pow2_tf_stueck * s, int k, const u16 * zLUT, u32 depthBufferWidth);   /* 0 = rasterize now */
int pow2_tf_bedarf(u32 breite);   /* 1 = software depth is needed */
int pow2_tf_stapel_bereit(void);   /* 1 = the ring is in use, so batch the triangles */

#ifdef __cplusplus
}
#endif

#endif /*DEPTH_BUFFER_RENDER_H */
