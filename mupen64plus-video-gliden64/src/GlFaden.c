/* GLideN64 processes the display list in its own thread while the main thread keeps running the N64
 * CPU. The HLE side (status bits, SP interrupt) stays in the main thread, only the body of
 * gli_RSP_ProcessDList runs here, with a copy of DMEM and dummy MI_INTR / SP_STATUS registers. The
 * core predicts the DP interrupt (rsp_core.c) and checks it at the sync point (pow2_glf_einholen in
 * rdp_core.c). Every other entry point of the plugin waits first (pow2_glf_warte), so there are
 * never two threads in GLideN64. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* dladdr, Dl_info */
#endif
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>
#include <time.h>
#include <execinfo.h>
#include <dlfcn.h>
#include <unistd.h>
#include <sys/syscall.h>
#include "Types.h"
#include "N64.h"
#include "GLideN64.h"

#define MI_INTR_DP_GLF 0x20

extern int gli_RSP_ProcessDList_vorlauf(void);
extern void gli_RSP_ProcessDList_rumpf(void);
extern void gli_RSP_ProcessDList(void);
extern int gli_glf_grund(void);
extern int gli_glf_typ(void);
extern int gli_glf_typ_synchron(int typ);
extern unsigned pow2_gl_fskosten(void);

static int glf_gesperrt;
/* Count the commands per task in the thread (gli_RSP_CheckDLCounter in RSP.c). Above the limit
 * the RSP is halted and this microcode runs synchronously from then on, so a runaway list costs
 * one frame instead of a freeze. */
unsigned pow2_glf_wz, pow2_glf_wz_grenze;
/* CPU time of the GL thread and the largest number of commands per task */
static pthread_t glf_th; static int glf_th_da;
static pthread_mutex_t glf_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t glf_cv_los = PTHREAD_COND_INITIALIZER, glf_cv_fertig = PTHREAD_COND_INITIALIZER;
static int glf_los, glf_auftrag;     /* under glf_mu: los = start the thread, auftrag = the thread is working */
static int glf_offen;                /* main thread only: handed over, pointers not restored yet */
static u8 glf_dmem[4096] __attribute__((aligned(16)));
static u8 *glf_dmem_echt;
static u32 *glf_mi_echt, *glf_sp_echt;
static void (*glf_ci_echt)(void);
static u32 glf_mi_attr, glf_sp_attr;
/* VI registers at the time of the handover (14 pointers in a row in N64.h, VI_STATUS to VI_Y_SCALE) */
#define GLF_VI_N 14
_Static_assert(offsetof(__typeof__(REG), VI_Y_SCALE) - offsetof(__typeof__(REG), VI_STATUS) ==
                   (GLF_VI_N - 1) * sizeof(u32 *),
               "VI pointers are not contiguous");
static u32 glf_vi_attr[GLF_VI_N], *glf_vi_echt[GLF_VI_N];
static void glf_vi_abzug(void)
{
	u32 **z = &REG.VI_STATUS;
	int k;
	for (k = 0; k < GLF_VI_N; k++) {
		glf_vi_echt[k] = z[k];
		if (z[k]) {
			glf_vi_attr[k] = *z[k];
			z[k] = &glf_vi_attr[k];
		}
	}
}
static void glf_vi_zurueck(void)
{
	u32 **z = &REG.VI_STATUS;
	int k;
	for (k = 0; k < GLF_VI_N; k++)
		z[k] = glf_vi_echt[k];
}
/* fk_fest = value of the last finished task, so it is deterministic */
static int glf_fs_letzt; static unsigned glf_fk_vor, glf_fk_fest;
extern int gli_glf_uc_passt(u32 uc, u32 ud);
extern int gli_glf_infloop_verwerfen(void);

/* microcode table by (uc_start, uc_dstart): type, synchronous runs, infloop seen */
#define GLF_UC 16
static struct {
	u32 uc, ud;
	int typ, n, inf, fs, fsn, vz;
	unsigned fk;
} glf_uc[GLF_UC];
static int glf_uc_n, glf_uc_jetzt = -1;
/* totals of the thread time and the waiting time */
unsigned long long pow2_glf_faden_ges, pow2_glf_warte_ges;   /* never reset */
static unsigned long long glf_n_async, glf_n_sync, glf_n_ohnefs, glf_warte_us, glf_faden_us, glf_ber;

static unsigned long long glf_us(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (unsigned long long)t.tv_sec * 1000000ull + t.tv_nsec / 1000;
}
static void glf_ci_leer(void) { }

static int glf_uc_suche(u32 uc, u32 ud, int neu)
{
	int i;
	for (i = 0; i < glf_uc_n; i++) if (glf_uc[i].uc == uc && glf_uc[i].ud == ud) return i;
	if (!neu) return -1;
	i = glf_uc_n < GLF_UC ? glf_uc_n++ : (int)(glf_n_sync % GLF_UC);
	glf_uc[i].uc = uc;
	glf_uc[i].ud = ud;
	glf_uc[i].typ = -1;
	glf_uc[i].n = 0;
	glf_uc[i].inf = 0;
	glf_uc[i].fs = glf_uc[i].fsn = 0;
	glf_uc[i].vz = -1;
	return i;
}


static int vn_offen;   /* under glf_mu: 1 = do the swap after the list */
/* vn_aus: set_image (Vulkan thread) and video_cb (main thread) never run at the same time */
static u32 vn_attr[GLF_VI_N]; static pthread_mutex_t vn_aus = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t vn_cv = PTHREAD_COND_INITIALIZER;   /* frame was shown */
/* origin of the pending and the last frame, repeated frames */
static u32 vn_org; unsigned pow2_vn_org_zeig;
static volatile int vn_eil;   /* the main thread is waiting */
static volatile int vn_bereit, vn_fertig;
extern void gliden64_vulkan_present(void); extern void gli_VI_UpdateScreen(void);
/* lost frames by reason. vn_alt = the main thread had a bundled frame that was never shown, it is
 * dropped. */
static int vn_alt; extern int pow2_swap_offen(void) __attribute__((weak));
/* called by pow2_gliden64_frame_done in libretro.c, only in the graphics thread */
void pow2_vn_bild_fertig(void) { vn_fertig = 1; }
extern unsigned long long pow2_dlz_ges; unsigned long long pow2_vn_dl;   /* finished lists at the last swap */
int pow2_glf_frei4(void);
/* start of the current and duration of the last task */
static volatile unsigned long long glf_t_los; static volatile unsigned glf_dauer;
/* 1 = there is a swap in the thread and it will probably be done within luft_us */
int pow2_vn_gleich_fertig(long long luft_us)
{
	long long rest; int o;
	if (luft_us < 2000 || !pow2_glf_frei4()) return 0;
	pthread_mutex_lock(&glf_mu);
	o = vn_offen;
	pthread_mutex_unlock(&glf_mu);
	if (!o) return vn_bereit;
	rest = (long long)glf_dauer - (long long)(glf_us() - glf_t_los); if (rest < 0) rest = 1000;
	return luft_us > rest - 3000;   /* a near miss is covered by the short wait in libretro.c */
}
static void vn_nachholen(void)   /* graphics thread: the list is done and the main thread keeps running */
{
	memcpy(glf_vi_attr, vn_attr, sizeof vn_attr);
	vn_fertig = 0;
	pow2_vn_dl = pow2_dlz_ges;
	const int alt = vn_alt; vn_alt = 0;
	gli_VI_UpdateScreen();
	/* same origin, GLideN64 won't output anything, but image 0 still holds the dropped frame */
	if (!vn_fertig && !(alt && pow2_glf_frei4())) return;
	pthread_mutex_lock(&vn_aus);
	if (vn_bereit) {
		struct timespec bis;
		clock_gettime(CLOCK_REALTIME, &bis);
		bis.tv_nsec += pow2_glf_frei4() ? 100000000L : 20000000L; /* bundled VIs may sleep 33-50 ms */
		if (bis.tv_nsec >= 1000000000L) {
			bis.tv_nsec -= 1000000000L;
			bis.tv_sec++;
		}
		while (vn_bereit && !vn_eil && pthread_cond_timedwait(&vn_cv, &vn_aus, &bis) == 0) { }
	}
	gliden64_vulkan_present();
	vn_org = *REG.VI_ORIGIN & 0x00ffffffu; vn_bereit = 1;
	pthread_mutex_unlock(&vn_aus);
}
int pow2_vn_bereit(void) { return vn_bereit; }
/* 1 = the thread has a buffer swap to do and isn't done with it */
int pow2_vn_unterwegs(void)
{
	int o;
	if (vn_bereit || !pow2_glf_frei4())
		return 0;
	pthread_mutex_lock(&glf_mu);
	o = vn_offen;
	pthread_mutex_unlock(&glf_mu);
	return o;
}
/* Main thread: 1 = a frame is ready. The lock is held until pow2_vn_frei. */
int pow2_vn_nimm(void)
{
	if (!vn_bereit)
		return 0;
	pthread_mutex_lock(&vn_aus);
	vn_bereit = 0;
	pow2_vn_org_zeig = vn_org;
	return 1;
}
void pow2_vn_frei(void) { pthread_cond_signal(&vn_cv); pthread_mutex_unlock(&vn_aus); }
/* main thread, frame for the next VI */
void pow2_vn_haupt(void)
{
	pthread_mutex_lock(&vn_aus);
	gliden64_vulkan_present();
	vn_org = *REG.VI_ORIGIN & 0x00ffffffu;
	vn_bereit = 1;
	pthread_mutex_unlock(&vn_aus);
}
/* the main thread is about to output a newer frame */
void pow2_vn_ueberholt(void)
{
	if (vn_bereit) {
		pthread_mutex_lock(&vn_aus);
		vn_bereit = 0;
		pthread_cond_signal(&vn_cv);
		pthread_mutex_unlock(&vn_aus);
	}
}
static int glf_sw_nach;   /* this task reported DP early, so protect the framebuffer again at the end */
extern int pow2_swpar_stufe(void) __attribute__((weak)); extern void pow2_sw_nachziehen(void) __attribute__((weak));
int pow2_glf_tid;   /* thread id of the GL thread, used by fb.c */
static void *glf_faden(void *a)
{
	(void)a;
	pow2_glf_tid = (int)syscall(SYS_gettid);
	for (;;) {
		unsigned long long t0;
		pthread_mutex_lock(&glf_mu);
		while (!glf_los) pthread_cond_wait(&glf_cv_los, &glf_mu);
		glf_los = 0;
		pthread_mutex_unlock(&glf_mu);
		t0 = glf_us(); glf_t_los = t0;
		pow2_glf_wz = 0; pow2_glf_wz_grenze = 80000;   /* only set in the thread */
		gli_RSP_ProcessDList_rumpf();
		pow2_glf_wz_grenze = 0;
		{ extern void pow2_tf_schub(void); pow2_tf_schub(); }   /* let the depth thread start on the rest right away */
		glf_fk_vor = pow2_gl_fskosten();
		/* total */
		{
			unsigned long long d_ = glf_us() - t0;
			glf_dauer = (unsigned)d_;
			glf_faden_us += d_;
			__atomic_fetch_add(&pow2_glf_faden_ges, d_, __ATOMIC_RELAXED);
		}
		pthread_mutex_lock(&glf_mu);
		if (vn_offen) {
			pthread_mutex_unlock(&glf_mu);
			vn_nachholen();
			pthread_mutex_lock(&glf_mu);
			vn_offen = 0;
		}
		if (glf_sw_nach && pow2_sw_nachziehen) {
			pthread_mutex_unlock(&glf_mu);
			pow2_sw_nachziehen();
			pthread_mutex_lock(&glf_mu);
		}
		glf_auftrag = 0;
		pthread_cond_signal(&glf_cv_fertig);
		pthread_mutex_unlock(&glf_mu);
	}
	return NULL;
}

int pow2_glf_im_faden(void) { return glf_th_da && pthread_equal(pthread_self(), glf_th); }
int pow2_glf_unterwegs(void) { return glf_offen; }
void pow2_glf_warte(void);
/* new game, reset the microcode table and the lock */
void pow2_glf_neustart(void)
{
	pow2_glf_warte();
	vn_bereit = 0;
	glf_uc_n = 0;
	glf_uc_jetzt = -1;
	glf_gesperrt = 0;
	glf_fk_vor = glf_fk_fest = 0;
}
int pow2_glf_letzt_fs(void) { return glf_fs_letzt; }
unsigned pow2_glf_fk_vor(void) { return glf_fk_fest; }
static int glf_f5_auftrag;   /* the current task is F5Indi_Naboo */
unsigned pow2_glf_fk_uc(void)
{
	unsigned f = glf_uc_jetzt >= 0 ? glf_uc[glf_uc_jetzt].fk : 0;
	/* no cost model for F5, use a fixed delay */
	if (!f && glf_f5_auftrag) { extern unsigned pow2_glf_f5naboo(void); f = pow2_glf_f5naboo(); }
	return f;
}

#define WZ_N 24
void pow2_glf_warte(void)
{
	if (!glf_offen || pow2_glf_im_faden()) return;
	if (vn_bereit && pow2_glf_frei4()) {
		pthread_mutex_lock(&vn_aus);
		vn_eil = 1;
		pthread_cond_signal(&vn_cv);
		pthread_mutex_unlock(&vn_aus);
	}
	pthread_mutex_lock(&glf_mu);
	if (glf_auftrag) {
		unsigned long long t0 = glf_us();
		while (glf_auftrag) {   /* the timeout is only for the log, a running task can't be changed to synchronous */
			struct timespec bis;
			clock_gettime(CLOCK_REALTIME, &bis);
			bis.tv_sec += 2;
			pthread_cond_timedwait(&glf_cv_fertig, &glf_mu, &bis);
		}
		/* total */
		{
			unsigned long long d_ = glf_us() - t0;
			glf_warte_us += d_;
			__atomic_fetch_add(&pow2_glf_warte_ges, d_, __ATOMIC_RELAXED);
		}
	}
	pthread_mutex_unlock(&glf_mu);
	/* keep the F5 state in DMEM like a synchronous run (not the header from 0xFC0) */
	if (glf_f5_auftrag) { memcpy(glf_dmem_echt, glf_dmem, 0xFC0); glf_f5_auftrag = 0; }
	DMEM = glf_dmem_echt;
	REG.MI_INTR = glf_mi_echt;
	REG.SP_STATUS = glf_sp_echt;
	CheckInterrupts = glf_ci_echt;
	glf_vi_zurueck();
	glf_fs_letzt = (glf_mi_attr & MI_INTR_DP_GLF) != 0;
	glf_fk_fest = glf_fk_vor;
	if (glf_uc_jetzt >= 0) glf_uc[glf_uc_jetzt].fk = glf_fk_vor;   /* cost per microcode */
	glf_offen = 0;
	/* Infloop in the thread: the game was already told that the task is done, so drop the rest.
	 * Otherwise the next task would continue the old list. */
	gli_glf_infloop_verwerfen();
}

/* called by rdp_core.c if there was no full sync for a predicted DP */
void pow2_glf_ohne_fs(void)
{
	glf_n_ohnefs++;
	/* A wrong prediction only gives a DP without effect, so allow 30 %. Some games use several
	 * lists per frame. */
	if (!glf_gesperrt && glf_n_async >= 200 && glf_n_ohnefs * 10 > glf_n_async * 3) {
		glf_gesperrt = 1;
	}
}


/* this microcode never sends a full sync, so don't predict one */
int pow2_glf_dp_vorhersagen(void)
{
	/* 2-bit counter */
	if (glf_uc_jetzt >= 0 && !glf_uc[glf_uc_jetzt].inf && glf_uc[glf_uc_jetzt].fsn >= 10) {
		if (glf_uc[glf_uc_jetzt].vz < 0) { glf_uc[glf_uc_jetzt].vz = glf_uc[glf_uc_jetzt].fs == 0 ? 0 : 3;
			}
		return glf_uc[glf_uc_jetzt].vz >= 2;
	}
	if (glf_uc_jetzt >= 0 && !glf_uc[glf_uc_jetzt].inf && glf_uc[glf_uc_jetzt].fsn >= 10 &&
	    glf_uc[glf_uc_jetzt].fs == 0) {
		return 0;
	}
	return 1;
}
void pow2_glf_fs_unerwartet(void)
{
	/* no switching back and forth, pow2_glf_ausgang updates the counter */
		pow2_glf_ohne_fs();
		return;
}

/* update the 2-bit counter with the result of the task */
void pow2_glf_ausgang(int fs)
{
	if (glf_uc_jetzt < 0 || glf_uc[glf_uc_jetzt].vz < 0) return;
	if (fs) { if (glf_uc[glf_uc_jetzt].vz < 3) glf_uc[glf_uc_jetzt].vz++; }
	else if (glf_uc[glf_uc_jetzt].vz > 0) glf_uc[glf_uc_jetzt].vz--;
}

/* called in the thread (RSP.c) while the main thread waits, so glf_uc_jetzt doesn't change */
void pow2_glf_waechter_griff(void)
{
	if (glf_uc_jetzt >= 0) glf_uc[glf_uc_jetzt].inf = 1;
}

/* infloop within the list, this microcode stays synchronous */
void pow2_glf_infloop(void)
{
	if (glf_uc_jetzt >= 0 && !glf_uc[glf_uc_jetzt].inf) {
		glf_uc[glf_uc_jetzt].inf = 1;
	}
}

static void glf_bericht(void)
{
	if (++glf_ber % 600) return;
	glf_n_async = glf_n_sync = glf_n_ohnefs = glf_warte_us = glf_faden_us = 0;
}

#define SND_MAXB 32768

/* Protects the inputs of a running list (display list, matrices, vertices, lights) from writes by
 * the game. States only change under ew_lk. The signal handler only uses memcpy, mmap, mprotect,
 * clock_gettime and atomics. */
#include <stdint.h>
#include <signal.h>
#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>
#include "GBI.h"
#include "gDP.h"
#include "DisplayWindow.h"
#define EW_LEN 0x800000u
#define EW_S (EW_LEN >> 12)
enum {
	EW_FREI = 0,
	EW_KALT = 1,
	EW_HEISS = 2,
	EW_GLFREI = 3,
	EW_GLHEISS = 4 /* opened by the graphics thread, a copy is in the shadow */
};
extern u8 *pow2_rdram_cpu __attribute__((weak)), *pow2_rdram_rdp __attribute__((weak));
extern int pow2_rdram_fd __attribute__((weak)); extern unsigned pow2_rdram_gen __attribute__((weak));
extern int pow2_sw_besitzt(uint32_t) __attribute__((weak));
extern int pow2_tf_besitzt(uint32_t);
static int ew_an = -1, ew_n = 64, ew_sfd = -1, ew_bereit; static unsigned ew_gen, ew_alter;
static u8 *ew_ein, *ew_tx /* view of the texture loaders */, *ew_schatten;
static volatile u8 ew_z[EW_S];
static volatile int ew_lk;
static struct sigaction ew_alt;
static void ew_sperr(void) { while (__atomic_exchange_n(&ew_lk, 1, __ATOMIC_ACQUIRE)) sched_yield(); }
static void ew_auf(void) { __atomic_store_n(&ew_lk, 0, __ATOMIC_RELEASE); }
/* Save page p and let the readers use the copy (under ew_lk). faden = opened by the graphics
 * thread, then the texture loaders keep the original. */
static int ew_kopie(uint32_t p, int faden)
{
	const size_t o = (size_t)p << 12;
	memcpy(ew_schatten + o, pow2_rdram_rdp + o, 4096);
	if (mmap(ew_ein + o, 4096, PROT_READ, MAP_SHARED | MAP_FIXED, ew_sfd, (off_t)o) == MAP_FAILED) return 0;
	{
	  if (!faden) mmap(ew_tx + o, 4096, PROT_READ, MAP_SHARED | MAP_FIXED, ew_sfd, (off_t)o); }
	ew_z[p] = faden ? EW_GLHEISS : EW_HEISS;
	return 1;
}
/* Write to a protected page? 1 = handled, repeat the access. */
int pow2_ew_treffer(uint8_t *a)
{
	uint32_t p; int r = 0;
	if (ew_an != 1 || !ew_bereit || a < pow2_rdram_cpu || a >= pow2_rdram_cpu + EW_LEN) return 0;
	p = (uint32_t)(a - pow2_rdram_cpu) >> 12;
	ew_sperr();
	if (ew_z[p] == EW_KALT) {
		const size_t o = (size_t)p << 12;
		/* commands see the copy, texture loaders the original */
		if (pow2_glf_im_faden()) { if (!ew_kopie(p, 1)) ew_z[p] = EW_GLFREI; r = 1; }
		else {
			if (!ew_kopie(p, 0)) ew_z[p] = EW_GLFREI;
			r = 1;
		}
		mprotect(pow2_rdram_cpu + o, 4096, PROT_READ | PROT_WRITE);
	}
	ew_auf();
	return r;
}
/* Another handler is about to unprotect [lo,hi) while a task is running. Save the first, the last
 * and the accessed page before that, only the edges share a page with game data. If the graphics
 * thread opens it, only the two edges. */
void pow2_ew_sichern(uint32_t lo, uint32_t hi, uint32_t off)
{
	uint32_t s[3];
	int i;
	const int faden = pow2_glf_im_faden();
	if (ew_an != 1 || !ew_bereit || !glf_offen || hi <= lo || hi > EW_LEN) return;
	s[0] = lo >> 12;
	s[1] = (hi - 1) >> 12;
	s[2] = off >> 12;
	ew_sperr();
	for (i = 0; i < (faden ? 2 : 3); i++) {
		if (s[i] >= EW_S || (ew_z[s[i]] != EW_FREI && ew_z[s[i]] != EW_KALT)) continue;
		ew_kopie(s[i], faden);
	}
	ew_auf();
}
/* another handler will protect this range itself (color or depth buffer), so the pages belong to it
 * now */
void pow2_ew_puffer(uint32_t lo, uint32_t hi)
{
	uint32_t p;
	if (ew_an != 1 || !ew_bereit) return;
	if (hi > EW_LEN) hi = EW_LEN;
	ew_sperr();
	for (p = lo >> 12; p < (hi + 4095u) >> 12; p++) if (ew_z[p] == EW_KALT) ew_z[p] = EW_FREI;
	ew_auf();
}
/* Every task costs about 0.7 ms for the handover. Games with many short tasks per VI lose speed
 * with the thread, so wait like without it above 1.2 tasks per VI and go back below 0.9. First
 * decision after 64 tasks, then every 256. Main thread only, the graphics thread is idle. */
static int ew_zu;
extern unsigned pow2_vi_lohnz __attribute__((weak));
extern volatile unsigned pow2_gpu_rueck;
/* If the GPU is the limit, the thread only makes the game slower. If the GPU was still busy for
 * more than 5/8 of the submits, wait like without the thread for 600 VIs, doubled each time up to
 * 4800. */
static int ew_gpu_zu(int an)
{
	static unsigned bis, halt = 600, seit; const unsigned j = pow2_vi_lohnz;
	if (an < 6) return 0;
	if (bis) {
		if ((int)(j - bis) < 0)
			return 1;
		bis = 0;
		seit = j;
		pow2_gpu_rueck = 0;
		return 0;
	}
	if (pow2_gpu_rueck < 160) return 0;
	halt = seit && j - seit < 1200 ? (halt < 4800 ? halt * 2 : 4800) : 600;
	bis = j + halt;
	if (!bis)
		bis = 1;
	return 1;
}
static int ew_kurz;   /* short tasks */
/* The game reads depth values from RDRAM after the DP interrupt (Perfect Dark uses them for the
 * lights). With an early DP it would get old values, so from the first such task on wait like
 * without the thread. */
static volatile unsigned tl_n; static int tl_zu;
/* With an early DP the write guard is never active, so a game that reads the picture with the CPU
 * would get an old one. Every 64th task runs without the early DP to check this, and the first hit
 * turns the thread off for this game. */
extern unsigned long long pow2_sw_lesetreffer __attribute__((weak));
static int sa_zu;
static unsigned sa_probe;
static unsigned long long sa_alt;
static unsigned sa_rest;
extern unsigned long long pow2_glf_auftr_n;
void pow2_glf_tieflese(void) { __atomic_fetch_add(&tl_n, 1, __ATOMIC_RELAXED); }
static void ew_lohnt(int an)
{
	static int da;
	static unsigned n, vi0;
	unsigned v, r;
	if (pow2_swpar_stufe && pow2_swpar_stufe() >= 2) {   /* pause for a while instead of turning it off */
		const unsigned long long t_ =
		    &pow2_sw_lesetreffer ? __atomic_load_n(&pow2_sw_lesetreffer, __ATOMIC_RELAXED) : 0ull;
		if (t_ != sa_alt) { sa_alt = t_; sa_rest = 16; }
		if (sa_rest) {
			sa_rest--;
			ew_zu = 1;
			return;
		}
	} else {
	if (!sa_zu && &pow2_sw_lesetreffer && __atomic_load_n(&pow2_sw_lesetreffer, __ATOMIC_RELAXED)) { sa_zu = 1; }
	if (sa_zu) { ew_zu = 1; return; }
	}
	if (tl_zu || tl_n) {
		if (!tl_zu) {
			tl_zu = 1;
		}
		ew_zu = 1;
		return;
	}
	if (an < 5 || !&pow2_vi_lohnz) return;
	if (!da) {
		ew_kurz = ew_zu = 1;
		n = 192;
		vi0 = pow2_vi_lohnz;
		da = 1;
		return;
	}
	/* this task runs without the early DP */
	ew_zu = ew_kurz || ew_gpu_zu(an) ||
	        (!(pow2_swpar_stufe && pow2_swpar_stufe() >= 2) &&
	         (++sa_probe & 63u) == 0); /* not needed with SWPAR 2 */
	if (++n < 256) return;
	v = pow2_vi_lohnz - vi0;
	vi0 = pow2_vi_lohnz;
	r = v ? (da == 1 ? 64u : 256u) * 100u / v : 0;
	n = 0;
	if (v && (ew_kurz ? r < (da == 1 ? 120u : 90u) : r >= 120u)) { ew_kurz = !ew_kurz; if (ew_kurz) ew_zu = 1; }
	da = 2;
}
extern unsigned long long pow2_sig_z[2][16];
#define EWZ(i) __atomic_fetch_add(&pow2_sig_z[pow2_glf_im_faden() ? 1 : 0][i], 1ull, __ATOMIC_RELAXED)
static void ew_handler(int sig, siginfo_t *si, void *uc)
{
	uint8_t *a = (uint8_t *)si->si_addr;
	EWZ(8);
	if (pow2_ew_treffer(a)) { EWZ(9); return; }
	if (ew_bereit && a >= pow2_rdram_cpu && a < pow2_rdram_cpu + EW_LEN) {
		const uint32_t off = (uint32_t)(a - pow2_rdram_cpu);
		/* the other thread has already opened this page, try again */
		if (!(pow2_sw_besitzt && pow2_sw_besitzt(off)) && !pow2_tf_besitzt(off)) {
			static uint8_t *m_a[16]; static int m_n[16];   /* counter per thread, like in TiefFaden.c */
			const uintptr_t ps_ = (uintptr_t)pthread_self();
			const unsigned s_ = (unsigned)((ps_ >> 12) ^ (ps_ >> 20) ^ (ps_ >> 28)) & 15u;
			if (__atomic_exchange_n(&m_a[s_], a, __ATOMIC_RELAXED) != a)
				__atomic_store_n(&m_n[s_], 0, __ATOMIC_RELAXED);
			if (__atomic_fetch_add(&m_n[s_], 1, __ATOMIC_RELAXED) < 16) { EWZ(10); return; }
		}
	}
	if ((ew_alt.sa_flags & SA_SIGINFO) && ew_alt.sa_sigaction) {
		EWZ(11);
		ew_alt.sa_sigaction(sig, si, uc);
		return;
	}
	if (ew_alt.sa_handler == SIG_IGN) return;
	sigaction(SIGSEGV, &ew_alt, NULL);
}
static int ew_einblenden(
    void) /* main thread, the graphics thread is idle: everything is open, readers see the original */
{
	void *e; unsigned i;
	ew_bereit = 0;
	if (ew_sfd < 0) {
		ew_sfd = memfd_create("pow2schatten", 0);
		if (ew_sfd < 0 || ftruncate(ew_sfd, EW_LEN) != 0) return 0;
		e = mmap(NULL, EW_LEN, PROT_READ | PROT_WRITE, MAP_SHARED, ew_sfd, 0);
		if (e == MAP_FAILED) return 0;
		ew_schatten = (u8 *)e;
	}
	e = mmap(ew_ein, EW_LEN, PROT_READ, MAP_SHARED | (ew_ein ? MAP_FIXED : 0), pow2_rdram_fd, 0);
	if (e == MAP_FAILED) return 0;
	ew_ein = (u8 *)e;
	e = mmap(ew_tx, EW_LEN, PROT_READ, MAP_SHARED | (ew_tx ? MAP_FIXED : 0), pow2_rdram_fd, 0);
	if (e == MAP_FAILED) return 0;
	ew_tx = (u8 *)e;
	for (i = 0; i < EW_S; i++) ew_z[i] = EW_FREI;
	ew_alter = 0;
	ew_gen = pow2_rdram_gen;
	ew_bereit = 1;
	return 1;
}
/* View for the readers of the current list, NULL = RDRAM. Microcodes that write to RDRAM themselves
 * don't get it. */
static int ew_ausgel;
static int ew_typ_ok(int typ)
{
	return !(typ < 0 || typ == Turbo3D || typ == ZSortp || typ == T3DUX || typ == ZSortBOSS ||
	         typ == F5Rogue || typ == F5Indi_Naboo);
}
u8 *pow2_ew_sicht(int typ)
{
	if (ew_an != 1 || !ew_bereit || ew_zu || ew_ausgel || !pow2_glf_im_faden() || !ew_typ_ok(typ)) return NULL;
	return ew_ein;
}
/* Pointer for an access of GLideN64 to [a, a+n): the RDP view if the whole range belongs to the
 * write guard and not to the depth thread, otherwise RDRAM. */
static unsigned long long gli_sw3_n;
static int gli_sw3_an(void)
{
	static int st = -1;
	if (st < 0)
		st = pow2_swpar_stufe ? pow2_swpar_stufe() : 0;
	return st >= 3 && pow2_sw_besitzt && pow2_rdram_rdp && RDRAM != pow2_rdram_rdp;
}
u8 *gli_rdram_fuer(u32 a, u32 n)
{
	if (n && gli_sw3_an()) {
		const u32 s = a & 0x7fffffu, e = (a + n - 1u) & 0x7fffffu;
		if (e >= s && pow2_sw_besitzt(s) && pow2_sw_besitzt(e) && !pow2_tf_besitzt(s) &&
		    !pow2_tf_besitzt(e)) {
			__atomic_fetch_add(&gli_sw3_n, 1ull, __ATOMIC_RELAXED);
			return pow2_rdram_rdp;
		}
	}
	return RDRAM;
}
/* View for the texture loaders. Touch pages of buffers in the CPU view first, so the other handlers
 * fetch color and depth, then read everything from the protected view. */
u8 *pow2_ew_tex(u32 a, u32 n)
{
	u32 p, e;
	if (ew_an != 1 || !ew_bereit || !ew_ein || gli_ein != ew_ein || !pow2_glf_im_faden()) return RDRAM;
	if (a >= EW_LEN || n == 0) return RDRAM;
	e = (n > EW_LEN - a) ? EW_LEN : a + n;
	for (p = a >> 12; p < (e + 4095u) >> 12; p++)
		/* don't touch pages of the write guard */
		if ((ew_z[p] == EW_FREI || ew_z[p] == EW_GLFREI || ew_z[p] == EW_GLHEISS) &&
		    !(gli_sw3_an() && pow2_sw_besitzt((u32)p << 12) && !pow2_tf_besitzt((u32)p << 12)))
			(void)*(volatile u8 *)(RDRAM + ((size_t)p << 12));
	return ew_tx;
}
/* May the game see SP and DP as done while the thread is still drawing? Only with the protection,
 * an allowed microcode and without errors. */
static int gf_an = -1, gf_ok;
static u32 gf_sperr_uc[16];
static int gf_sperr_n;
int pow2_glf_frei(void) { return gf_ok && ew_bereit && glf_offen; }
static int gf_scan_fs;
/* DP of the last list was reported early, so its buffer swap may come after the next list has started */
static int gf_dp_frueh;
void pow2_glf_dp_frueh(void) { gf_dp_frueh = 1; }
int pow2_glf_frei_dp(void)   /* report DP early only if there will be a full sync, or there already was one */
{
	if (!pow2_glf_frei()) return 0;
	if (gf_scan_fs) return 1;
	if (__atomic_load_n(&glf_mi_attr, __ATOMIC_ACQUIRE) & MI_INTR_DP_GLF) { return 1; }
	return 0;
}
/* 1 = the thread is still working and the early DP is allowed */
int pow2_glf_frei3(void) { return gf_an >= 3 && gf_ok && ew_bereit; }
int pow2_glf_frei4(void) { return gf_an >= 4; }
int pow2_glf_vi_still(void)
{
	return gf_an >= 2 && gf_ok && ew_bereit && glf_offen && __atomic_load_n(&glf_auftrag, __ATOMIC_ACQUIRE);
}
/* Main thread at the VI: 1 = the thread will do the swap, 3 = there is already one pending (sync
 * and ask again), 2 = the thread is done but a frame wasn't shown yet (show it first), 0 = nothing
 * to do */
int pow2_glf_vi_nach(void)
{
	int r = 0, k;
	if (gf_an < 3 || !gf_ok || !ew_bereit) return 0;
	if (!glf_offen) return vn_bereit ? 2 : 0;
	pthread_mutex_lock(&glf_mu);
	if (glf_auftrag && !vn_offen) {
		for (k = 0; k < GLF_VI_N; k++)
			vn_attr[k] = glf_vi_echt[k] ? *glf_vi_echt[k] : 0;
		vn_alt = pow2_swap_offen ? pow2_swap_offen() : 0;
		vn_eil = 0;
		vn_offen = 1;
		r = 1;
	} else if (glf_auftrag)
		r = 3;
	else if (vn_bereit) r = 2;
	pthread_mutex_unlock(&glf_mu);
	return r;
}
/* DP was already reported but the list had no full sync, wait for this microcode from now on */
void pow2_glf_frei_kein_fs(void)
{
	const u32 uc = glf_uc_jetzt >= 0 ? glf_uc[glf_uc_jetzt].uc : 0;
	if (gf_sperr_n < 16) gf_sperr_uc[gf_sperr_n++] = uc;
}
unsigned long long pow2_glf_gfok_n, pow2_glf_auftr_n;   /* all tasks, tasks with early DP */
/* bit 0: input protection on, 1: off because of short tasks, 2: off because of the GPU, 3: off
 * because of depth reads */
static void gf_setzen(void)
{
	int k, t = glf_uc_jetzt >= 0 ? glf_uc[glf_uc_jetzt].typ : -1;
	if (gf_an < 0) { gf_an = 6; /* 0 without the input protection */ }
	gf_ok = gf_an > 0 && ew_an == 1 && ew_bereit && !ew_zu && ew_typ_ok(t);
	for (k = 0; gf_ok && k < gf_sperr_n; k++) if (gf_sperr_uc[k] == glf_uc[glf_uc_jetzt].uc) gf_ok = 0;
	gf_scan_fs = 0;
	if (gf_ok) {
		extern int gli_glf_scan_fs(const u8 *, int);
		gf_scan_fs = gli_glf_scan_fs(ew_ein, t);   /* t = known type */
	}
	__atomic_fetch_add(&pow2_glf_auftr_n, 1, __ATOMIC_RELAXED);
	if (gf_ok)
		__atomic_fetch_add(&pow2_glf_gfok_n, 1, __ATOMIC_RELAXED);
}
/* k: 0 = command, 1 = matrix, 2 = vertices, 3 = light or viewport, 4 = texture */
static void ew_uebergabe(void)   /* main thread, right before the task starts */
{
	uint32_t p, q; unsigned h = 0;
	if (ew_an < 0) {
		ew_an = &pow2_rdram_fd && &pow2_rdram_gen && &pow2_rdram_cpu && &pow2_rdram_rdp &&
		        pow2_rdram_cpu && pow2_rdram_rdp && pow2_rdram_fd >= 0;
		if (ew_an) {
			struct sigaction sa; memset(&sa, 0, sizeof sa);
			if (!ew_einblenden()) ew_an = 0;
			else {
				sa.sa_sigaction = ew_handler;
				sa.sa_flags = SA_SIGINFO | SA_NODEFER;
				sigemptyset(&sa.sa_mask);
				sigaction(SIGSEGV, &sa, &ew_alt);
			}
		}
	}
	if (ew_an != 1) return;
	if (ew_gen != pow2_rdram_gen) {   /* new game, the CPU view was mapped again and is open */
		if (pow2_rdram_fd < 0 || !pow2_rdram_cpu || !ew_einblenden()) { ew_bereit = 0; return; }
	}
	ew_sperr();
	if (++ew_alter >= (unsigned)ew_n) {   /* cool down: all readers back to the original, find the hot pages again */
		if (mmap(ew_tx, EW_LEN, PROT_READ, MAP_SHARED | MAP_FIXED, pow2_rdram_fd, 0) != MAP_FAILED
		    && mmap(ew_ein, EW_LEN, PROT_READ, MAP_SHARED | MAP_FIXED, pow2_rdram_fd, 0) != MAP_FAILED)
			for (p = 0; p < EW_S; p++) if (ew_z[p] != EW_KALT) ew_z[p] = EW_FREI;
		ew_alter = 0;
	}
	for (p = 0; p < EW_S; ) {
		#define EW_NIMM(x) (ew_z[x] == EW_FREI && !(pow2_sw_besitzt && pow2_sw_besitzt((x) << 12)) && !pow2_tf_besitzt((x) << 12))
		if (ew_z[p] == EW_HEISS || ew_z[p] == EW_GLHEISS) {
			memcpy(ew_schatten + ((size_t)p << 12), pow2_rdram_rdp + ((size_t)p << 12), 4096);
			h++;
			p++;
			continue;
		}
		if (!EW_NIMM(p)) { p++; continue; }
		for (q = p; q < EW_S && EW_NIMM(q); q++) ew_z[q] = EW_KALT;
		if (mprotect(pow2_rdram_cpu + ((size_t)p << 12), (size_t)(q - p) << 12, PROT_READ) != 0) {
			for (; p < q; p++)
				ew_z[p] = EW_GLFREI;
		}
		p = q;
		#undef EW_NIMM
	}
	ew_auf();
}

void pow2_glf_processdlist(void)
{
	int g, i; u32 uc, ud;
	pow2_glf_warte();
	if (gf_dp_frueh) {   /* otherwise this list starts with the modes of the last one (red hills in Mace) */
		gf_dp_frueh = 0;
		gli_othermode_grundwert();
		gDP.changed |= CHANGED_RENDERMODE | CHANGED_CYCLETYPE | CHANGED_ALPHACOMPARE;
	}
	if (glf_gesperrt) { gli_RSP_ProcessDList(); return; }
	uc = *(u32 *)&DMEM[0x0FD0]; ud = *(u32 *)&DMEM[0x0FD8];
	i = glf_uc_suche(uc, ud, 1); glf_uc_jetzt = i;
	g = gli_glf_grund(); /* 1 Stereo, 2 infloop offen, 5 FREEZE, 6 PD-Tiefe, 7 FBInfo */
	if (!g) {
		if (glf_uc[i].typ < 0) g = 3;                      /* this microcode has never run synchronously */
		else if (gli_glf_typ_synchron(glf_uc[i].typ)) g = 4;
		else if (glf_uc[i].inf) g = 10;
		else if (glf_uc[i].n < 30) g = 8;
	}
	if (g) {
		/* DP bit before, if it is set don't count this task */
		u32 dp0 = REG.MI_INTR ? (*REG.MI_INTR & MI_INTR_DP_GLF) : MI_INTR_DP_GLF;
		glf_n_sync++;
		gli_RSP_ProcessDList();
		if (gli_glf_uc_passt(uc, ud)) { glf_uc[i].typ = gli_glf_typ(); glf_uc[i].n++;
			/* was there a full sync? */
			if (!dp0 && REG.MI_INTR) { glf_uc[i].fsn++; if (*REG.MI_INTR & MI_INTR_DP_GLF) glf_uc[i].fs++; }
			}
		glf_bericht();
		return;
	}
	/* skipped, already reported as done */
	if (!gli_RSP_ProcessDList_vorlauf()) {
		glf_n_sync++;
		glf_bericht();
		return;
	}
	if (!glf_th_da) {
		if (pthread_create(&glf_th, NULL, glf_faden, NULL) != 0) {
			glf_gesperrt = 1;
			gli_RSP_ProcessDList_rumpf(); return;
		}
		/* thread name for perf */
		{ extern int pthread_setname_np(pthread_t, const char *); pthread_setname_np(glf_th, "glfaden"); }
		glf_th_da = 1;
	}
	/* load the microcode here, so the scan uses the right tables */
	if (gf_an > 0 && !gli_glf_uc_passt(uc, ud) && ew_typ_ok(glf_uc[i].typ)) {
		extern void gli_gSPLoadUcodeEx(u32, u32, u16); gli_gSPLoadUcodeEx(uc, ud, (u16)*(u32 *)&DMEM[0x0FDC]);
		gli_glf_uc_passt(uc, ud); }
	{
		extern void pow2_tfa_vor_liste(void);
		pow2_tfa_vor_liste();
	} /* the GL thread is idle, so this can change here */
	/* empty the depth ring before the GL thread rasterizes directly */
	{ extern void pow2_tf_freigeben(void); pow2_tf_freigeben(); }
	{ extern int gli_glf_ist_f5(void); glf_f5_auftrag = gli_glf_ist_f5(); }
	memcpy(glf_dmem, DMEM, sizeof glf_dmem);
	glf_dmem_echt = DMEM;
	DMEM = glf_dmem;
	glf_mi_attr = 0;
	glf_mi_echt = REG.MI_INTR;
	REG.MI_INTR = &glf_mi_attr;
	glf_sp_echt = REG.SP_STATUS;
	if (glf_sp_echt) {
		glf_sp_attr = *glf_sp_echt;
		REG.SP_STATUS = &glf_sp_attr;
	}
	glf_ci_echt = CheckInterrupts; CheckInterrupts = glf_ci_leer;
	glf_vi_abzug();
	/* also for the first task */
	{ int an_ = gf_an; if (an_ < 0) { an_ = 6; }
	ew_lohnt(an_); }
	ew_ausgel = 0;
	if (!ew_zu) { if (!ew_typ_ok(glf_uc[i].typ)) { ew_ausgel = 1; }
	              else ew_uebergabe(); }   /* no copy for microcodes that never run in the thread */
	gf_setzen();
	glf_sw_nach = gf_ok && pow2_swpar_stufe && pow2_swpar_stufe() >= 2;
	glf_n_async++; glf_offen = 1;
	pthread_mutex_lock(&glf_mu);
	glf_auftrag = 1; glf_los = 1;
	pthread_cond_signal(&glf_cv_los);
	pthread_mutex_unlock(&glf_mu);
	glf_bericht();
}
