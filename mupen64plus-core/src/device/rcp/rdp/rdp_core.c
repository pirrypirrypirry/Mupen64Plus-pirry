#define _GNU_SOURCE
/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - rdp_core.c                                              *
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

#include "rdp_core.h"

#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <stdio.h>
#include <sys/mman.h>
#include <signal.h>

#include "device/memory/memory.h"
#include "device/rcp/mi/mi_controller.h"
#include "device/rcp/rsp/rsp_core.h"
#include "device/r4300/r4300_core.h"
#include "device/r4300/interrupt.h"
#include "plugin/plugin.h"
int pow2_glf_einholen(int art);

static void update_dpc_status(struct rdp_core* dp, uint32_t w)
{
    /* clear / set xbus_dmem_dma */
    if (w & DPC_CLR_XBUS_DMEM_DMA) dp->dpc_regs[DPC_STATUS_REG] &= ~DPC_STATUS_XBUS_DMEM_DMA;
    if (w & DPC_SET_XBUS_DMEM_DMA) dp->dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_XBUS_DMEM_DMA;

    /* clear / set freeze */
    if (w & DPC_CLR_FREEZE)
    {
        dp->dpc_regs[DPC_STATUS_REG] &= ~DPC_STATUS_FREEZE;
        pow2_glf_einholen(0);

        if (dp->do_on_unfreeze & DELAY_DP_INT) {
            if (gfx.fullSyncDelivered) gfx.fullSyncDelivered();
            signal_rcp_interrupt(dp->mi, MI_INTR_DP);
        }
        if (dp->do_on_unfreeze & DELAY_UPDATESCREEN)
            gfx.updateScreen();
        dp->do_on_unfreeze = 0;
    }
    if (w & DPC_SET_FREEZE) dp->dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_FREEZE;

    /* clear / set flush */
    if (w & DPC_CLR_FLUSH) dp->dpc_regs[DPC_STATUS_REG] &= ~DPC_STATUS_FLUSH;
    if (w & DPC_SET_FLUSH) dp->dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_FLUSH;

    /* clear clock counter */
    if (w & DPC_CLR_CLOCK_CTR) dp->dpc_regs[DPC_CLOCK_REG] = 0;
}


void init_rdp(struct rdp_core* dp,
              struct rsp_core* sp,
              struct mi_controller* mi,
              struct memory* mem,
              struct rdram* rdram,
              struct r4300_core* r4300)
{
    dp->sp = sp;
    dp->mi = mi;

    init_fb(&dp->fb, mem, rdram, r4300);
}

void poweron_rdp(struct rdp_core* dp)
{
    memset(dp->dpc_regs, 0, DPC_REGS_COUNT*sizeof(uint32_t));
    memset(dp->dps_regs, 0, DPS_REGS_COUNT*sizeof(uint32_t));
    dp->dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_START_GCLK;

    dp->do_on_unfreeze = 0;
    dp->full_syncs_pending = 0;

    poweron_fb(&dp->fb);
}


void read_dpc_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct rdp_core* dp = (struct rdp_core*)opaque;
    uint32_t reg = dpc_reg(address);

    *value = dp->dpc_regs[reg];
}

void write_dpc_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct rdp_core* dp = (struct rdp_core*)opaque;
    uint32_t reg = dpc_reg(address);

    switch(reg)
    {
    case DPC_STATUS_REG:
        update_dpc_status(dp, value & mask);
    case DPC_CURRENT_REG:
    case DPC_CLOCK_REG:
    case DPC_BUFBUSY_REG:
    case DPC_PIPEBUSY_REG:
    case DPC_TMEM_REG:
        return;
    }

    masked_write(&dp->dpc_regs[reg], value, mask);

    switch(reg)
    {
    case DPC_START_REG:
        dp->dpc_regs[DPC_CURRENT_REG] = dp->dpc_regs[DPC_START_REG];
        break;
    case DPC_END_REG:
        pow2_glf_einholen(0);
        unprotect_framebuffers(&dp->fb);
        gfx.processRDPList();
        protect_framebuffers(&dp->fb);
        signal_rcp_interrupt(dp->mi, MI_INTR_DP);
        break;
    }
}


void read_dps_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct rdp_core* dp = (struct rdp_core*)opaque;
    uint32_t reg = dps_reg(address);

    if (reg < DPS_REGS_COUNT)
    {
        *value = dp->dps_regs[reg];
    }
}

void write_dps_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct rdp_core* dp = (struct rdp_core*)opaque;
    uint32_t reg = dps_reg(address);

    if (reg < DPS_REGS_COUNT)
    {
        masked_write(&dp->dps_regs[reg], value, mask);
    }
}

/* Don't wait for the renderer at the DP interrupt but at the start of the next graphics task. The
 * workers keep drawing while the CPU runs, at most one frame is open. Mode 1 is unsafe if a game
 * reads the framebuffer before that, mode 2 below handles this. */
int pow2_fsd_pending = 0;
static int pow2_fsd_defer = -1;

/* The pages that the workers may still draw to are protected in the CPU view of RDRAM. On an
 * access the SIGSEGV handler waits for that page and unprotects it. The workers write through
 * the second mapping (memory.c). */
extern uint8_t *pow2_rdram_cpu;
int foir_PendingRanges(uint32_t *lo, uint32_t *hi, int max) __attribute__((weak));
void foir_WaitRange(uint32_t lo, uint32_t hi) __attribute__((weak));
#define LW_MAX 32
#define LW_LEN 0x800000u
static uint32_t lw_lo[LW_MAX], lw_hi[LW_MAX];
static volatile int lw_n;
static struct sigaction lw_alt;
static int lw_bereit;
static void lw_handler(int sig, siginfo_t *si, void *uc)
{
    uint8_t *a = (uint8_t *)si->si_addr;
    if (pow2_rdram_cpu && a >= pow2_rdram_cpu && a < pow2_rdram_cpu + LW_LEN) {
        uint32_t off = (uint32_t)(a - pow2_rdram_cpu) & ~4095u;
        for (int i = 0; i < lw_n; i++)
            if (off + 4096 > lw_lo[i] && off < lw_hi[i]) {
                if (foir_WaitRange) foir_WaitRange(off, off + 4096);
                mprotect(pow2_rdram_cpu + off, 4096, PROT_READ | PROT_WRITE);
                return;
            }
    }
    /* not a page watched here, call the previous handler */
    if ((lw_alt.sa_flags & SA_SIGINFO) && lw_alt.sa_sigaction) { lw_alt.sa_sigaction(sig, si, uc); return; }
    if (lw_alt.sa_handler == SIG_IGN) return;
    sigaction(SIGSEGV, &lw_alt, NULL);      /* let it fault again with the old handler */
}
static void lw_sperren_jetzt(void)
{
    uint32_t lo[LW_MAX], hi[LW_MAX];
    if (!pow2_rdram_cpu || !foir_PendingRanges) return;
    if (!lw_bereit) {
        struct sigaction sa; memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = lw_handler;
        sa.sa_flags = SA_SIGINFO | SA_NODEFER;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGSEGV, &sa, &lw_alt); lw_bereit = 1;
    }
    int n = foir_PendingRanges(lo, hi, LW_MAX), k = 0;
    for (int i = 0; i < n; i++) {
        uint32_t a = lo[i] & 0xffffffu & ~4095u, b = ((hi[i] & 0xffffffu) + 4095u) & ~4095u;
        if (b > LW_LEN) b = LW_LEN;
        if (b <= a) continue;
        lw_lo[k] = a;
        lw_hi[k] = b;
        k++;
    }
    lw_n = k;      /* list first, then protect, so the handler can find every page */
    for (int i = 0; i < k; i++) { mprotect(pow2_rdram_cpu + lw_lo[i], lw_hi[i] - lw_lo[i], PROT_NONE); }
}
void pow2_lw_freigeben(void)
{
    if (!pow2_rdram_cpu || lw_n == 0) return;
    for (int i = 0; i < lw_n; i++) mprotect(pow2_rdram_cpu + lw_lo[i], lw_hi[i] - lw_lo[i], PROT_READ | PROT_WRITE);
    lw_n = 0;
}
/* Sync with the graphics thread: wait, check the predicted DP interrupt and do the delayed
 * framebuffer protection. art 0 = normal, 1 = in the DP event (returns 1 if this DP has to be
 * dropped because the task had no full sync), 2 = start of a graphics task. */
extern int pow2_glf_unterwegs(void) __attribute__((weak));
extern void pow2_glf_warte(void) __attribute__((weak));
extern int pow2_glf_letzt_fs(void) __attribute__((weak));
extern void pow2_glf_ohne_fs(void) __attribute__((weak));
extern void pow2_glf_fs_unerwartet(void) __attribute__((weak));
extern void pow2_glf_ausgang(int) __attribute__((weak));
extern int pow2_glf_frei_dp(void) __attribute__((weak));
extern void pow2_glf_dp_frueh(void) __attribute__((weak));
extern void pow2_glf_frei_kein_fs(void) __attribute__((weak));
/* verwerfen = a DP event in the queue that has to be ignored */
int pow2_glf_vorhersage, pow2_glf_verwerfen;
struct rdp_core *pow2_glf_dp;
struct fb *pow2_glf_schutz;
int pow2_glf_sp_offen;
/* after loading a state or a hard reset */
void pow2_glf_kern_zurueck(void)
{
    pow2_glf_vorhersage = pow2_glf_verwerfen = 0;
    pow2_glf_schutz = NULL;
    pow2_glf_sp_offen = 0;
}
#include <dlfcn.h>
#define EO_N 16
__attribute__((noinline, noclone)) int pow2_glf_einholen(int art)
{
    int weg = 0;
    if (!pow2_glf_unterwegs) return 0;
    if (pow2_glf_unterwegs()) pow2_glf_warte();
    int fs_ = pow2_glf_vorhersage ? pow2_glf_letzt_fs() : 0, v_ = pow2_glf_vorhersage;
    if (pow2_glf_vorhersage == 3) {   /* DP was already sent, nothing to correct */
        pow2_glf_vorhersage = 0;
        if (!fs_ && pow2_glf_frei_kein_fs) pow2_glf_frei_kein_fs();
    }
    /* ran without a prediction. If there was a full sync after all, send the DP now. */
    else if (pow2_glf_vorhersage == 2) {
        struct rdp_core *d = pow2_glf_dp;
        pow2_glf_vorhersage = 0;
        if (pow2_glf_letzt_fs() && d) {
            if (pow2_glf_fs_unerwartet) pow2_glf_fs_unerwartet();
            if (d->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE) d->do_on_unfreeze |= DELAY_DP_INT;
            else rdp_full_sync_done(d);
        }
    }
    else if (pow2_glf_vorhersage) {
        struct rdp_core *d = pow2_glf_dp;
        pow2_glf_vorhersage = 0;
        if (!pow2_glf_letzt_fs()) {   /* no full sync, drop the DP */
            pow2_glf_ohne_fs();
            if (d->full_syncs_pending) --d->full_syncs_pending;
            else if (art == 1) weg = 1;
            /* don't use remove_event, it doesn't update next_interrupt. The event fires without
             * effect. */
            else pow2_glf_verwerfen++;
        }
    }
    if (v_ && pow2_glf_ausgang) pow2_glf_ausgang(fs_);   /* fs_unerwartet first, then the counter */
    if (pow2_glf_schutz) {
        extern int pow2_swpar_stufe(void);
        struct fb *f = pow2_glf_schutz;
        pow2_glf_schutz = NULL;
        if (art != 2 || pow2_swpar_stufe() >= 1)
            protect_framebuffers(f);
    }
    return weg;
}

#include <time.h>
void pow2_glfz_uebergabe(struct rdp_core *dp)   /* rsp_core.c: task handed over to the thread */
{
    return;
}
int pow2_glfz_einholen(int art, int ort, struct rdp_core *dp)   /* ort 0 = DP, 1 = VI */
{
    return pow2_glf_einholen(art);
}

void rdp_interrupt_event(void* opaque)
{
    struct rdp_core* dp = (struct rdp_core*)opaque;
    int glf_stumm = 0;
    /* report it early */
    if (pow2_glf_vorhersage == 1 && !pow2_glf_verwerfen && pow2_glf_frei_dp && pow2_glf_frei_dp() &&
        pow2_glf_unterwegs()) {
        pow2_glf_vorhersage = 3;
        pow2_glf_dp_frueh();
    } else
        glf_stumm = pow2_glfz_einholen(1, 0, dp);
    if (!glf_stumm && pow2_glf_verwerfen) { pow2_glf_verwerfen--; glf_stumm = 1; }   /* dropped DP, no interrupt */
    if (glf_stumm) goto glf_nachholen;

    if (pow2_fsd_defer < 0) {
        {
            int v = 2;
            pow2_fsd_defer = (v == 2 && pow2_rdram_cpu) ? 2 : (v == 1) ? 1 : 0;
        } /* needs the double mapping, otherwise wait at once */
    }
    if (gfx.fullSyncDelivered) {
        if (pow2_fsd_defer) {
            pow2_fsd_pending = 1;
            if (pow2_fsd_defer == 2) {
                lw_sperren_jetzt();
            }
        }
        else gfx.fullSyncDelivered();     /* the frame must be drawn when the game learns it is */
    }
    raise_rcp_interrupt(dp->mi, MI_INTR_DP);
glf_nachholen:
    if (dp->full_syncs_pending != 0) {
        --dp->full_syncs_pending;
        cp0_update_count(dp->mi->r4300);
        {
            extern unsigned pow2_rdplast_basis;
            unsigned v = pow2_rdplast_basis ? pow2_rdplast_basis : dp->full_sync_delay;
            add_interrupt_event(&dp->mi->r4300->cp0, DP_INT, v ? v : 4000);
        }
    }
}

void set_rdp_full_sync_delay(struct rdp_core* dp, uint32_t cycles)
{
    dp->full_sync_delay = cycles;
}

void rdp_full_sync_done(struct rdp_core* dp)
{
    struct cp0* cp0 = &dp->mi->r4300->cp0;
    { extern unsigned long long pow2_lk3[8]; pow2_lk3[3]++; }   /* full sync */
    if (get_event(&cp0->q, DP_INT)) {
        ++dp->full_syncs_pending;
        return;
    }
    cp0_update_count(dp->mi->r4300);
    add_interrupt_event(cp0, DP_INT, dp->full_sync_delay ? dp->full_sync_delay : 4000);
}

