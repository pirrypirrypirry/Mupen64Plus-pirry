/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - fb.c                                                    *
 *   Mupen64Plus homepage: https://mupen64plus.org/                        *
 *   Copyright (C) 2014 Bobby Smiles                                       *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.          *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#include "fb.h"

#include "api/m64p_types.h"
#include "api/callbacks.h"
#include "device/memory/memory.h"
#include "device/r4300/r4300_core.h"
#include "device/rdram/rdram.h"
#include "osal/preproc.h"
#include "plugin/plugin.h"

#include <string.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sched.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <time.h>

/* FBInfo doesn't work with the dynarec, it reads RDRAM directly. So after every graphics task the
 * pages of the color buffers are protected in the CPU view of RDRAM. When compiled code reads
 * there, GLideN64 copies the buffer to RDRAM first. All other accesses only unprotect the page. */
extern uint8_t *pow2_rdram_cpu, *pow2_rdram_rdp;
extern int pow2_pc_im_jit(uintptr_t pc) __attribute__((weak));
extern void gli_fb_fill_info(void *_pinfo, uint32_t _size) __attribute__((weak));
extern void gli_fb_copy_to_rdram(uint32_t _address, _Bool _sync) __attribute__((weak));
extern int gli_c2r_drain_fuer(uint32_t _address) __attribute__((weak));
extern int pow2_fb_ungeholt(uint32_t _addr) __attribute__((weak));
typedef struct { uint32_t addr, size, width, height; } sw_eintrag;
#define SW_MAX 6
/* Start page, end page and list number are packed into one value, so they always change together
 * (lo | hi << 16 | number << 32). With separate fields two threads could end up calling mprotect
 * with a negative size. sw_umbau is odd while sw_sperren writes the list. */
static uint64_t sw_p[SW_MAX];
static unsigned sw_umbau, sw_spaet;
static unsigned long long sw_z_riss;
#define SWP(nr, lo, hi) (((uint64_t)(nr) << 32) | ((uint64_t)((hi) >> 12) << 16) | ((lo) >> 12))
#define SWP_LO(p) ((uint32_t)((p) & 0xffffu) << 12)
#define SWP_HI(p) ((uint32_t)(((p) >> 16) & 0xffffu) << 12)
static uint64_t sw_lad(int i) { return __atomic_load_n(&sw_p[i], __ATOMIC_ACQUIRE); }
/* remove an entry (rand 0) or shorten it by the page s (rand 1), unless it belongs to a newer list
 * by now */
static void sw_aendern(int i, uint64_t p, uint32_t s, int rand)
{
	uint64_t q = sw_lad(i), neu;
	for (;;) {
		/* the pages are open but the entry is new, protect everything again next time */
		if ((q >> 32) != (p >> 32)) { __atomic_fetch_add(&sw_spaet, 1u, __ATOMIC_RELEASE); return; }
		if (!(uint32_t)q) { if (rand) __atomic_fetch_add(&sw_z_riss, 1ull, __ATOMIC_RELAXED); return; }
		neu = q & ~0xffffffffull;
		if (rand) {
			uint32_t lo = SWP_LO(q), hi = SWP_HI(q);
			if (s == lo)
				lo += 4096u;
			else if (s + 4096u == hi)
				hi -= 4096u;
			else
				return;
			if (hi > lo) neu = SWP(q >> 32, lo, hi);
		}
		if (__atomic_compare_exchange_n(&sw_p[i], &q, neu, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
	}
}
static uint32_t sw_fb[SW_MAX], sw_by[SW_MAX];   /* sw_by: real size of the buffer in bytes */
/* Whole 4 KB pages are protected, but the buffer doesn't always fill the first and last one. Bit 1:
 * don't wait for reads outside of the buffer. Bit 2: only wait for the latest copy of this buffer. */
static int sw_genau = -1;
static unsigned long long sw_z_rand;
/* calls, copies waited for without need, those not finished yet */
extern int pow2_drain_nur __attribute__((weak));
/* does another active entry share pages with [lo,hi)? */
static int sw_geteilt(int i, int n, uint32_t lo, uint32_t hi)
{
	int j;
	for (j = 0; j < n; j++)
		if (j != i) {
			const uint64_t p = sw_lad(j);
			if (SWP_LO(p) < hi && lo < SWP_HI(p))
				return 1;
		}
	return 0;
}
/* off is in the last page of i, but belongs to the buffer of a later entry */
static int sw_gehoert_spaeter(int i, int n, uint32_t off)
{
	int j; uint32_t a = sw_fb[i] & 0x7fffffu;
	if (off >= a && off < a + sw_by[i]) return 0;
	for (j = i + 1; j < n; j++) {
		const uint64_t p = sw_lad(j);
		a = sw_fb[j] & 0x7fffffu;
		if (off >= SWP_LO(p) && off < SWP_HI(p) && off >= a && off < a + sw_by[j])
			return 1;
	}
	return 0;
}
static volatile int sw_n;
static int sw_an = -1;
static pid_t sw_emu;
/* Don't unprotect before the task, GLideN64 uses the RDP view. After the task only change the
 * difference: free old entries that are gone and protect the new ones. If the handler freed
 * something in the meantime, protect everything again. */
static unsigned sw_frei_gen;
static unsigned long long sw_z_gespart;
static struct sigaction sw_alt;
/* entries and exits of the SIGSEGV handler, and the last address */
unsigned long long pow2_sig_z[2][16];
unsigned long long
    pow2_sw_lesetreffer; /* the game reads a protected page (GlFaden.c turns the graphics thread off) */
static unsigned long long sw_z_sperr, sw_z_seiten, sw_z_frei, sw_z_kopie, sw_z_kopie_us, sw_z_kopie_max,
    sw_z_drain, sw_z_schon;
struct sw_ctx { uint32_t magic, size; };
static int sw_schreiben(void *ucv)   /* aarch64: ESR from the signal context, WnR is bit 6, -1 = unknown */
{
#if defined(__aarch64__)
	ucontext_t *uc = (ucontext_t *)ucv;
	unsigned char *p = (unsigned char *)uc->uc_mcontext.__reserved, *e = p + sizeof(uc->uc_mcontext.__reserved);
	while (p + sizeof(struct sw_ctx) <= e) {
		struct sw_ctx *h = (struct sw_ctx *)p;
		if (!h->magic || !h->size) break;
		if (h->magic == 0x45535201u) {
			uint64_t esr;
			memcpy(&esr, p + 8, 8);
			return (int)((esr >> 6) & 1);
		}
		p += h->size;
	}
#endif
	(void)ucv; return -1;
}
static uintptr_t sw_pc(void *ucv)
{
#if defined(__aarch64__)
	return (uintptr_t)((ucontext_t *)ucv)->uc_mcontext.pc;
#else
	(void)ucv; return 0;
#endif
}
extern int pow2_ew_treffer(uint8_t *a) __attribute__((weak));   /* GlFaden.c */
extern void pow2_ew_sichern(uint32_t lo, uint32_t hi, uint32_t off) __attribute__((weak));
extern void pow2_ew_puffer(uint32_t lo, uint32_t hi) __attribute__((weak));
#define SIGZ(i) ((void)0)
static void sw_handler(int sig, siginfo_t *si, void *uc)
{
	uint8_t *a = (uint8_t *)si->si_addr;
	if (pow2_rdram_cpu && a >= pow2_rdram_cpu && a < pow2_rdram_cpu + 0x800000) {
		uint32_t off = (uint32_t)(a - pow2_rdram_cpu);
		const unsigned u = __atomic_load_n(&sw_umbau, __ATOMIC_ACQUIRE);
		int i, n = sw_n;
		/* the list is being changed, try again */
		if (u & 1u) {
			const struct timespec w = {0, 20000};
			SIGZ(1);
			nanosleep(&w, NULL);
			return;
		}
		for (i = 0; i < n; i++) {
			const uint64_t p = sw_lad(i); const uint32_t el = SWP_LO(p), eh = SWP_HI(p);
			if (off >= el && off < eh) {
				int w = sw_schreiben(uc);
				if (sw_genau > 0 && sw_gehoert_spaeter(i, n, off)) { SIGZ(6); continue; }
				const int geteilt = sw_geteilt(i, n, el, eh);
				const uint32_t fbi = sw_fb[i], byi = sw_by[i], ga = fbi & 0x7fffffu, ge = ga + byi;
				__atomic_thread_fence(__ATOMIC_ACQUIRE);
				/* the list has changed while reading, try again */
				if (__atomic_load_n(&sw_umbau, __ATOMIC_RELAXED) != u) { SIGZ(2); return; }
				if (&pow2_drain_nur)
					pow2_drain_nur = (sw_genau & 2) && !geteilt;     /* shared pages: wait for all copies */
				if (pow2_ew_sichern) pow2_ew_sichern(el, eh, off);   /* before every unprotect */
				/* used again below */
				const int lesen = (w == 0 && pow2_pc_im_jit && pow2_pc_im_jit(sw_pc(uc)) &&
				                   (pid_t)syscall(SYS_gettid) == sw_emu);
				if (lesen) {
					if (off < ga || off >= ge) {
						sw_z_rand++;
						if ((sw_genau & 1) && eh - el > 4096u) {
							const uint32_t s = off & ~4095u;
							if ((s == el || s + 4096u == eh) && !sw_geteilt(i, n, s, s + 4096u)) {
								mprotect(pow2_rdram_cpu + s, 4096, PROT_READ | PROT_WRITE);
								__atomic_fetch_add(&sw_frei_gen, 1u, __ATOMIC_RELEASE);
								sw_aendern(i, p, s, 1);
								return;
							}
						}
					}
				}
				mprotect(pow2_rdram_cpu + el, eh - el, PROT_READ | PROT_WRITE);
				__atomic_fetch_add(&sw_frei_gen, 1u,
				                   __ATOMIC_RELEASE);  /* tells sw_sperren that something was freed */
				if (lesen && gli_fb_copy_to_rdram) {   /* same condition as lesen */
					struct timespec t0, t1; unsigned long long us;
					__atomic_fetch_add(&pow2_sw_lesetreffer, 1ull, __ATOMIC_RELAXED);
					{ extern void pow2_glf_warte(void) __attribute__((weak)); if (pow2_glf_warte) pow2_glf_warte(); }
					clock_gettime(CLOCK_MONOTONIC, &t0);
					/* copy pending: wait for it. Already done: nothing to do. Never started: copy
					 * now. */
					if (sw_an >= 2 && gli_c2r_drain_fuer && pow2_fb_ungeholt) {
						if (gli_c2r_drain_fuer(fbi)) sw_z_drain++;
						/* mode 3 never starts a new copy */
						else if (sw_an == 2 && pow2_fb_ungeholt(fbi)) gli_fb_copy_to_rdram(fbi, 1);
						else {
							sw_z_schon++;
							sw_aendern(i, p, 0, 0);
							return;
						}
					} else
					gli_fb_copy_to_rdram(fbi, 1);
					clock_gettime(CLOCK_MONOTONIC, &t1);
					us = (unsigned long long)((t1.tv_sec - t0.tv_sec) * 1000000LL + (t1.tv_nsec - t0.tv_nsec) / 1000);
					sw_z_kopie++;
					sw_z_kopie_us += us;
					if (us > sw_z_kopie_max)
						sw_z_kopie_max = us;
				} else {
					sw_z_frei++;
				}
				sw_aendern(i, p, 0, 0);   /* done until it is protected again */
				return;
			}
		}
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&sw_umbau, __ATOMIC_RELAXED) != u) { SIGZ(3); return; }
	}
	if (pow2_ew_treffer && pow2_ew_treffer(a)) { SIGZ(4); return; }
	if ((sw_alt.sa_flags & SA_SIGINFO) && sw_alt.sa_sigaction) {
		SIGZ(5);
		sw_alt.sa_sigaction(sig, si, uc);
		return;
	}
	if (sw_alt.sa_handler == SIG_IGN) return;
	sigaction(SIGSEGV, &sw_alt, NULL);
}
int pow2_swpar_stufe(void)   /* 0 = off, 1 = protect in advance, 2 = also update in the GL thread */
{
	return 3;
}
static void sw_sperren(void);
/* called by the GL thread at the end of a task. Don't call sw_bereit() here, it would store the
 * wrong thread id. */
void pow2_sw_nachziehen(void)
{
	if (sw_an > 0) { sw_sperren(); }
}
/* does the write guard own this RDRAM page? */
int pow2_sw_besitzt(uint32_t off)
{
	for (;;) {
		const unsigned u = __atomic_load_n(&sw_umbau, __ATOMIC_ACQUIRE); int i, n = sw_n, ja = 0;
		for (i = 0; i < n && !ja; i++) { const uint64_t p = sw_lad(i); ja = off >= SWP_LO(p) && off < SWP_HI(p); }
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (!(u & 1u) && __atomic_load_n(&sw_umbau, __ATOMIC_RELAXED) == u) return ja;
		sched_yield();
	}
}
static int sw_bereit(void)
{
	if (sw_an < 0) {
		sw_genau = 3;
		/* 2 = only wait if a copy is pending */
		sw_an = 3 * (pow2_rdram_cpu && pow2_rdram_rdp && gli_fb_fill_info && gli_fb_copy_to_rdram && pow2_pc_im_jit);
		if (sw_an) {
			struct sigaction sa; memset(&sa, 0, sizeof sa);
			sa.sa_sigaction = sw_handler;
			sa.sa_flags = SA_SIGINFO | SA_NODEFER;
			sigemptyset(&sa.sa_mask);
			sigaction(SIGSEGV, &sa, &sw_alt);
			sw_emu = (pid_t)syscall(SYS_gettid);
		}
	}
	return sw_an;
}
int pow2_swpar_stufe(void);
static void sw_sperren(void)
{
	sw_eintrag inf[SW_MAX]; int i, j, k = 0, n = sw_n;
	uint32_t nlo[SW_MAX], nhi[SW_MAX], nfb[SW_MAX], nby[SW_MAX], alo[SW_MAX], ahi[SW_MAX];
	const unsigned g0 = __atomic_load_n(&sw_frei_gen, __ATOMIC_ACQUIRE);
	memset(inf, 0, sizeof inf);
	for (j = 0; j < n; j++) {
		const uint64_t p = sw_lad(j);
		alo[j] = SWP_LO(p);
		ahi[j] = SWP_HI(p);
	}
	gli_fb_fill_info(inf, SW_MAX);
	for (i = 0; i < SW_MAX; i++) {
		uint32_t lo, hi, bytes;
		if (!inf[i].addr || !inf[i].width || !inf[i].height) continue;
		bytes = (inf[i].width << inf[i].size >> 1) * inf[i].height;
		lo = inf[i].addr & 0x7ff000u; hi = ((inf[i].addr & 0x7fffffu) + bytes + 4095u) & ~4095u;
		if (hi > 0x800000u) hi = 0x800000u;
		if (hi <= lo) continue;
		nlo[k] = lo;
		nhi[k] = hi;
		nfb[k] = inf[i].addr;
		nby[k] = bytes;
		k++;
	}
	/* 1) free old entries that are gone, the handler can still find them until then */
	for (j = 0; j < n; j++) {
		if (ahi[j] <= alo[j]) continue;
		for (i = 0; i < k; i++) if (nlo[i] == alo[j] && nhi[i] == ahi[j]) break;
		if (i == k) mprotect(pow2_rdram_cpu + alo[j], ahi[j] - alo[j], PROT_READ | PROT_WRITE);
	}
	/* 2) publish the new list with a new number, 3) protect only what is new */
	{
		const unsigned u = sw_umbau + 2u;
		__atomic_store_n(&sw_umbau, u - 1u, __ATOMIC_RELAXED); __atomic_thread_fence(__ATOMIC_SEQ_CST);
		for (i = 0; i < k; i++) {
			__atomic_store_n(&sw_p[i], SWP(u, nlo[i], nhi[i]), __ATOMIC_RELEASE);
			sw_fb[i] = nfb[i];
			sw_by[i] = nby[i];
		}
		for (; i < SW_MAX; i++) __atomic_store_n(&sw_p[i], SWP(u, 0u, 0u), __ATOMIC_RELEASE);
		sw_n = k;
		__atomic_store_n(&sw_umbau, u, __ATOMIC_RELEASE);
	}
	{
		static unsigned spaet_alt; const unsigned sp = __atomic_load_n(&sw_spaet, __ATOMIC_ACQUIRE);
		/* every 64th call protects everything */
		const int alle = __atomic_load_n(&sw_frei_gen, __ATOMIC_ACQUIRE) != g0 || sp != spaet_alt ||
		                 (pow2_swpar_stufe() >= 3 && !(sw_z_sperr & 63u));
		spaet_alt = sp;
		for (i = 0; i < k; i++) {
			if (!alle) {
				for (j = 0; j < n; j++) if (ahi[j] > alo[j] && alo[j] == nlo[i] && ahi[j] == nhi[i]) break;
				if (j < n) { sw_z_gespart++; continue; }
			}
			if (pow2_ew_puffer) pow2_ew_puffer(nlo[i], nhi[i]);
			mprotect(pow2_rdram_cpu + nlo[i], nhi[i] - nlo[i], PROT_NONE); sw_z_seiten += (nhi[i] - nlo[i]) >> 12;
		}
	}
	if ((++sw_z_sperr & 255) == 0) {
		/* total */
		if (sw_z_kopie || sw_z_rand) {   /* total */
		}
		sw_z_seiten = sw_z_kopie = sw_z_frei = sw_z_kopie_us = sw_z_kopie_max = sw_z_drain = sw_z_schon =
		    sw_z_gespart = 0;
	}
}

static osal_inline size_t fb_buffer_size(const FrameBufferInfo* fb_info)
{
    return fb_info->width * fb_info->height * fb_info->size;
}

void pre_framebuffer_read(struct fb* fb, uint32_t address)
{
    if (!fb->infos[0].addr) {
        return;
    }

    size_t i;

    for (i = 0; i < FB_INFOS_COUNT; ++i) {

        /* skip empty fb info */
        if (fb->infos[i].addr == 0) {
            continue;
        }

        /* if address in within a fb and its page is dirty,
         * notify GFX plugin and mark page as not dirty */
        uint32_t begin = fb->infos[i].addr;
        uint32_t end   = fb->infos[i].addr + fb_buffer_size(&fb->infos[i]) - 1;

        if ((address >= begin) && (address <= end) && (fb->dirty_page[address >> 12])) {
            gfx.fBRead(address);
            fb->dirty_page[address >> 12] = 0;
        }
    }
}

void post_framebuffer_write(struct fb* fb, uint32_t address, uint32_t length)
{
    if (!fb->infos[0].addr) {
        return;
    }

    size_t i, j;
    unsigned char size;
    if (length % 4 == 0)
        size = 4;
    else if (length % 2 == 0)
        size = 2;
    else
        size = 1;

    for (i = 0; i < FB_INFOS_COUNT; ++i) {

        /* skip empty fb info */
        if (fb->infos[i].addr == 0) {
            continue;
        }

        /* if address in within a fb notify GFX plugin */
        uint32_t begin = fb->infos[i].addr;
        uint32_t end   = fb->infos[i].addr + fb_buffer_size(&fb->infos[i]) - 1;

        for (j = 0; j < length; j += size) {
            if ((address + j >= begin) && (address + j <= end)) {
                gfx.fBWrite(address + j, size);
            }
        }
    }
}


void init_fb(struct fb* fb,
             struct memory* mem,
             struct rdram* rdram,
             struct r4300_core* r4300)
{
    fb->mem = mem;
    fb->rdram = rdram;
    fb->r4300 = r4300;
}

void poweron_fb(struct fb* fb)
{
    memset(fb->dirty_page, 0, FB_DIRTY_PAGES_COUNT*sizeof(fb->dirty_page[0]));
    memset(fb->infos, 0, FB_INFOS_COUNT*sizeof(fb->infos[0]));
    fb->once = 1;
}

void read_rdram_fb(void* opaque, uint32_t address, uint32_t* value)
{
    struct fb* fb = (struct fb*)opaque;
    pre_framebuffer_read(fb, address);
    read_rdram_dram(fb->rdram, address, value);
}

void write_rdram_fb(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct fb* fb = (struct fb*)opaque;
    write_rdram_dram(fb->rdram, address, value, mask);

    uint32_t addr = address & ~0x3;
    size_t size = 4;

    switch(mask)
    {
    case 0x000000ff:
        addr += (3 ^ S8);
        size = 1;
        break;

    case 0x0000ff00:
        addr += (2 ^ S8);
        size = 1;
        break;

    case 0x00ff0000:
        addr += (1 ^ S8);
        size = 1;
        break;

    case 0xff000000:
        addr += (0 ^ S8);
        size = 1;
        break;

    case 0x0000ffff:
        addr += (2 ^ S16);
        size = 2;
        break;

    case 0xffff0000:
        addr += (0 ^ S16);
        size = 2;
        break;

    case 0xffffff00:
        addr += (0 ^ Sh16);
        size = 3;
        break;

    case 0x00ffffff:
        addr += (1 ^ Sh16);
        size = 3;
        break;

    case 0xffffffff:
        addr += 0;
        size = 4;
        break;

    default:
        DebugMessage(M64MSG_WARNING, "Unknown mask %08x !!!", mask);
    }

    post_framebuffer_write(fb, addr, size);
}


#define R(x) read_ ## x
#define W(x) write_ ## x
#define RW(x) R(x), W(x)

void protect_framebuffers(struct fb* fb)
{
    size_t i, j;
    struct mem_mapping fb_mapping = { 0, 0, M64P_MEM_RDRAM, { fb, RW(rdram_fb) } };

    if (fb->r4300->emumode == EMUMODE_DYNAREC && sw_bereit()) { sw_sperren(); return; }

    /* check API support */
    if (!(gfx.fBGetFrameBufferInfo && gfx.fBRead && gfx.fBWrite)
        || fb->r4300->emumode == EMUMODE_DYNAREC /* Dynarecs currently miss some of the read/writes needed for FBInfo */) {
        return;
    }

    /* ask fb info to gfx plugin */
    gfx.fBGetFrameBufferInfo(fb->infos);

    /* return early if not FB info is present */
    if (fb->infos[0].addr == 0) {
        return;
    }

    for (i = 0; i < FB_INFOS_COUNT; ++i) {

        /* skip empty fb info */
        if (fb->infos[i].addr == 0) {
            continue;
        }

        /* map fb rw handlers */
        fb_mapping.begin = fb->infos[i].addr;
        fb_mapping.end   = fb->infos[i].addr + fb_buffer_size(&fb->infos[i]) - 1;
        apply_mem_mapping(fb->mem, &fb_mapping);

        /* mark all pages that are within a fb as dirty */
        for (j = fb_mapping.begin >> 12; j <= (fb_mapping.end >> 12); ++j) {
            fb->dirty_page[j] = 1;
        }

        /* disable dynarec "fast memory" code generation to avoid direct memory accesses */
        if (fb->once) {
            fb->once = 0;
#ifndef NEW_DYNAREC
            fb->r4300->recomp.fast_memory = 0;
#endif

            /* also need to invalidate cached code to regen non fast memory code path */
            invalidate_r4300_cached_code(fb->r4300, 0, 0);
        }
    }
}

void unprotect_framebuffers(struct fb* fb)
{
    size_t i;
    struct mem_mapping ram_mapping = { 0, 0, M64P_MEM_RDRAM, { fb->rdram, RW(rdram_dram) } };


    /* return early if FB info is not supported or empty */
    if (!fb->infos[0].addr) {
        return;
    }

    for (i = 0; i < FB_INFOS_COUNT; ++i) {

        /* skip empty fb info */
        if (fb->infos[i].addr == 0) {
            continue;
        }

        /* restore ram rw handlers */
        ram_mapping.begin = fb->infos[i].addr;
        ram_mapping.end   = fb->infos[i].addr + fb_buffer_size(&fb->infos[i]) - 1;
        apply_mem_mapping(fb->mem, &ram_mapping);
    }
}
