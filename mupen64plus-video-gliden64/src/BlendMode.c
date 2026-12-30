#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "Types.h"
#include "GBI.h"
#include "RSP.h"
#include "gDP.h"
#include "gSP.h"
#include "Config.h"
#include "gli_blend.h"

/* Decide per draw between the legacy blending and the exact blender. 0 = off, 1 = exact only for draws with G_FOG that would look different, 2 = for all draws that would look different, 3 = never exact, but use the right fog formula in the legacy shader. */
int pow2_legacyauto;
static int la_angewandt;   /* used by the last gli_blend_mode: 0 = legacy table, 1 = exact */
static void exact_blend_mode(int _blastCorpsTexture, gli_blend_state *_o);

static void set(gli_blend_state *_o, u8 _src, u8 _dst)
{
	_o->enable = 1;
	_o->src = _src;
	_o->dst = _dst;
}

/* Without FORCE_BL the blender passes its first mux through */
static void first_mux(gli_blend_state *_o)
{
	int useMemColor = 0;
	if (gDP.otherMode.cycleType == G_CYC_1CYCLE)
		useMemColor = gDP.otherMode.c1_m1a == 1;
	else if (gDP.otherMode.cycleType == G_CYC_2CYCLE)
		useMemColor = gDP.otherMode.c2_m1a == 1;
	if (useMemColor)
		set(_o, GLI_BF_ZERO, GLI_BF_ONE);
}

static void legacy_blend_mode(int _blastCorpsTexture, gli_blend_state *_o)
{
	const u32 blendmode = gDP.otherMode.l >> 16;
	u8 sfactor, dfactor;
	/* 0x7000 = CVG_X_ALPHA|ALPHA_CVG_SEL|FORCE_BL */
	if (gDP.otherMode.alphaCvgSel != 0 && (gDP.otherMode.l & 0x7000) != 0x7000) {
		switch (blendmode) {
		case 0x4055: /* Mario Golf */
		case 0x5055: /* Paper Mario intro clr_mem * a_in + clr_mem * a_mem */
			set(_o, GLI_BF_ZERO, GLI_BF_ONE);
			break;
		}
		return;
	}

	if (gDP.otherMode.forceBlender != 0 && gDP.otherMode.cycleType < G_CYC_COPY) {
		switch (blendmode) {
		case 0x0382: /* Mace objects */
		case 0x0091: /* Mace special blend mode, see GLSLCombiner.cpp */
		case 0x0C08: /* 1080 Sky */
		case 0x0F0A: /* Used LOTS of places */
		case 0x0302: /* DK64 blue prints */
		case 0xA500: /* Bomberman 2 special blend mode, see GLSLCombiner.cpp */
		case 0xCB02: /* Sin and Punishment */
		case 0xC800: /* Battlezone: clr_in * a + clr_in * (1-a) */
		case 0x07C2: /* Conker BFD: clr_in * a_fog + clr_fog * (1-a), clr_in * 0 + clr_in * 1 */
		case 0x00C0:
		case 0xC302: /* ISS64 */
		case 0xC702: /* Donald Duck */
			sfactor = GLI_BF_ONE;
			dfactor = GLI_BF_ZERO;
			break;
		case 0x55f0: /* Bust-A-Move 3 DX: CLR_MEM * A_FOG + CLR_FOG * 1MA */
			sfactor = GLI_BF_ONE;
			dfactor = GLI_BF_SRC_ALPHA;
			break;
		case 0x0F1A:
			if (gDP.otherMode.cycleType == G_CYC_1CYCLE) {
				sfactor = GLI_BF_ONE;
				dfactor = GLI_BF_ZERO;
			} else {
				sfactor = GLI_BF_ZERO;
				dfactor = GLI_BF_ONE;
			}
			break;
		case 0x0448: /* Space Invaders: add */
		case 0x055A:
			sfactor = GLI_BF_ONE;
			dfactor = GLI_BF_ONE;
			break;
		case 0xc712: /* Pokemon Stadium? */
		case 0xAF50: /* LOT in Zelda: MM */
		case 0x0F5A: /* LOT in Zelda: MM */
		case 0x0FA5: /* Seems to be doing just blend color */
		case 0x5055: /* Paper Mario intro: clr_in * 0 + clr_mem * 1 */
			sfactor = GLI_BF_ZERO;
			dfactor = GLI_BF_ONE;
			break;
		case 0x5F50: /* clr_mem * 0 + clr_mem * (1-a) */
			sfactor = GLI_BF_ZERO;
			dfactor = GLI_BF_ONE_MINUS_SRC_ALPHA;
			break;
		case 0xF550: /* clr_fog * a_fog + clr_mem * (1-a) */
		case 0x0150: /* spiderman */
		case 0x0550: /* bomberman 64 */
		case 0x0D18: /* clr_in * a_fog + clr_mem * (1-a) */
			sfactor = GLI_BF_SRC_ALPHA;
			dfactor = GLI_BF_ONE_MINUS_SRC_ALPHA;
			break;
		case 0xC912: /* 40 winks, clr_in * a_fog + clr_mem * 1 */
			sfactor = GLI_BF_SRC_ALPHA;
			dfactor = GLI_BF_ONE;
			break;
		case 0x0040: /* Fzero */
		case 0xC810: /* Blends fog */
		case 0x0C18: /* Standard interpolated blend */
		case 0x0050:
		case 0x0051:
		case 0x0055: /* Used for antialiasing */
			sfactor = GLI_BF_SRC_ALPHA;
			dfactor = GLI_BF_ONE_MINUS_SRC_ALPHA;
			break;
		case 0x0C19: /* Used for antialiasing */
		case 0xC811: /* Blends fog */
			sfactor = GLI_BF_SRC_ALPHA;
			dfactor = GLI_BF_DST_ALPHA;
			break;
		case 0x5000: /* V8 explosions */
			sfactor = GLI_BF_ONE_MINUS_SRC_ALPHA;
			dfactor = GLI_BF_SRC_ALPHA;
			break;
		case 0xFA00: /* Bomberman second attack */
			sfactor = GLI_BF_ONE;
			dfactor = GLI_BF_ZERO;
			break;
		default:
			sfactor = GLI_BF_SRC_ALPHA;
			dfactor = GLI_BF_ONE_MINUS_SRC_ALPHA;
			break;
		}
		set(_o, sfactor, dfactor);
	} else if (gDP.otherMode.colorOnCvg != 0) {
		first_mux(_o);
	} else if (_blastCorpsTexture) {
		set(_o, GLI_BF_ZERO, GLI_BF_ONE);
	}
}

/* Modes the shader blender cannot emulate */
static int unsupported_blend_mode(gli_blend_state *_o)
{
	if (gDP.otherMode.cycleType != G_CYC_2CYCLE)
		return 0;
	switch (_SHIFTR(gDP.otherMode.l, 16, 16)) {
	case 0x0040: /* Mia Hamm Soccer */
	case 0x0050: /* A Bug's Life */
		set(_o, GLI_BF_SRC_ALPHA, GLI_BF_ONE_MINUS_SRC_ALPHA);
		return 1;
	case 0x0150: /* Tony Hawk */
		if ((config.generalEmulation.hacks & hack_TonyHawk) != 0) {
			set(_o, GLI_BF_SRC_ALPHA, GLI_BF_ONE_MINUS_SRC_ALPHA);
			return 1;
		}
		break;
	}
	return 0;
}

void gli_blend_mode(int _legacy, int _blastCorpsTexture, gli_blend_state *_o)
{
	_o->enable = 0;
	_o->src = GLI_BF_ONE;
	_o->dst = GLI_BF_ZERO;
	_o->fogColor = 0;

	/* same decision as the key bit in CombinerKey.c */
	if (_legacy || (config.generalEmulation.enableLegacyBlending != 0 && !gli_blend_auto_exact())) {
		la_angewandt = 0;
		legacy_blend_mode(_blastCorpsTexture, _o);
		return;
	}
	la_angewandt = 1;
	exact_blend_mode(_blastCorpsTexture, _o);
}

static void exact_blend_mode(int _blastCorpsTexture, gli_blend_state *_o)
{
	if (unsupported_blend_mode(_o))
		return;

	if (gDP.otherMode.forceBlender != 0 && gDP.otherMode.cycleType < G_CYC_COPY) {
		u8 srcFactor = GLI_BF_ONE;
		u8 dstFactor = GLI_BF_ZERO;
		u32 memFactorSource = 2, muxA, muxB;
		if (gDP.otherMode.cycleType == G_CYC_2CYCLE) {
			muxA = gDP.otherMode.c2_m1b;
			muxB = gDP.otherMode.c2_m2b;
			if (gDP.otherMode.c2_m1a == 1) {
				if (gDP.otherMode.c2_m2a == 1) {
					set(_o, GLI_BF_ZERO, GLI_BF_ONE);
					return;
				}
				memFactorSource = 0;
			} else if (gDP.otherMode.c2_m2a == 1) {
				memFactorSource = 1;
			}
			if (gDP.otherMode.c2_m2a == 0 && gDP.otherMode.c2_m2b == 1)
				srcFactor = GLI_BF_DST_ALPHA; /* c_in * a_mem */
		} else {
			muxA = gDP.otherMode.c1_m1b;
			muxB = gDP.otherMode.c1_m2b;
			if (gDP.otherMode.c1_m1a == 1) {
				if (gDP.otherMode.c1_m2a == 1) {
					set(_o, GLI_BF_ZERO, GLI_BF_ONE);
					return;
				}
				memFactorSource = 0;
			} else if (gDP.otherMode.c1_m2a == 1) {
				memFactorSource = 1;
			}
			if (gDP.otherMode.c1_m2a == 0 && gDP.otherMode.c1_m2b == 1)
				srcFactor = GLI_BF_DST_ALPHA; /* c_pixel * a_mem */
		}
		switch (memFactorSource) {
		case 0:
			switch (muxA) {
			case 0:
				dstFactor = GLI_BF_SRC_ALPHA;
				break;
			case 1:
				_o->fogColor = 1;
				dstFactor = GLI_BF_CONSTANT_ALPHA;
				break;
			case 2:
				assert(0); /* shade alpha */
				dstFactor = GLI_BF_SRC_ALPHA;
				break;
			case 3:
				dstFactor = GLI_BF_ZERO;
				break;
			}
			break;
		case 1:
			switch (muxB) {
			case 0: /* 1.0 - muxA */
				switch (muxA) {
				case 0:
					dstFactor = GLI_BF_ONE_MINUS_SRC_ALPHA;
					break;
				case 1:
					_o->fogColor = 1;
					dstFactor = GLI_BF_ONE_MINUS_CONSTANT_ALPHA;
					break;
				case 2:
					assert(0); /* shade alpha */
					dstFactor = GLI_BF_ONE_MINUS_SRC_ALPHA;
					break;
				case 3:
					dstFactor = GLI_BF_ONE;
					break;
				}
				break;
			case 1:
				dstFactor = GLI_BF_DST_ALPHA;
				break;
			case 2:
				dstFactor = GLI_BF_ONE;
				break;
			case 3:
				dstFactor = GLI_BF_ZERO;
				break;
			}
			break;
		default:
			dstFactor = GLI_BF_ZERO;
		}
		set(_o, srcFactor, dstFactor);
	} else if (_blastCorpsTexture) {
		set(_o, GLI_BF_ZERO, GLI_BF_ONE);
	} else if (gDP.otherMode.forceBlender == 0 && gDP.otherMode.cycleType < G_CYC_COPY) {
		first_mux(_o);
	}
}

/* Does the legacy path give the same final color as the exact one? Evaluate both at three test points (result = shader color * F(src) + memory color * F(dst)) and compare. Same: use legacy, it is faster. GT 64 for example has its fog the wrong way round in legacy mode. */

typedef struct la_probe { float in, fog, bl, mem, a_in, a_fog, a_sh, a_mem; } la_probe;

/* like updateFog in CombinerValues.c: the legacy shader adds fog if fogUsage == 1 */
static int la_fog1(void)
{
	int usage;
	if (RSP.LLE)
		return 0;
	usage = (gSP.geometryMode & G_FOG) != 0 ? 1 : 0;
	if (gli_GBI->type == F3DAM) {
		const s16 fogMode = (s16)(((gSP.geometryMode >> 13) & 9) + 0xFFF8);
		if (fogMode == 0)
			usage = 1;
		else if (fogMode > 0)
			usage = 2;
	}
	return usage == 1;
}

static float la_faktor(u8 _f, const la_probe *_p)
{
	switch (_f) {
	case GLI_BF_ONE: return 1.0f;
	case GLI_BF_SRC_ALPHA: return _p->a_in;
	case GLI_BF_ONE_MINUS_SRC_ALPHA: return 1.0f - _p->a_in;
	case GLI_BF_DST_ALPHA: return _p->a_mem;
	case GLI_BF_CONSTANT_ALPHA: return _p->a_fog;
	case GLI_BF_ONE_MINUS_CONSTANT_ALPHA: return 1.0f - _p->a_fog;
	}
	return 0.0f;
}

static float la_ende(const gli_blend_state *_b, float _shader, const la_probe *_p)
{
	if (!_b->enable)
		return _shader;
	return _shader * la_faktor(_b->src, _p) + _p->mem * la_faktor(_b->dst, _p);
}

/* blender() in vk_shaders.c: pm = { input, 0 (memory, done by the blend stage), BLEND, FOG } */
static float la_blender(u32 _m1a, u32 _m1b, u32 _m2a, u32 _m2b, int _force, float _c, const la_probe *_p)
{
	float pm[4], a[4], b[4], r;
	pm[0] = _c; pm[1] = 0.0f; pm[2] = _p->bl; pm[3] = _p->fog;
	if (!_force)
		return pm[_m1a];
	a[0] = _p->a_in; a[1] = _p->a_fog; a[2] = _p->a_sh; a[3] = 0.0f;
	b[0] = 1.0f - a[_m1b]; b[1] = 1.0f; b[2] = 1.0f; b[3] = 0.0f;
	r = pm[_m1a] * a[_m1b] + pm[_m2a] * b[_m2b];
	return r < 0.0f ? 0.0f : (r > 1.0f ? 1.0f : r);
}

/* exact_blend_mode would hit an assert (memory factor = shade alpha), keep these modes on the legacy path */
static int la_exact_unbekannt(void)
{
	u32 m1a, m1b, m2a, m2b;
	if (gDP.otherMode.forceBlender == 0)
		return 0;
	if (gDP.otherMode.cycleType == G_CYC_2CYCLE) {
		m1a = gDP.otherMode.c2_m1a; m1b = gDP.otherMode.c2_m1b; m2a = gDP.otherMode.c2_m2a; m2b = gDP.otherMode.c2_m2b;
	} else {
		m1a = gDP.otherMode.c1_m1a; m1b = gDP.otherMode.c1_m1b; m2a = gDP.otherMode.c1_m2a; m2b = gDP.otherMode.c1_m2b;
	}
	if (m1a == 1)
		return m2a != 1 && m1b == 2;
	if (m2a == 1)
		return m2b == 0 && m1b == 2;
	return 0;
}

/* 1 = the exact path gives a different color */
static int la_ungleich(int _fog1)
{
	static const la_probe probe[3] = {
		{ 0.31f, 0.67f, 0.13f, 0.47f, 0.59f, 0.23f, 0.71f, 0.83f },
		{ 0.72f, 0.19f, 0.41f, 0.11f, 0.27f, 0.61f, 0.37f, 0.53f },
		{ 0.17f, 0.43f, 0.79f, 0.29f, 0.89f, 0.07f, 0.14f, 0.34f }
	};
	const u32 cyc = gDP.otherMode.cycleType;
	const u32 bl = _SHIFTR(gDP.otherMode.l, 16, 16);
	gli_blend_state leg, gen;
	int force1, force2, i;

	memset(&leg, 0, sizeof(leg));
	memset(&gen, 0, sizeof(gen));
	leg.src = gen.src = GLI_BF_ONE;
	legacy_blend_mode(0, &leg);
	exact_blend_mode(0, &gen);

	/* like updateBlend1Cycle / updateBlend2Cycle in CombinerValues.c */
	if (cyc == G_CYC_2CYCLE) {
		force1 = 1;
		force2 = (int)gDP.otherMode.forceBlender;
		if (bl == 0x0040 || bl == 0x0050 || (bl == 0x0150 && (config.generalEmulation.hacks & hack_TonyHawk) != 0))
			force1 = force2 = 0;
	} else {
		force1 = (int)gDP.otherMode.forceBlender;
		force2 = 0;
	}

	for (i = 0; i < 3; ++i) {
		const la_probe *p = &probe[i];
		float sl, sg, d;
		sl = _fog1 ? p->in * (1.0f - p->a_sh) + p->fog * p->a_sh : p->in;
		sg = la_blender(gDP.otherMode.c1_m1a, gDP.otherMode.c1_m1b, gDP.otherMode.c1_m2a, gDP.otherMode.c1_m2b, force1, p->in, p);
		if (cyc == G_CYC_2CYCLE)
			sg = la_blender(gDP.otherMode.c2_m1a, gDP.otherMode.c2_m1b, gDP.otherMode.c2_m2a, gDP.otherMode.c2_m2b, force2, sg, p);
		d = la_ende(&leg, sl, p) - la_ende(&gen, sg, p);
		if (d > 0.002f || d < -0.002f)
			return 1;
	}
	return 0;
}

#define LA_CACHE 64
static struct { u32 l; u8 cyc, fog, gueltig, genau; } la_cache[LA_CACHE];


void gli_blend_auto_set(int _stufe)
{
	pow2_legacyauto = _stufe;
	la_angewandt = 0;
	
	memset(la_cache, 0, sizeof(la_cache));
}

int gli_blend_auto_exact(void)
{
	u32 l, cyc, at;
	int fog1, genau;

	if (pow2_legacyauto != 1 && pow2_legacyauto != 2)
		return 0;
	cyc = gDP.otherMode.cycleType;
	if (cyc >= G_CYC_COPY)
		return 0;
	fog1 = la_fog1();
	if (pow2_legacyauto == 1 && !fog1)
		return 0;

	l = gDP.otherMode.l;
	at = ((l >> 16) ^ (l >> 5) ^ (cyc << 3) ^ (u32)fog1) & (LA_CACHE - 1);
	if (la_cache[at].gueltig && la_cache[at].l == l && la_cache[at].cyc == cyc && la_cache[at].fog == fog1)
		return la_cache[at].genau;

	genau = la_exact_unbekannt() ? 0 : la_ungleich(fog1);
	la_cache[at].l = l;
	la_cache[at].cyc = (u8)cyc;
	la_cache[at].fog = (u8)fog1;
	la_cache[at].genau = (u8)genau;
	la_cache[at].gueltig = 1;
	
	return genau;
}

/* the blend state was set with the other decision (G_FOG has changed, the render mode hasn't) */
int gli_blend_auto_stale(void)
{
	return (pow2_legacyauto == 1 || pow2_legacyauto == 2) && config.generalEmulation.enableLegacyBlending != 0 &&
		la_angewandt != gli_blend_auto_exact();
}

/* Mode 3: value for fogUsage when G_FOG is set. 1 = mix(IN, FOG, A_SHADE), 3 = mix(FOG, IN, A_SHADE), 0 = the blender uses no fog. */
int gli_blend_auto_fogform(void)
{
	const u32 cyc = gDP.otherMode.cycleType;
	const u32 m1a = gDP.otherMode.c1_m1a, m1b = gDP.otherMode.c1_m1b, m2a = gDP.otherMode.c1_m2a, m2b = gDP.otherMode.c1_m2b;

	if (cyc == G_CYC_2CYCLE || (cyc == G_CYC_1CYCLE && gDP.otherMode.forceBlender != 0)) {
		if (m1a == 3 && m1b == 2 && m2a == 0 && m2b == 0)
			return 1;
		if (m1a == 0 && m1b == 2 && m2a == 3 && m2b == 0)
			return 3;
		if (m1a != 3 && m2a != 3 &&
			(cyc != G_CYC_2CYCLE || (gDP.otherMode.c2_m1a != 3 && gDP.otherMode.c2_m2a != 3)))
			return 0;
		return 1;
	}
	if (cyc == G_CYC_1CYCLE)
		return m1a == 3 ? 1 : 0;
	return 1;
}
