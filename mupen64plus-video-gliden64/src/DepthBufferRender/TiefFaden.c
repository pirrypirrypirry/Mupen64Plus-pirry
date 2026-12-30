/* Software depth (CopyDepth 2) in its own thread. SoftwareRender.c queues one job per triangle with
 * everything it needs (vertices, dzdx, zLUT, width, target, scissor), and the thread writes through
 * the second RDRAM mapping (pow2_rdram_rdp), which is always writable. Before a job is queued, its
 * target is protected in the CPU view. If someone reads there, the SIGSEGV handler waits until the
 * ring is empty and unprotects everything. */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <linux/futex.h>
#include "N64.h"
#include "gDP.h"
#include "DepthBufferRender.h"

extern uint8_t *pow2_rdram_cpu, *pow2_rdram_rdp;
extern int pthread_setname_np(pthread_t, const char *);   /* the forced include pulls in stdio before _GNU_SOURCE */

typedef struct {
	vertexi v[12];
	int n, dzdx;
	const u16 *zlut;
	u32 breite, adr;
	f32 ulx, uly, lrx, lry;
} tf_auftrag;

#define TF_N 4096u
#define TF_LEN 0x800000u
#define TF_BEREICHE 4
static tf_auftrag tf_ring[TF_N];
/* own cache line for each, they are written by different threads */
typedef struct {
	atomic_uint v;
	char pad[60];
} __attribute__((aligned(64))) tf_zeile;
typedef struct {
	atomic_int v;
	char pad[60];
} __attribute__((aligned(64))) tf_zeile_i;
static tf_zeile tf_W_, tf_R_;
static tf_zeile_i tf_S_;
#define tf_w (tf_W_.v)
#define tf_r (tf_R_.v)
#define tf_schlaf (tf_S_.v)
static int tf_an = -1;
static pthread_t tf_faden;
static volatile uint32_t tf_lo[TF_BEREICHE], tf_hi[TF_BEREICHE];
static volatile int tf_nb;
static struct sigaction tf_alt;
/* 1 = lists in the GL thread use the depth thread too. All changes of the list of protected ranges
 * are made under tf_lk, and the handler searches it under the same lock. tf_frei_gen shows that a
 * page was freed in the meantime, the access is then simply repeated. */
static int tf_async = -1;
static atomic_flag tf_lk = ATOMIC_FLAG_INIT;
static atomic_uint tf_frei_gen;
static atomic_uint tf_waisen;   /* orphaned protections that were removed */   /* retries in the handler */
static void tf_lk_an(void) { while (atomic_flag_test_and_set_explicit(&tf_lk, memory_order_acquire)) sched_yield(); }
static void tf_lk_ab(void) { atomic_flag_clear_explicit(&tf_lk, memory_order_release); }
static unsigned tf_auftraege, tf_fehler, tf_voll, tf_sperren;
static _Atomic unsigned long long tf_fehler_ges;   /* accesses to protected depth pages since the start */
/* Every CPU access to a protected page has to drain the ring. If there are too many, rasterize
 * in the main thread for some windows and try again later, the pause doubles up to 8 windows. */
static int tf_pause, tf_pause_len = 1;

static uint64_t tf_jetzt(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static void tf_wecken(void) { syscall(SYS_futex, (uint32_t *)&tf_w, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0); }

/* Measure the raster time for 2 s in the depth thread, and only switch to direct rasterizing if it
 * is below the limit. Switching right away empties the ring and puts all the work on the GL thread. */
static atomic_int tfh_mess;
static _Atomic unsigned long long tfh_ns;

static void *tf_lauf(void *arg)
{
	(void)arg;
	for (;;) {
		unsigned r = atomic_load_explicit(&tf_r, memory_order_relaxed);
		unsigned w = atomic_load_explicit(&tf_w, memory_order_acquire);
		if (r != w) {
			tf_auftrag *a = &tf_ring[r % TF_N];
			if (atomic_load_explicit(&tfh_mess, memory_order_relaxed)) {   /* only take the time while measuring */
				uint64_t t0 = tf_jetzt();
				gli_Rasterize_in(a->v, a->n, a->dzdx, a->zlut, a->breite, (u16 *)(pow2_rdram_rdp + a->adr),
				                 a->ulx, a->uly, a->lrx, a->lry);
				atomic_store_explicit(&tfh_ns,
				                      atomic_load_explicit(&tfh_ns, memory_order_relaxed) + (tf_jetzt() - t0),
				                      memory_order_relaxed);
			} else
				gli_Rasterize_in(a->v, a->n, a->dzdx, a->zlut, a->breite, (u16 *)(pow2_rdram_rdp + a->adr),
				                 a->ulx, a->uly, a->lrx, a->lry);
			atomic_store_explicit(&tf_r, r + 1, memory_order_release);
			continue;
		}
		{
			int i;
			for (i = 0; i < 4000 && atomic_load_explicit(&tf_w, memory_order_relaxed) == r; i++)
#if defined(__aarch64__)
				__asm__ volatile("yield");
#else
#endif
		}
		if (atomic_load_explicit(&tf_w, memory_order_acquire) != r)
			continue;
		atomic_store(&tf_schlaf, 1);
		if (atomic_load(&tf_w) == r)
			syscall(SYS_futex, (uint32_t *)&tf_w, FUTEX_WAIT_PRIVATE, r, NULL, NULL, 0);
		atomic_store(&tf_schlaf, 0);
	}
	return NULL;
}

/* Wait until the thread has finished everything. Also called from the signal handler, so only
 * atomics, futex and sched_yield. */
static void tf_leeren(void)
{
	while (atomic_load_explicit(&tf_r, memory_order_acquire) != atomic_load_explicit(&tf_w, memory_order_relaxed)) {
		if (atomic_load(&tf_schlaf))
			tf_wecken();
		sched_yield();
	}
}

static void tf_alles_frei(void)
{
	int i;
	for (i = 0; i < tf_nb; i++)
		mprotect(pow2_rdram_cpu + tf_lo[i], tf_hi[i] - tf_lo[i], PROT_READ | PROT_WRITE);
	tf_nb = 0;
	atomic_fetch_add(&tf_frei_gen, 1u);
}
/* drain and unprotect, takes tf_lk */
static void tf_leer_frei_lk(void)
{
	tf_lk_an();
	tf_leeren();
	tf_alles_frei();
	tf_lk_ab();
}

/* Called by the main thread before every asynchronous GL list, after that only the GL thread
 * touches the depth. */
void pow2_tf_freigeben(void)
{
	if (tf_an != 1 || tf_async == 1)
		return;
	tf_leer_frei_lk();
}
/* wake the depth thread at the end of a GL list, if jobs are still waiting */
void pow2_tf_schub(void)
{
	if (tf_an != 1 || tf_async != 1) return;
	if (atomic_load(&tf_schlaf) && atomic_load(&tf_w) != atomic_load(&tf_r) &&
	    atomic_exchange(&tf_schlaf, 0)) {
		tf_wecken();
	}
}


/* Decides if the GL thread uses the depth thread. It measures only in the GL thread with tf_async 0
 * and switches only in the main thread between two lists. */
static int tfa_modus = -1, tfa_schwelle = 8;   /* limit in percent */
/* written by the GL thread, read by the main thread while the GL thread is idle */
static unsigned long long tfa_raster_us;
static unsigned long long tfa_liste_us;   /* time of the last asynchronous list */
/* With the depth thread GLideN64 uses the protected CPU view and can run into the protection
 * itself. If this happens too often, switch it off and wait 30 s, doubled each time, before
 * trying again. */
static unsigned tfe_n; static unsigned long long tfe_t0, tfe_f0, tfe_bis;
static unsigned long long tfa_us(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (unsigned long long)t.tv_sec * 1000000ull + t.tv_nsec / 1000;
}
unsigned long long pow2_tfa_anfang(void)
{
	extern int pow2_glf_im_faden(void);
	return (tfa_modus == 1 && tf_an == 1 && tf_async == 0 && pow2_glf_im_faden()) ? tfa_us() : 0ull;
}
void pow2_tfa_ende(unsigned long long t0) { if (t0) tfa_raster_us += tfa_us() - t0; }
void pow2_tfa_vor_liste(void)
{
	extern unsigned long long pow2_glf_faden_ges;
	static unsigned long long t_ab, f_ab;
	unsigned long long t;
	if (tfa_modus < 0) tfa_modus = 1;
	if (tfa_modus != 1 || tf_an != 1) return;
	t = tfa_us(); tfa_liste_us = t;
	if (!t_ab) {
		tf_async = 0;
		t_ab = t;
		f_ab = pow2_glf_faden_ges;
		tfa_raster_us = 0;
		return;
	} /* measure first */
	if (tf_async == 1) {
		if (t - tfe_t0 >= 2000000ull) {
			unsigned long long fg = atomic_load_explicit(&tf_fehler_ges, memory_order_relaxed);
			unsigned rate = (unsigned)((fg - tfe_f0) * 1000000ull / (t - tfe_t0));
			if (rate > 100u) {
				unsigned sh = tfe_n < 5 ? tfe_n : 5;
				tfe_bis = t + (30000000ull << sh); tfe_n++;
				atomic_store(&tfh_mess, 0);
				/* pow2_tf_freigeben drains the ring right after this */
				tf_async = 0;
				t_ab = t;
				f_ab = pow2_glf_faden_ges;
				tfa_raster_us = 0;
				return;
			}
			tfe_t0 = t; tfe_f0 = fg;
		}
		static unsigned long long tfh_ab, tfh_f;
		/* measure in the depth thread instead of switching */
			if (!atomic_load(&tfh_mess)) {
				if (t - t_ab < 30000000ull) return;
			    atomic_store(&tfh_ns, 0ull);
			    tfh_ab = t;
			    tfh_f = pow2_glf_faden_ges;
			    atomic_store(&tfh_mess, 1);
			    return;
			}
			if (t - tfh_ab < 2000000ull) return;
			atomic_store(&tfh_mess, 0);
			{
				unsigned long long rz = atomic_load(&tfh_ns) / 1000ull, fd = pow2_glf_faden_ges - tfh_f;
				/* the raster time is part of the thread time */
				unsigned r = (fd + rz) ? (unsigned)(100ull * rz / (fd + rz)) : 0u;
				int bleibt = (fd + rz >= 200000ull && r >= (unsigned)tfa_schwelle);
				if (bleibt) { t_ab = t; return; }
			}
			/* below the limit, measure directly and decide */
		/* measure again, pow2_tf_freigeben drains the ring right after this */
		    tf_async = 0;
		    t_ab = t;
		    f_ab = pow2_glf_faden_ges;
		    tfa_raster_us = 0;
		    return;
	}
	/* switched back while measuring */
	if (atomic_load_explicit(&tfh_mess, memory_order_relaxed)) atomic_store(&tfh_mess, 0);
	if (t - t_ab < 2000000ull) return;
	{
		unsigned long long fd = pow2_glf_faden_ges - f_ab;
		unsigned r = fd ? (unsigned)(100ull * tfa_raster_us / fd) : 0u;
		/* lock time */
		if (fd >= 200000ull && r >= (unsigned)tfa_schwelle && tf_pause == 0 && (t >= tfe_bis)) {
			/* not during a pause */
			tf_async = 1;
			tfe_t0 = t;
			tfe_f0 = atomic_load_explicit(&tf_fehler_ges, memory_order_relaxed);
		}
		t_ab = t;
		f_ab = pow2_glf_faden_ges;
		tfa_raster_us = 0;
	}
}

/* Does the game read the depth or only clear it? The type comes from ESR (bit 6 is WnR), the source
 * from the PC. 0 = compiled code reads, 1 = compiled code writes, 2 = C code reads, 3 = C code
 * writes, 4 = unknown. */
extern int pow2_pc_im_jit(uintptr_t pc) __attribute__((weak));
void pow2_tf_bericht(void);
/* 1 = the depth was read, so it has to be calculated from now on. Reset when the game is closed. */
static atomic_int tfb_noetig;
/* Not counted as a read: the backup copy made here (source range during the memcpy) and bytes next to the
 * depth buffer on the same page. */
volatile u32 pow2_tf_eigen_lo, pow2_tf_eigen_hi;
/* exact ranges of the last 4 buffers; ignored reads: [0] copy, [1] neighbor */
static volatile uint32_t tfb_glo[4], tfb_ghi[4]; static unsigned tfb_gn;
void pow2_tf_bericht(void);
static int tfb_echt(int art, uint32_t off)
{
	int i;
	if (art == 1 || art == 3) return 0;
	if (art == 2 && off >= pow2_tf_eigen_lo && off < pow2_tf_eigen_hi) { return 0; }
	for (i = 0; i < 4; i++) if (off >= tfb_glo[i] && off < tfb_ghi[i]) return 1;
	return 0;
}
static int tf_zugriffsart(void *uc)
{
	const ucontext_t *u = (const ucontext_t *)uc;
	const uint8_t *q = (const uint8_t *)u->uc_mcontext.__reserved, *e = q + sizeof(u->uc_mcontext.__reserved);
	int jit = pow2_pc_im_jit && pow2_pc_im_jit((uintptr_t)u->uc_mcontext.pc);
	while (q + 16 <= e) {
		uint32_t magic, len;
		memcpy(&magic, q, 4); memcpy(&len, q + 4, 4);
		if (magic == 0x45535201u) {
			uint64_t esr;
			memcpy(&esr, q + 8, 8);
			return (jit ? 0 : 2) + (int)((esr >> 6) & 1);
		}
		if (magic == 0 || len < 16) break;
		q += len;
	}
	return 4;
}

extern int pow2_ew_treffer(uint8_t *a);   /* GlFaden.c */
extern void pow2_ew_puffer(uint32_t lo, uint32_t hi);
int pow2_tf_besitzt(uint32_t off)
{
	int i, n = tf_nb;
	for (i = 0; i < n; i++)
		if (off >= tf_lo[i] && off < tf_hi[i])
			return 1;
	return 0;
}
extern unsigned long long pow2_sig_z[2][16]; extern int pow2_glf_im_faden(void);
#define TFZ(i) __atomic_fetch_add(&pow2_sig_z[pow2_glf_im_faden() ? 1 : 0][i], 1ull, __ATOMIC_RELAXED)
static void tf_waechter(int sig, siginfo_t *si, void *uc)
{
	uint8_t *a = (uint8_t *)si->si_addr;
	TFZ(12);
	if (pow2_rdram_cpu && a >= pow2_rdram_cpu && a < pow2_rdram_cpu + TF_LEN) {
		uint32_t off = (uint32_t)(a - pow2_rdram_cpu);
		int i;
		tf_lk_an();
		for (i = 0; i < tf_nb; i++)
			if (off >= tf_lo[i] && off < tf_hi[i]) {
				tf_leeren();
				{
					extern void pow2_ew_sichern(uint32_t lo, uint32_t hi, uint32_t off);
					int j;
					for (j = 0; j < tf_nb; j++)
						pow2_ew_sichern(tf_lo[j], tf_hi[j], j == i ? off : tf_lo[j]);
				}
				tf_alles_frei();
				tf_lk_ab();
				{ int art = tf_zugriffsart(uc);
				  if (!atomic_load(&tfb_noetig) && tfb_echt(art, off)) { atomic_store(&tfb_noetig, 1); } }
				TFZ(13);
				tf_fehler++;
				atomic_fetch_add_explicit(&tf_fehler_ges, 1ull, memory_order_relaxed);
				return;
			}
		tf_lk_ab();
		if (pow2_ew_treffer(a)) { TFZ(7); return; }   /* before the retry, or the page would be freed without a copy */
		/* With two threads the page may have been freed between the fault and the handler, so try
		 * again. More than 16 times in a row at the same address is a real error, pass it on. */
		if (tf_async == 1) {   /* counted per thread, or two threads would reset each other's counter */
			static _Atomic uintptr_t m_a[16]; static atomic_int m_n[16];
			const uintptr_t ps_ = (uintptr_t)pthread_self();
			const unsigned s_ = (unsigned)((ps_ >> 12) ^ (ps_ >> 20) ^ (ps_ >> 28)) & 15u;
			if (atomic_exchange(&m_a[s_], (uintptr_t)a) != (uintptr_t)a) atomic_store(&m_n[s_], 0);
			if (atomic_fetch_add(&m_n[s_], 1) < 16) { TFZ(14); return; }
		}
		/* The page is in RDRAM but not in any list of protected ranges. Unprotect just this page
		 * and try again. */
		{
			extern int pow2_sw_besitzt(uint32_t)
			    __attribute__((weak)); /* belongs to the write guard, pass it on below */
			if (!(pow2_sw_besitzt && pow2_sw_besitzt(off))) {
				mprotect(pow2_rdram_cpu + (off & ~4095u), 4096, PROT_READ | PROT_WRITE);
				TFZ(15);
				atomic_fetch_add(&tf_waisen, 1u);
				return;
			}
		}
	}
	/* not a page watched here, call the previous handler */
	if ((tf_alt.sa_flags & SA_SIGINFO) && tf_alt.sa_sigaction) { tf_alt.sa_sigaction(sig, si, uc); return; }
	if (tf_alt.sa_handler == SIG_IGN) return;
	sigaction(SIGSEGV, &tf_alt, NULL);      /* let it fault again with the old handler */
}

static int tf_start(void)
{
	struct sigaction sa;
	/* With the graphics thread, pow2_tf_freigeben() empties the ring before every asynchronous list
	 * and gli_Rasterize runs directly in the GL thread. Synchronous lists still use the depth
	 * thread. */
	{
	  { tf_async = 0;
	    } }
	/* GLideN64 normally gets the RDP view. With the depth thread it has to use the CPU view, so its
	 * own accesses (fills, textures from depth, copies) go through the handler as well. Only the
	 * thread writes through the RDP view. */
	if (!pow2_rdram_cpu || !pow2_rdram_rdp || (RDRAM != pow2_rdram_cpu && RDRAM != pow2_rdram_rdp)) {
		return 0;
	}
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = tf_waechter;
	sa.sa_flags = SA_SIGINFO | SA_NODEFER;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGSEGV, &sa, &tf_alt);
	if (pthread_create(&tf_faden, NULL, tf_lauf, NULL) != 0) {
		sigaction(SIGSEGV, &tf_alt, NULL);
		return 0;
	}
	pthread_setname_np(tf_faden, "tieffaden");
	return 1;
}

/* protect [lo,hi) in the CPU view, before the job is queued */
static void tf_sperre(uint32_t lo, uint32_t hi)
{
	int i;
	lo &= ~4095u;
	hi = (hi + 4095u) & ~4095u;
	if (hi > TF_LEN) hi = TF_LEN;
	if (hi <= lo) return;
	/* The caller holds tf_lk while protecting and queueing, otherwise the handler could unprotect
	 * everything in between. */
	for (i = 0; i < tf_nb; i++)
		if (lo >= tf_lo[i] && hi <= tf_hi[i])
			return;
	if (tf_nb == TF_BEREICHE) {      /* full, drain it and start over */
		tf_leeren();
		tf_alles_frei();
	}
	tf_lo[tf_nb] = lo; tf_hi[tf_nb] = hi;
	tf_nb++;                         /* add it first, then protect, so the handler can find every page */
	pow2_ew_puffer(lo, hi);
	mprotect(pow2_rdram_cpu + lo, hi - lo, PROT_NONE);
	tf_sperren++;
}

int pow2_tf_rasterize(vertexi * vtx, int vertices, int dzdx, const u16 * zLUT, u32 depthBufferWidth)
{
	unsigned w;
	tf_auftrag *a;
	uint32_t adr, lo, hi;
	int yo, yu;
	if (tf_an < 0)
		tf_an = tf_start();
	if (!tf_an)
		return 0;
	/* asynchronous list, rasterize directly (the ring is empty) */
	{ extern int pow2_glf_im_faden(void); if (pow2_glf_im_faden() && tf_async != 1) return 0; }
	/* the fallback rasterizes in the main thread with the same statics, so drain the ring first */
	if (vertices < 3 || vertices > 12) {
		tf_leeren();
		return 0;
	}
	if (tf_pause > 0)   /* synchronous, everything is drained and unprotected */
		return 0;
	if (RDRAM != pow2_rdram_cpu) {   /* back to the protected view after a new game */
		tf_leeren();
		RDRAM = pow2_rdram_cpu;
	}
	adr = gDP.depthImageAddress & 0xffffffu;
	/* rows the rasterizer can touch: y in [uly, lry) */
	yo = (int)gDP.scissor.uly; if (yo < 0) yo = 0;
	yu = (int)gDP.scissor.lry + 1; if (yu < yo) yu = yo;
	lo = adr + (uint32_t)yo * depthBufferWidth * 2u;
	hi = adr + (uint32_t)yu * depthBufferWidth * 2u + 4u;
	{   /* gli_Rasterize_in writes up to x < lrx in the last row, that can be beyond hi if lrx > 2 * width */
		int ly = (int)gDP.scissor.lry, lx = (int)gDP.scissor.lrx;
		if (ly > 0 && lx > 0) {
			uint32_t ende = adr + ((uint32_t)(ly - 1) * depthBufferWidth + (uint32_t)lx) * 2u + 4u;
			if (ende > hi) hi = ende;
		}
	}
	/* the depth buffer may end exactly at 8 MB (Rogue Squadron), so cut the range instead of
	 * refusing it */
	if (hi > TF_LEN)
		hi = TF_LEN;
	if (lo >= hi) {   /* same as above, never rasterize at the same time as the thread */
		tf_leeren();
		return 0;
	}
	/* wait for a free slot before protecting (there is only one producer) */
	w = atomic_load_explicit(&tf_w, memory_order_relaxed);
	if (w - atomic_load_explicit(&tf_r, memory_order_acquire) >= TF_N) {
		tf_voll++;
		while (w - atomic_load_explicit(&tf_r, memory_order_acquire) >= TF_N) {
			if (atomic_load(&tf_schlaf))
				tf_wecken();
			sched_yield();
		}
	}
	tf_lk_an();                      /* protect and queue in one step */
	tf_sperre(lo, hi);
	a = &tf_ring[w % TF_N];
	memcpy(a->v, vtx, (size_t)vertices * sizeof(vertexi));
	a->n = vertices;
	a->dzdx = dzdx;
	a->zlut = zLUT;
	a->breite = depthBufferWidth;
	a->adr = adr;
	a->ulx = gDP.scissor.ulx;
	a->uly = gDP.scissor.uly;
	a->lrx = gDP.scissor.lrx;
	a->lry = gDP.scissor.lry;
	atomic_store(&tf_w, w + 1);      /* seq_cst because of tf_schlaf in the thread */
	tf_lk_ab();
	/* Whoever wakes the thread also clears the flag, so there is only one wakeup per sleep.
	 * futex_wait compares tf_w, so no job is missed. */
	if (atomic_load(&tf_schlaf) &&
	    (w + 1u) - atomic_load_explicit(&tf_r, memory_order_relaxed) >= 32u &&
	    atomic_exchange(&tf_schlaf, 0)) {
		tf_wecken();
	}
	tf_auftraege++;
	return 1;
}

/* Nothing is rasterized until someone reads the depth, the range is only protected. Returns 1 if it
 * has to be calculated. From the first read on this is always 1, that one frame still sees the
 * clear value. */
int pow2_tf_bedarf(u32 breite)
{
	uint32_t adr, lo, hi; int yo, yu, ly, lx;
	if (atomic_load_explicit(&tfb_noetig, memory_order_relaxed))
		return 1;
	if (tf_an < 0)
		tf_an = tf_start();
	if (tf_an != 1)
		return 1;
	adr = gDP.depthImageAddress & 0xffffffu;
	yo = (int)gDP.scissor.uly; if (yo < 0) yo = 0;
	yu = (int)gDP.scissor.lry + 1; if (yu < yo) yu = yo;
	lo = adr + (uint32_t)yo * breite * 2u;
	hi = adr + (uint32_t)yu * breite * 2u + 4u;
	ly = (int)gDP.scissor.lry; lx = (int)gDP.scissor.lrx;
	if (ly > 0 && lx > 0) {
		uint32_t ende = adr + ((uint32_t)(ly - 1) * breite + (uint32_t)lx) * 2u + 4u;
		if (ende > hi)
			hi = ende;
	}
	if (hi > TF_LEN) hi = TF_LEN;
	if (lo >= hi)
		return 1;
	/* GLideN64 has to read through the protected view too, or its reads wouldn't be noticed */
	if (RDRAM != pow2_rdram_cpu)
		RDRAM = pow2_rdram_cpu;
	tf_lk_an();
	{   /* remember the exact range, the largest per buffer */
		int i, f = -1; uint32_t genau;
		const int zeilen = gDP.scissor.lry > (f32)ly ? ly + 1 : ly;   /* the lower scissor edge is exclusive */
		genau = adr + (zeilen > 0 ? (uint32_t)zeilen : 0u) * breite * 2u;
		if (genau > TF_LEN) genau = TF_LEN;
		for (i = 0; i < 4; i++) if (tfb_ghi[i] && tfb_glo[i] == adr) { f = i; break; }
		if (f < 0) {
			f = (int)(tfb_gn++ & 3u);
			tfb_ghi[f] = 0;
			tfb_glo[f] = adr;
		}
		if (genau > tfb_ghi[f]) tfb_ghi[f] = genau;
	}
	tf_sperre(lo, hi);
	tf_lk_ab();
	return 0;
}

/* 1 = a job would go into the ring now (same conditions as in pow2_tf_rasterize), 0 = the caller
 * rasterizes each triangle at once */
int pow2_tf_stapel_bereit(void)
{
	extern int pow2_glf_im_faden(void);
	if (tf_an < 0)
		tf_an = tf_start();
	if (tf_an != 1 || tf_pause > 0)
		return 0;
	if (pow2_glf_im_faden() && tf_async != 1)
		return 0;
	return 1;
}

/* Queue all triangles of one gli_renderTriangles call at once. Scissor, address, zLUT and width are
 * the same for all of them, so they are checked only once. Returns 0 if the caller has to rasterize
 * them itself, in the same order. */
int pow2_tf_stapel(const pow2_tf_stueck * s, int k, const u16 * zLUT, u32 depthBufferWidth)
{
	unsigned w;
	uint32_t adr, lo, hi;
	int yo, yu, i;
	if (k <= 0) return 1;
	if (tf_an < 0)
		tf_an = tf_start();
	if (!tf_an)
		return 0;
	{ extern int pow2_glf_im_faden(void); if (pow2_glf_im_faden() && tf_async != 1) return 0; }
	if (k > (int)POW2_TF_STAPEL_MAX) {   /* can't happen, the caller flushes at 64 */
		tf_leeren();
		return 0;
	}
	for (i = 0; i < k; i++)   /* 3..12 like for single triangles */
		if (s[i].n < 3 || s[i].n > 12) {
			tf_leeren();
			return 0;
		}
	if (tf_pause > 0)
		return 0;
	if (RDRAM != pow2_rdram_cpu) {
		tf_leeren();
		RDRAM = pow2_rdram_cpu;
	}
	adr = gDP.depthImageAddress & 0xffffffu;
	yo = (int)gDP.scissor.uly; if (yo < 0) yo = 0;
	yu = (int)gDP.scissor.lry + 1; if (yu < yo) yu = yo;
	lo = adr + (uint32_t)yo * depthBufferWidth * 2u;
	hi = adr + (uint32_t)yu * depthBufferWidth * 2u + 4u;
	{
		int ly = (int)gDP.scissor.lry, lx = (int)gDP.scissor.lrx;
		if (ly > 0 && lx > 0) {
			uint32_t ende = adr + ((uint32_t)(ly - 1) * depthBufferWidth + (uint32_t)lx) * 2u + 4u;
			if (ende > hi) hi = ende;
		}
	}
	if (hi > TF_LEN)
		hi = TF_LEN;
	if (lo >= hi) {
		tf_leeren();
		return 0;
	}
	w = atomic_load_explicit(&tf_w, memory_order_relaxed);   /* wait for k free slots before protecting */
	if (w + (unsigned)k - atomic_load_explicit(&tf_r, memory_order_acquire) > TF_N) {
		tf_voll++;
		while (w + (unsigned)k - atomic_load_explicit(&tf_r, memory_order_acquire) > TF_N) {
			if (atomic_load(&tf_schlaf))
				tf_wecken();
			sched_yield();
		}
	}
	tf_lk_an();                      /* protect and queue in one step */
	tf_sperre(lo, hi);
	for (i = 0; i < k; i++) {
		tf_auftrag *a = &tf_ring[(w + (unsigned)i) % TF_N];
		memcpy(a->v, s[i].v, (size_t)s[i].n * sizeof(vertexi));
		a->n = s[i].n;
		a->dzdx = s[i].dzdx;
		a->zlut = zLUT;
		a->breite = depthBufferWidth;
		a->adr = adr;
		a->ulx = gDP.scissor.ulx;
		a->uly = gDP.scissor.uly;
		a->lrx = gDP.scissor.lrx;
		a->lry = gDP.scissor.lry;
	}
	atomic_store(&tf_w, w + (unsigned)k);   /* seq_cst because of tf_schlaf in the thread */
	tf_lk_ab();
	if (atomic_load(&tf_schlaf) &&
	    (w + (unsigned)k) - atomic_load_explicit(&tf_r, memory_order_relaxed) >= 32u &&
	    atomic_exchange(&tf_schlaf, 0)) {
		tf_wecken();
	}
	tf_auftraege += (unsigned)k;
	return 1;
}

void pow2_tf_summe(unsigned vi)
{
	/* once per VI, wake the thread for waiting jobs */
	if (tf_an == 1 && atomic_load(&tf_schlaf) &&
	    atomic_load_explicit(&tf_r, memory_order_relaxed) != atomic_load_explicit(&tf_w, memory_order_relaxed) &&
	    atomic_exchange(&tf_schlaf, 0)) {
		tf_wecken();
	}
	return;
}

/* once per window: decide about the thread and reset the counters */
void pow2_tf_bericht(void)
{
	if (tf_an != 1)
		return;
	/* no more asynchronous lists, back to direct */
	if (tfa_modus == 1 && tf_async == 1 && tfa_us() - tfa_liste_us > 35000000ull) {
		tf_async = 0; tf_leer_frei_lk();
	}
	if (tf_pause > 0) {
		tf_pause--;
	/* no pause while the GL thread is the producer, there would be two writers */
	} else if (tf_async == 0 && tf_fehler > 300u) {
		tf_leer_frei_lk();
		tf_pause = tf_pause_len;
		if (tf_pause_len < 8)
			tf_pause_len *= 2;
	} else if (tf_auftraege > 0) {
		tf_pause_len = 1;               /* worked without many accesses, short pauses again */
	}
	tf_auftraege = tf_sperren = tf_fehler = tf_voll = 0;
}

/* before the game is closed: finish and unprotect everything */
void pow2_tf_ende(void)
{
	atomic_store(&tfb_noetig, 0);   /* the next game starts without it again */
	{
		int i;
		for (i = 0; i < 4; i++)
			tfb_glo[i] = tfb_ghi[i] = 0;
		tfb_gn = 0;
	}
	if (tf_an != 1)
		return;
	tf_leer_frei_lk();
}
