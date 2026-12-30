#include <stdio.h>
#include <stdlib.h>   /* qsort */
#include <string.h>
#include "GLideN64.h"
#include "RSP.h"
#include "RDP.h"
#include "N64.h"
#include "uCodes/F3D.h"
#include "uCodes/Turbo3D.h"
#include "uCodes/T3DUX.h"
#include "VI.h"
#include "GBI.h"
#include "Config.h"
#include "TextureFilterHandler.h"
#include "StereoFrames.h"
#include "StereoJournal.h"
#include "gSP.h"
#include "gli_tri_clip.h"
#include "gDP.h"
#include "gli_framebuffer.h"

#define SP_STATUS_HALT 0x0001
#define SP_STATUS_BROKE 0x0002
#define SP_STATUS_TASKDONE 0x0200

RSPInfo		RSP;

/* Estimated cost per graphics task, tables from hle.c of armN64 (GPL-2+). CPU cycles at 93.75
 * MHz per vertex, triangle, submitted triangle, RDP command, matrix, other command. The core
 * (do_SP_Task in rsp_core.c) uses pow2_gl_fskosten() for the delay of the full sync, 0 =
 * unknown. */
unsigned pow2_fk_n[6];
static int pow2_fk_ungueltig;   /* the list was skipped, no cost */
static const unsigned short fk_c[4][6] = { {89, 240, 686, 110, 205, 197},  /* F3D */
                                           {63, 197, 621, 181, 394, 189},  /* F3DEX */
                                           {118, 155, 159, 58, 528, 77},   /* F3DEX2 */
                                           {196, 0, 1220, 207, 0, 0} };    /* F3DPD */
static int fk_fam(void)
{
	if (gli_GBI == NULL) return -1;
	switch (gli_GBI->type) {
	case F3D: case F3DGOLDEN: case F3DBETA: return 0;
	case F3DEX: case F3DEX095: return 1;
	case F3DEX2: case F3DZEX2OOT: case F3DZEX2MM: case F3DEX2CBFD: case F3DEX2ACCLAIM: return 2;
	case F3DPD: return 3;
	default: return -1;   /* ZSortBOSS, S2DEX, F5, Turbo3D: use the default */
	}
}
/* type of each command per microcode, 6 = don't count. Rebuilt if the microcode changes. */
static u8 fk_fach[256];
static const void *fk_gbi = (const void *)1;
static int fk_typ = -1;
static void fk_bau(void)
{
	const int f = fk_fam(), zwei = (f == 2); u32 op;
	for (op = 0; op < 256; op++)
		/* like armN64 hle.c */
		fk_fach[op] = (u8)(f < 0 || (zwei ? (op >= 5 && op <= 7)
		                                  : (op == 0xBF || (f == 1 && (op == 0xB1 || op == 0xB5))))
		                       ? 6
		                   : op >= 0xE4                   ? 3
		                   : op == (zwei ? 0xDAu : 0x01u) ? 4
		                                                  : 5);
	fk_gbi = gli_GBI; fk_typ = gli_GBI != NULL ? (int)gli_GBI->type : -1;
}
static inline void fk_cmd(u32 op)
{
	u32 k;
	if (gli_GBI != fk_gbi || (gli_GBI != NULL && (int)gli_GBI->type != fk_typ)) fk_bau();
	k = fk_fach[op & 255];
	if (k < 6) pow2_fk_n[k]++;
}
unsigned pow2_gl_fskosten(void)
{
	unsigned long long s = 4096; int f = fk_fam(), i;
	if (f < 0 || pow2_fk_ungueltig) {
		memset(pow2_fk_n, 0, sizeof pow2_fk_n);
		pow2_fk_ungueltig = 0;
		return 0;
	}
	for (i = 0; i < 6; i++) s += (unsigned long long)pow2_fk_n[i] * fk_c[f][i];
	memset(pow2_fk_n, 0, sizeof pow2_fk_n);
	return (unsigned)((s * 133) >> 8);   /* CPU cycles (93.75 MHz) to Count (48.68 MHz) */
}

/* called for every command, so it is inlined in both loops. RDP.c uses gli_RSP_CheckDLCounter. */
extern unsigned pow2_glf_wz, pow2_glf_wz_grenze; extern void pow2_glf_waechter_griff(void);
static inline void dl_zaehler(void)
{
	/* endless list in the GL thread, stop it */
	if (pow2_glf_wz_grenze && ++pow2_glf_wz > pow2_glf_wz_grenze) {
		RSP.halt = true;
		pow2_glf_wz_grenze = 0;
		pow2_glf_waechter_griff();
	}
	if (RSP.count != -1) {
		--RSP.count;
		if (RSP.count == 0) {
			RSP.count = -1;
			if (RSP.PCi != 0)
				--RSP.PCi;
			else
				RSP.halt = true;
		}
	}
}

static
void _ProcessDList(void)
{
	while (!RSP.halt) {
		u32 pci;
		if (RSP.PC[RSP.PCi] > RDRAMSize - 8) {
			break;
		}

		RSP.w0 = *(u32*)&gli_ein[RSP.PC[RSP.PCi]];
		RSP.w1 = *(u32*)&gli_ein[RSP.PC[RSP.PCi] + 4];
		RSP.cmd = _SHIFTR(RSP.w0, 24, 8);


		RSP.PC[RSP.PCi] += 8;
		pci = RSP.PCi;
		if (RSP.count == 1 && pci != 0)
			--pci;
		/* The loop guard above only validated the current command at the
		 * pre-increment PC; this prefetch reads a word at the advanced PC
		 * (or, when count==1, a shallower stack level), which can sit one
		 * word past RDRAM at the buffer boundary. Bound it the same way. */
		if (RSP.PC[pci] <= RDRAMSize - 4)
			RSP.nextCmd = _SHIFTR(*(u32*)&gli_ein[RSP.PC[pci]], 24, 8);
		else
			RSP.nextCmd = 0;

		fk_cmd(RSP.cmd);
		gli_GBIcmd[RSP.cmd](RSP.w0, RSP.w1);
		dl_zaehler();
	}
}

unsigned int pow2_f5_dl;   /* finished F5 display lists (graphics thread) */
static
void _ProcessDListFactor5(void)
{
	pow2_f5_dl++;
	static u32 vAddrToClear[7] = { 0x11C >> 2, 0x120 >> 2, 0x124 >> 2, 0x37C >> 2,
		0x58C >> 2, 0x5B0 >> 2, 0x5B4 >> 2};
	u32 * pDmem32 = (u32*)DMEM;
	u32 i;

	/* Lemmy's note: read first 64 bits of this dlist */
	if (RSP.PC[0] <= RDRAMSize - 4)
		RSP.F5DL[0] = _SHIFTR(*(u32*)&RDRAM[RSP.PC[0]], 0, 24);
	RSP.PC[0] += 8;

	for (i = 0; i < 7; ++i)
		pDmem32[vAddrToClear[i]] = 0U;

	while (!RSP.halt) {
		if (RSP.PC[RSP.PCi] > RDRAMSize - 8) {
			break;
		}

		RSP.w0 = *(u32*)&RDRAM[RSP.PC[RSP.PCi]];
		RSP.w1 = *(u32*)&RDRAM[RSP.PC[RSP.PCi] + 4];
		RSP.cmd = _SHIFTR(RSP.w0, 24, 8);


		/* Same boundary case as _ProcessDList: the guard validated the
		 * current command, but this prefetch reads a word at PC + 8. */
		if (RSP.PC[RSP.PCi] <= RDRAMSize - 12)
			RSP.nextCmd = _SHIFTR(*(u32*)&RDRAM[RSP.PC[RSP.PCi] + 8], 24, 8);
		else
			RSP.nextCmd = 0;

		gli_GBIcmd[RSP.cmd](RSP.w0, RSP.w1);
		RSP.PC[RSP.PCi] += 8;
		dl_zaehler();
	}
}

void gli_RSP_CheckDLCounter(void)
{
	dl_zaehler();
}

/* Stereoscopic 3D: the task's DMEM, RSP and RDP state, and the RDRAM the left
 * pass changed in place, for the right pass to start from */
static u8 l_stereoDmem[0x1000];
static gSPInfo l_stereoGSP;
static gDPInfo l_stereoGDP;
static stereo_journal_t l_stereoJournal;

void gli_RSP_StereoJournal(u32 _address, u32 _size)
{
	stereo_journal_record(&l_stereoJournal, RDRAM, RDRAMSize, _address, _size);
}

void gli_RSP_StereoDestroy(void)
{
	stereo_journal_free(&l_stereoJournal);
	RSP.stereoPass = RSP_STEREO_MONO;
}

static
void _runDisplayList(void)
{
	if (RSP.infloop) {
		RSP.infloop = false;
		RSP.halt = false;
	} else {
		u32 uc_start;
		u32 uc_dstart;
		u32 uc_dsize;
		if (*REG.VI_ORIGIN != VI.lastOrigin) {
			gli_VI_UpdateSize();
			gli_window_update_scale();
		}

		RSP.PC[0] = *(u32*)&DMEM[0x0FF0];
		RSP.PCi = 0;
		RSP.count = -1;

		RSP.halt = false;
		RSP.busy = true;

		gSP.matrix.stackSize = (*(u32*)&DMEM[0x0FE4] >> 6) < 32U ? (*(u32*)&DMEM[0x0FE4] >> 6) : 32U;
		if (gSP.matrix.stackSize == 0)
			gSP.matrix.stackSize = 32;
		gSP.matrix.modelViewi = 0;
		gSP.status[0] = gSP.status[1] = gSP.status[2] = gSP.status[3] = 0;
		gSP.geometryMode = 0U;
		gSP.changed |= CHANGED_MATRIX | CHANGED_LIGHT | CHANGED_LOOKAT | CHANGED_GEOMETRYMODE;
		gSP.tri_num = 0;
		gSP.cbfd.advancedLighting = false;
		gDP.changed &= ~CHANGED_CPU_FB_WRITE;
		gli_gDPSetTexturePersp(G_TP_PERSP);

		uc_start = *(u32*)&DMEM[0x0FD0];
		uc_dstart = *(u32*)&DMEM[0x0FD8];
		uc_dsize = *(u32*)&DMEM[0x0FDC];

		if ((uc_start != RSP.uc_start) || (uc_dstart != RSP.uc_dstart))
			gli_gSPLoadUcodeEx(uc_start, uc_dstart, uc_dsize);
		/* the microcode's data segment, the clip ratio in it, comes with every task */
		gSP.clipRatio = gli_tri_clip_default_ratio(gli_GBI->type);

		gli_depth_set_cleared(false);
		{ extern unsigned pow2_dl_nr; pow2_dl_nr++; }   /* number of the display list */

		if (gli_GBI->type == ZSortBOSS) {
			RSP.PC[1] = *(u32*)&DMEM[0xff8];
			*REG.SP_STATUS &= ~0x300;  /* clear sig1 | sig2 */
			*REG.SP_STATUS |= 0x800;   /* set sig4 */
		}
	}

	switch (gli_GBI->type) {
	case Turbo3D:
		gli_RunTurbo3D();
		break;
	case T3DUX:
		gli_RunT3DUX();
		break;
	case F5Rogue:
	case F5Indi_Naboo:
		_ProcessDListFactor5();
		break;
	default:
		_ProcessDList();
		break;
	}
}

/* decided in gli_VI_UpdateScreen (VI.c) */
int pow2_gl_fskip_jetzt, pow2_gl_fskip_getan,
    pow2_gl_fskip_opt; /* pow2_gl_fskip_opt: core option foir-frameskip (0..3, 4 = auto), set in libretro.c */
/* Counts the display lists of the game and the time between them. Counting changes of the VI origin
 * doesn't work for interlaced games. */
#include <time.h>
#include <stdlib.h>
#include <stdio.h>
static int pow2_v8hack_an(void)   /* hack for Vigilante 8, also for the second game */
{
	return 1;
}
unsigned long long pow2_dlz_ges;   /* display lists since the start, never reset */
static unsigned dl_abst[1024], dl_n; static long long dl_letzt;
static void dlz_merke(int gezeichnet)
{
	struct timespec ts; long long jetzt;
	clock_gettime(CLOCK_MONOTONIC, &ts); jetzt = (long long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
	pow2_dlz_ges++;
	if (dl_letzt && dl_n < 1024) dl_abst[dl_n++] = (unsigned)(jetzt - dl_letzt);
	dl_letzt = jetzt;
}
/* Is the HLE waiting for the CPU? modus 1 = only ZSortBOSS (WDC), 2 = every infloop */
/* the thread is running, don't read its state */
int pow2_gl_hle_wartet(int modus) { extern int pow2_glf_unterwegs(void); if (pow2_glf_unterwegs()) return 0;
	return RSP.infloop && (modus >= 2 || (gli_GBI != NULL && gli_GBI->type == ZSortBOSS)); }
int gli_RSP_ProcessDList_vorlauf(void)   /* always in the main thread */
{
	dlz_merke(!pow2_gl_fskip_jetzt);
	if (pow2_gl_fskip_jetzt) {   /* don't draw this list, only tell the game that it is done */
		pow2_gl_fskip_getan = 1; pow2_fk_ungueltig = 1;   /* skipped, no cost */
		*REG.MI_INTR |= MI_INTR_DP;
		CheckInterrupts();
		return 0;
	}
	if (ConfigOpen) {
		pow2_fk_ungueltig = 1;
		*REG.MI_INTR |= MI_INTR_DP;
		CheckInterrupts();
		return 0;
	}
	return 1;
}

/* 0 = RDRAM, 1 = the RDP view (same memory, mapped twice) */
static void gli_ein_setzen(void)
{
	extern u8 *pow2_rdram_rdp __attribute__((weak));
	static int an = -1;
	if (an < 0) {
		an = &pow2_rdram_rdp && pow2_rdram_rdp;   /* on by default */
	}
	gli_ein = (an && pow2_rdram_rdp) ? pow2_rdram_rdp : RDRAM;
	/* only in the thread, otherwise NULL */
	{
		extern u8 *pow2_ew_sicht(int typ);
		u8 *e = pow2_ew_sicht(gli_GBI ? (int)gli_GBI->type : -1);
		if (e)
			gli_ein = e;
	}
}
void gli_RSP_ProcessDList_rumpf(void)   /* runs directly or in the GLideN64 thread */
{
	gli_ein_setzen();
	if (config.stereo.mode == stereoOff) {
		_runDisplayList();
	} else {
		struct FrameBuffer * pCurrent;
		gli_gSPStereoBeginTask();
		if (config.stereo.mode != stereoBothEyes || RSP.infloop) {
			/* One eye; or a task going on after waiting on the CPU, which goes on
			 * with the eye it was started with and is shown flat */
			gli_gSPSetStereoEye(config.stereo.mode == stereoBothEyes
				? stereoLeftEye : config.stereo.mode);
			_runDisplayList();
			if (config.stereo.mode == stereoBothEyes)
				gli_StereoFrames_forget(gli_fb_current());
		} else {
			const struct FrameBuffer * pStart = gli_fb_current();
			const u32 startAddress = pStart != NULL ? gli_fb_start_address(pStart) : 0U;
			memcpy(l_stereoDmem, DMEM, sizeof(l_stereoDmem));
			l_stereoGSP = gSP;
			l_stereoGDP = gDP;
			stereo_journal_clear(&l_stereoJournal);
			gli_StereoFrames_beginTask();
			RSP.stereoPass = RSP_STEREO_LEFT;
			gli_gSPSetStereoEye(stereoLeftEye);
			gli_StereoFrames_setCapturing(true);
			_runDisplayList();
			gli_StereoFrames_setCapturing(false);
			RSP.stereoPass = RSP_STEREO_MONO;
			if (RSP.infloop && REG.SP_STATUS != NULL) {
				/* Waits on the CPU: what is left of the task is drawn once */
				gli_StereoFrames_forget(gli_fb_current());
			} else {
				/* The right eye draws into the same buffer, so put the left one aside first */
				gli_StereoFrames_captureLeftEye(gli_fb_current());
				stereo_journal_restore(&l_stereoJournal, RDRAM);
				memcpy(DMEM, l_stereoDmem, sizeof(l_stereoDmem));
				gSP = l_stereoGSP;
				gDP = l_stereoGDP;
				gSP.changed |= CHANGED_VIEWPORT | CHANGED_MATRIX | CHANGED_TEXTURE | CHANGED_GEOMETRYMODE |
					CHANGED_FOGPOSITION | CHANGED_LIGHT | CHANGED_LOOKAT | CHANGED_TEXTURESCALE | CHANGED_HW_LIGHT;
				gDP.changed |= CHANGED_RENDERMODE | CHANGED_CYCLETYPE | CHANGED_SCISSOR | CHANGED_TMEM |
					CHANGED_TILE | CHANGED_REJECT_BOX | CHANGED_COMBINE | CHANGED_ALPHACOMPARE |
					CHANGED_FOGCOLOR | CHANGED_BLENDCOLOR | CHANGED_FB_TEXTURE;
				if (pStart != NULL)
					gli_fb_make_current(startAddress);
				RSP.stereoPass = RSP_STEREO_RIGHT;
				gli_gSPSetStereoEye(stereoRightEye);
				_runDisplayList();
				RSP.stereoPass = RSP_STEREO_MONO;
			}
		}
		pCurrent = gli_fb_current();
		if (pCurrent != NULL)
			gli_gSPImmersiveFrameDrawn(gli_fb_start_address(pCurrent));
		gli_gSPSetStereoEye(config.stereo.mode);
	}

	if (RSP.infloop && REG.SP_STATUS) {
		{ extern void pow2_glf_infloop(void); pow2_glf_infloop(); }
		*REG.SP_STATUS &= ~(SP_STATUS_TASKDONE | SP_STATUS_HALT | SP_STATUS_BROKE);
		return;
	}

	if (config.frameBufferEmulation.copyDepthToRDRAM != cdDisable) {
		if (!((config.generalEmulation.hacks & hack_rectDepthBufferCopyCBFD) != 0))
			if ((config.generalEmulation.hacks & hack_rectDepthBufferCopyPD) != 0) {
				if (rectDepthBufferCopyFrame == gli_window_swap_count())
					gli_fb_copy_depth(gDP.colorImage.address);
			} else if (!gli_FBInfo_supported()) {
				gli_fb_copy_depth(gDP.colorImage.address);
			}
	}

	RSP.busy = false;
	gDP.changed |= CHANGED_COLORBUFFER;
}

void gli_RSP_ProcessDList(void)
{
	if (gli_RSP_ProcessDList_vorlauf())
		gli_RSP_ProcessDList_rumpf();
}

/* reasons why a task can't run in the thread, 0 = it can */
int gli_glf_grund(void)
{
	if (config.stereo.mode != stereoOff) return 1;
	if (RSP.infloop) return 2;
	if (REG.DPC_STATUS && (*REG.DPC_STATUS & 0x2)) return 5;   /* DPC_STATUS_FREEZE */
	/* with software depth the copy is empty and the thread is fine */
	if (config.frameBufferEmulation.copyDepthToRDRAM == cdCopyFromVRam &&
	    (config.generalEmulation.hacks & hack_rectDepthBufferCopyPD) != 0)
		return 6;
	if (gli_FBInfo_supported()) return 7;
	return 0;
}
int gli_glf_typ(void) { return gli_GBI != NULL ? (int)gli_GBI->type : -1; }
int gli_glf_uc_passt(u32 uc, u32 ud) { return gli_GBI != NULL && RSP.uc_start == uc && RSP.uc_dstart == ud; }
/* Is there definitely a full sync in the main list of the next task? Reads m, which is what the
 * thread will see. Sub lists that return are skipped. Anything unclear gives 0, then DP is handled
 * at the end of the task. */
extern int gli_rdp_ist_fullsync(u32 c);   /* RDP_FullSync is static in RDP.c */
extern int gli_GBI_typ_bekannt(u32, u32, u32);
int gli_glf_scan_fs(const u8 *m, int typ_auftrag)   /* typ_auftrag = learned type of the microcode, -1 = unknown */
{
	u32 pc, n, halb = 0; int halb_da = 0;
	u32 cDL, cEND, cCULL, cBRZ, cBRW, cLU, cH1, uc, ud;   /* commands of the current microcode */
	int t, gewechselt = 0;
	if (m == NULL || gli_GBI == NULL || RSP.infloop) { return 0; }
	/* the thread only loads the microcode in _runDisplayList */
	if (!gli_glf_uc_passt(*(u32*)&DMEM[0x0FD0], *(u32*)&DMEM[0x0FD8])) {
		if (typ_auftrag < 0 || typ_auftrag != (int)gli_GBI->type) { return 0; }
	}   /* the task loads another microcode, commands unknown */
	t = (int)gli_GBI->type;
	if (!(t == F3D || t == F3DEX || t == F3DEX2 || t == L3D || t == L3DEX || t == L3DEX2 || t == F3DPD ||
	      t == F3DGOLDEN || t == F3DBETA || t == F3DSETA || t == F3DZEX2OOT || t == F3DZEX2MM ||
	      t == F3DTEXA || t == F3DEX2ACCLAIM || t == F3DAM || t == F3DEX3 || t == F3DEX095)) {
		return 0;
	}
	if (!gli_rdp_ist_fullsync(G_RDPFULLSYNC) || gli_GBIcmd[G_DL] != gli_F3D_DList) { return 0; }
	pc = *(u32*)&DMEM[0x0FF0];
	cDL = G_DL; cEND = G_ENDDL; cCULL = G_CULLDL; cBRZ = G_BRANCH_Z; cBRW = G_BRANCH_W;
	cLU = G_LOAD_UCODE; cH1 = G_RDPHALF_1;
	uc = RSP.uc_start; ud = RSP.uc_dstart;
	for (n = 0; n < 4096; n++, pc += 8) {
		u32 w0, c;
		if (pc > RDRAMSize - 8) { return 0; }
		w0 = *(const u32*)&m[pc];
		c = _SHIFTR(w0, 24, 8);
		if (c == G_RDPFULLSYNC) return 1;
		if (c == cEND || c == cCULL || c == cBRZ || c == cBRW) { return 0; }
		if (c == cH1) { halb = *(const u32*)&m[pc + 4]; halb_da = 1; }
		if (c == cLU) {
			u32 w1 = *(const u32*)&m[pc + 4];
			if (!halb_da) { return 0; }
			if (w1 != uc || halb != ud) {   /* another microcode, go on if its commands are known */
				int z = gli_GBI_typ_bekannt(w1, halb, _SHIFTR(w0, 0, 16) + 1);
				if (z == F3DEX2 || z == L3DEX2 || z == S2DEX2) {
					cDL = 0xDE; cEND = 0xDF; cCULL = 0x03; cBRZ = cBRW = 0x04; cLU = 0xDD; cH1 = 0xE1;
				} else if (z == F3DEX || z == L3DEX) {
					cDL = 0x06; cEND = 0xB8; cCULL = 0xBE; cBRZ = cBRW = 0xB0; cLU = 0xAF; cH1 = 0xB4;
				} else
					return 0;
				uc = w1; ud = halb; gewechselt = 1;
			}
			continue;
		}
		if (c == cDL && _SHIFTR(w0, 16, 8) != G_DL_PUSH) {   /* jump without return: follow it if it uses segment 0 */
			u32 w1 = *(const u32*)&m[pc + 4], z = w1 & 0x00ffffffu;
			if ((w1 & 0x0f000000u) != 0) { return 0; }
			if ((z & 7u) != 0 || z > RDRAMSize - 8) { return 0; }
			pc = z - 8u; continue;   /* the loop adds 8 */
		}
		if (!gewechselt && gli_GBIcmd[c] == gli_F3D_DList && c != cDL) { return 0; }
	}
	return 0;
}
/* microcode at the start of the list and changes within it */
int gli_glf_typ_synchron(int t);
/* 1 = the header was right at the start and only microcodes that may run in the thread were loaded,
 * so the first type can be learned */
int gli_glf_infloop_verwerfen(void)
{
	if (!RSP.infloop)
		return 0;
	RSP.infloop = false;
	RSP.halt = false;
	RSP.busy = false;
	return 1;
}
unsigned pow2_glf_f5naboo(void)   /* 0 = off, otherwise the SP delay in Count */
{
	return 500000;
}
int gli_glf_ist_f5(void) { return gli_GBI != NULL && gli_GBI->type == F5Indi_Naboo; }
int gli_glf_typ_synchron(
    int t) /* these write to RDRAM or SP_STATUS within the list, or need something special (GBI.h) */
{
	if (t == F5Indi_Naboo) return pow2_glf_f5naboo() == 0;
	switch (t) { case Turbo3D: case ZSortp: case T3DUX: case ZSortBOSS: case F5Rogue: case NONE: return 1; }
	return t < 0;
}

static
void RSP_SetDefaultState(void)
{
	int i;
	int j;
	memset(&gSP, 0, sizeof(gSPInfo));

	gli_gSPTexture(1.0f, 1.0f, 0, 0, TRUE);
	gDP.loadTile = &gDP.tiles[7];
	gSP.textureTile[0] = &gDP.tiles[0];
	gSP.textureTile[1] = &gDP.tiles[1];
	gSP.lookat.xyz[0][Y] = gSP.lookat.xyz[1][X] = 1.0f;
	gSP.lookatEnable = true;

	gSP.objRendermode = 0;

	for (i = 0; i < 4; i++)
	for (j = 0; j < 4; j++)
		gSP.matrix.modelView[0][i][j] = 0.0f;

	gSP.matrix.modelView[0][0][0] = 1.0f;
	gSP.matrix.modelView[0][1][1] = 1.0f;
	gSP.matrix.modelView[0][2][2] = 1.0f;
	gSP.matrix.modelView[0][3][3] = 1.0f;

	gSP.clipRatio = 2U;

	gDP.otherMode._u64 = 0U;
	gDP.otherMode.bi_lerp0 = gDP.otherMode.bi_lerp1 = 1;
}

u32 DepthClearColor = 0xfffcfffc;

static
void setDepthClearColor(void)
{
	if (strstr(RSP.romname, (const char *)"Elmo's") != NULL)
		DepthClearColor = 0xFFFFFFFF;
	else if (strstr(RSP.romname, (const char *)"Taz Express") != NULL)
		DepthClearColor = 0xFFBCFFBC;
	else if (strstr(RSP.romname, (const char *)"NFL QBC 2000") != NULL ||
	         strstr(RSP.romname, (const char *)"NFL Quarterback Club") != NULL ||
	         strstr(RSP.romname, (const char *)"Jeremy McGrath Super") != NULL)
		DepthClearColor = 0xFFFDFFFC;
	else
		DepthClearColor = 0xFFFCFFFC;
}

void gli_RSP_Init(void)
{
	if (RDRAMSize == 0) {
#ifdef OS_WINDOWS
		/* RDRAM, like HEADER, is only populated once the core has called
		 * initiateGFX. On the early-RomOpen path it is still NULL: leave
		 * RDRAMSize at 0 so the real RomOpen sets it. */
		if (RDRAM != NULL)
			RDRAMSize = 0x7FFFFF;
#else
		RDRAMSize = 1024 * 1024 * 8 - 1;
#endif
	}

	RSP.uc_start = RSP.uc_dstart = 0;
	RSP.LLE = false;
	RSP.infloop = false;
	RSP.stereoPass = RSP_STEREO_MONO;
	gli_gSPStereoReset();

	/* HEADER points at the ROM header and is only populated once the core has
	 * called initiateGFX (CommonAPIImpl::_initiateGFX: HEADER = _gfxInfo.HEADER).
	 * On some front-end paths (e.g. the libretro core on macOS arm64) a GL context
	 * reset drives RomOpen -> gli_RSP_Init before initiateGFX has run, so HEADER is
	 * still NULL; reading HEADER[(32+i)^3] then dereferences a near-NULL address
	 * and crashes. Only derive the ROM name (and its per-game hacks) when HEADER
	 * is valid -- gli_RSP_Init runs again from the real RomOpen once it is set. The
	 * tail (setDepthClearColor / FindPluginPath / RSP_SetDefaultState) must still
	 * run on every call, so it stays outside this guard. */
	if (HEADER != NULL)
	{
		int i;
		/* get the name of the ROM */
		char romname[21];
		size_t len;
		for (i = 0; i < 20; ++i)
			/* This core has the header in normal byte order. With the ^3 from mupen64plus the name
			 * was garbled and the game list never matched. */
			romname[i] = HEADER[32 + i];
		romname[20] = 0;

		/* remove all trailing spaces */
		for (len = strlen(romname); len > 0 && romname[len - 1] == ' '; --len)
			romname[len - 1] = 0;

		if (strcmp(RSP.romname, romname) != 0)
			gli_TFH_shutdown();

		strncpy(RSP.romname, romname, 21);
	}
	setDepthClearColor();
	config.generalEmulation.hacks = 0;
	if (strstr(RSP.romname, (const char *)"OgreBattle64") != NULL)
		config.generalEmulation.hacks |= hack_Ogre64;
	else if (strstr(RSP.romname, (const char *)"F1 POLE POSITION 64") != NULL)
		config.generalEmulation.hacks |= hack_noDepthFrameBuffers;
	else if (strstr(RSP.romname, (const char *)"ROADSTERS TROPHY") != NULL)
		config.generalEmulation.hacks |= hack_noDepthFrameBuffers;
	else if (strstr(RSP.romname, (const char *)"VIGILANTE 8") != NULL
	         /* the internal name of 2nd Offense is "V8: SECOND OFFENSE" */
	         || (strstr(RSP.romname, (const char *)"V8: SECOND OFFENSE") != NULL && pow2_v8hack_an()))
		config.generalEmulation.hacks |= hack_noDepthFrameBuffers;
	else if (strstr(RSP.romname, (const char *)"CONKER BFD") != NULL)
		config.generalEmulation.hacks |= hack_blurPauseScreen | hack_rectDepthBufferCopyCBFD;
	else if (strstr(RSP.romname, (const char *)"MICKEY USA") != NULL)
		config.generalEmulation.hacks |= hack_blurPauseScreen;
	else if (strstr(RSP.romname, (const char *)"GOLDENEYE") != NULL)
		config.generalEmulation.hacks |= hack_clearAloneDepthBuffer;
	else if (strstr(RSP.romname, (const char *)"STARCRAFT 64") != NULL)
		config.generalEmulation.hacks |= hack_StarCraftBackgrounds;
	else if (strstr(RSP.romname, (const char *)"POKEMON STADIUM 2") != NULL ||
			 strstr(RSP.romname, (const char *)"Bottom of the 9th") != NULL)
		config.generalEmulation.hacks |= hack_texrect_shade_alpha;
	else if (strstr(RSP.romname, (const char *)"THE LEGEND OF ZELDA") != NULL ||
			 strstr(RSP.romname, (const char *)"ZELDA MASTER QUEST") != NULL)
		config.generalEmulation.hacks |= hack_subscreen | hack_ZeldaMonochrome;
	else if (strstr(RSP.romname, (const char *)"DOUBUTSUNOMORI") != NULL ||
			 strstr(RSP.romname, (const char *)"ANIMAL FOREST") != NULL)
		config.generalEmulation.hacks |= hack_subscreen;
	else if (strstr(RSP.romname, (const char *)"Lode Runner 3D") != NULL)
		config.generalEmulation.hacks |= hack_LodeRunner;
	else if (strstr(RSP.romname, (const char *)"Blast") != NULL)
		config.generalEmulation.hacks |= hack_blastCorps;
	else if (strstr(RSP.romname, (const char *)"MASK") != NULL) /* Zelda MM */
		config.generalEmulation.hacks |= hack_ZeldaMonochrome | hack_ZeldaMM;
	else if (strstr(RSP.romname, (const char *)"Perfect Dark") != NULL ||
			 strstr(RSP.romname, (const char *)"PERFECT DARK") != NULL)
		config.generalEmulation.hacks |= hack_rectDepthBufferCopyPD | hack_clearAloneDepthBuffer;
	else if (strstr(RSP.romname, (const char *)"Jeremy McGrath Super") != NULL)
		config.generalEmulation.hacks |= hack_ModifyVertexXyInShader;
	else if (strstr(RSP.romname, (const char *)"RAT ATTACK") != NULL)
		config.generalEmulation.hacks |= hack_ModifyVertexXyInShader;
	else if (strstr(RSP.romname, (const char *)"Quake") != NULL)
		config.generalEmulation.hacks |= hack_doNotResetOtherModeH|hack_doNotResetOtherModeL;
	else if (strstr(RSP.romname, (const char *)"QUAKE II") != NULL ||
			 strstr(RSP.romname, (const char *)"GAUNTLET LEGENDS") != NULL)
		config.generalEmulation.hacks |= hack_doNotResetOtherModeH;
	else if (strstr(RSP.romname, (const char *)"quarterback_club_98") != NULL)
		config.generalEmulation.hacks |= hack_LoadDepthTextures;
	else if (strstr(RSP.romname, (const char *)"WIN BACK") != NULL ||
		strstr(RSP.romname, (const char *)"OPERATION WINBACK") != NULL)
		config.generalEmulation.hacks |= hack_WinBack;
	else if (strstr(RSP.romname, (const char *)"POKEMON SNAP") != NULL)
		config.generalEmulation.hacks |= hack_Snap;
	else if (strstr(RSP.romname, (const char *)"MARIOKART64") != NULL)
		config.generalEmulation.hacks |= hack_MK64;
	else if (strstr(RSP.romname, (const char *)"Resident Evil II") ||
			 strstr(RSP.romname, (const char *)"BioHazard II"))
		config.generalEmulation.hacks |= hack_RE2 | hack_ModifyVertexXyInShader | hack_LoadDepthTextures;
	else if (strstr(RSP.romname, (const char *)"THPS") != NULL)
		config.generalEmulation.hacks |= hack_TonyHawk;
	else if (strstr(RSP.romname, (const char *)"NITRO64") != NULL)
		config.generalEmulation.hacks |= hack_WCWNitro;
	else if (strstr(RSP.romname, (const char *)"SUPER MARIO 64") != NULL)
		config.generalEmulation.hacks |= hack_SM64;

	RSP_SetDefaultState();
}

/* ROM name for the pipeline list (vk_ContextImpl.c) */
char *gli_pow2_romname(void) { return RSP.romname; }
