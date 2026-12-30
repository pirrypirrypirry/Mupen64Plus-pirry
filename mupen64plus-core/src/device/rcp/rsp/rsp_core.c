#include <stdlib.h>
#include <stdio.h>
#include <time.h>
/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - rsp_core.c                                              *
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

#include "rsp_core.h"

#include <string.h>

#include "device/memory/memory.h"
#include "device/r4300/r4300_core.h"
#include "device/rcp/mi/mi_controller.h"
#include "device/rcp/rdp/rdp_core.h"
#include "device/rcp/ri/ri_controller.h"
#include "device/rdram/rdram.h"
#include "main/main.h"
#if defined(PROFILE)
#include "main/profile.h"
#endif
#include "plugin/plugin.h"
#include "api/callbacks.h"

/* A yield sent to a stopped RSP never gets an answer. 1 = detect it, 2 = send the SP interrupt
 * after 2 VIs. */
unsigned pow2_spyw_tot;

/* counts writes to IMEM from the core side (for parallel.cpp) */
volatile uint32_t pow2_imem_gen = 1;

static void do_sp_dma(struct rsp_core* sp, const struct sp_dma* dma)
{
    unsigned int i,j;

    unsigned int l = dma->length;

    unsigned int length = ((l & 0xfff) | 7) + 1;
    unsigned int count = ((l >> 12) & 0xff) + 1;
    unsigned int skip = ((l >> 20) & 0xfff);

    unsigned int memaddr = dma->memaddr & 0xff8;
    unsigned int dramaddr = dma->dramaddr & 0xfffff8;

    unsigned char *spmem = (unsigned char*)sp->mem + (dma->memaddr & 0x1000);
    unsigned char *dram = (unsigned char*)sp->ri->rdram->dram;

    if (dma->dir == SP_DMA_READ)
    {
        for(j=0; j<count; j++) {
            for(i=0; i<length; i++) {
                dram[(dramaddr^S8) & 0x7fffff] = spmem[(memaddr^S8) & 0xfff];
                memaddr++;
                dramaddr++;
            }
            r4300_note_rdram_write(sp->mi->r4300, (dramaddr - length) & 0x7fffff, length);
            if (dramaddr <= 0x800000)
                post_framebuffer_write(&sp->dp->fb, dramaddr - length, length);
            dramaddr+=skip;
        }

        sp->regs[SP_MEM_ADDR_REG] = memaddr & 0xfff;
        sp->regs[SP_DRAM_ADDR_REG] = dramaddr & 0xffffff;
        sp->regs[SP_RD_LEN_REG] = 0xff8;
    }
    else
    {
        for(j=0; j<count; j++) {
            if (dramaddr < 0x800000)
                pre_framebuffer_read(&sp->dp->fb, dramaddr);

            if (dma->memaddr & 0x1000) ++pow2_imem_gen;
            for(i=0; i<length; i++) {
                spmem[(memaddr^S8) & 0xfff] = dram[(dramaddr^S8) & 0x7fffff];
                memaddr++;
                dramaddr++;
            }
            dramaddr+=skip;
        }

        sp->regs[SP_MEM_ADDR_REG] = memaddr & 0xfff;
        sp->regs[SP_DRAM_ADDR_REG] = dramaddr & 0xffffff;
        sp->regs[SP_RD_LEN_REG] = 0xff8;
    }

    /* schedule end of dma event */
    cp0_update_count(sp->mi->r4300);
    add_interrupt_event(&sp->mi->r4300->cp0, RSP_DMA_EVT, (count * length) / 8);
}

static void fifo_push(struct rsp_core* sp, uint32_t dir)
{
    if (sp->regs[SP_DMA_FULL_REG])
    {
        DebugMessage(M64MSG_WARNING, "RSP DMA attempted but FIFO queue already full.");
        return;
    }

    if (sp->regs[SP_DMA_BUSY_REG])
    {
        sp->fifo[1].dir = dir;
        sp->fifo[1].length = dir == SP_DMA_READ ? sp->regs[SP_WR_LEN_REG] : sp->regs[SP_RD_LEN_REG];
        sp->fifo[1].memaddr = sp->regs[SP_MEM_ADDR_REG];
        sp->fifo[1].dramaddr = sp->regs[SP_DRAM_ADDR_REG];
        sp->regs[SP_DMA_FULL_REG] = 1;
        sp->regs[SP_STATUS_REG] |= SP_STATUS_DMA_FULL;
    }
    else
    {
        sp->fifo[0].dir = dir;
        sp->fifo[0].length = dir == SP_DMA_READ ? sp->regs[SP_WR_LEN_REG] : sp->regs[SP_RD_LEN_REG];
        sp->fifo[0].memaddr = sp->regs[SP_MEM_ADDR_REG];
        sp->fifo[0].dramaddr = sp->regs[SP_DRAM_ADDR_REG];
        sp->regs[SP_DMA_BUSY_REG] = 1;
        sp->regs[SP_STATUS_REG] |= SP_STATUS_DMA_BUSY;

        do_sp_dma(sp, &sp->fifo[0]);
    }
}

static void fifo_pop(struct rsp_core* sp)
{
    if (sp->regs[SP_DMA_FULL_REG])
    {
        sp->fifo[0].dir = sp->fifo[1].dir;
        sp->fifo[0].length = sp->fifo[1].length;
        sp->fifo[0].memaddr = sp->fifo[1].memaddr;
        sp->fifo[0].dramaddr = sp->fifo[1].dramaddr;
        sp->regs[SP_DMA_FULL_REG] = 0;
        sp->regs[SP_STATUS_REG] &= ~SP_STATUS_DMA_FULL;

        do_sp_dma(sp, &sp->fifo[0]);
    }
    else
    {
        sp->regs[SP_DMA_BUSY_REG] = 0;
        sp->regs[SP_STATUS_REG] &= ~SP_STATUS_DMA_BUSY;
    }
}

static void update_sp_status(struct rsp_core* sp, uint32_t w)
{
    /* clear / set halt */
    if ((w & 0x3) == 0x1) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_HALT;
    if ((w & 0x3) == 0x2) sp->regs[SP_STATUS_REG] |= SP_STATUS_HALT;

    /* clear broke */
    if (w & 0x4) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_BROKE;

    /* clear SP interrupt */
    if ((w & 0x18) == 0x8)
    {
        clear_rcp_interrupt(sp->mi, MI_INTR_SP);
    }
    /* set SP interrupt */
    if ((w & 0x18) == 0x10)
    {
        signal_rcp_interrupt(sp->mi, MI_INTR_SP);
    }

    /* clear / set single step */
    if ((w & 0x60) == 0x20) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SSTEP;
    if ((w & 0x60) == 0x40) sp->regs[SP_STATUS_REG] |= SP_STATUS_SSTEP;

    /* clear / set interrupt on break */
    if ((w & 0x180) == 0x80) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_INTR_BREAK;
    if ((w & 0x180) == 0x100) sp->regs[SP_STATUS_REG] |= SP_STATUS_INTR_BREAK;

    /* clear / set signal 0 */
    if ((w & 0x600) == 0x200) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG0;
    if ((w & 0x600) == 0x400) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG0;

    /* clear / set signal 1 */
    if ((w & 0x1800) == 0x800) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG1;
    if ((w & 0x1800) == 0x1000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG1;

    /* clear / set signal 2 */
    if ((w & 0x6000) == 0x2000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG2;
    if ((w & 0x6000) == 0x4000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG2;

    /* clear / set signal 3 */
    if ((w & 0x18000) == 0x8000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG3;
    if ((w & 0x18000) == 0x10000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG3;

    /* clear / set signal 4 */
    if ((w & 0x60000) == 0x20000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG4;
    if ((w & 0x60000) == 0x40000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG4;

    /* clear / set signal 5 */
    if ((w & 0x180000) == 0x80000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG5;
    if ((w & 0x180000) == 0x100000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG5;

    /* clear / set signal 6 */
    if ((w & 0x600000) == 0x200000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG6;
    if ((w & 0x600000) == 0x400000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG6;

    /* clear / set signal 7 */
    if ((w & 0x1800000) == 0x800000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG7;
    if ((w & 0x1800000) == 0x1000000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG7;

    {   /* SET_SIG0 for a stopped RSP without a pending SP interrupt */
        const uint32_t st = sp->regs[SP_STATUS_REG];
        if ((w & 0x600) == 0x400 &&
            (st & (SP_STATUS_HALT | SP_STATUS_TASKDONE)) == (SP_STATUS_HALT | SP_STATUS_TASKDONE) &&
            !sp->rsp_task_locked && !(sp->mi->regs[MI_INTR_REG] & MI_INTR_SP) &&
            !get_event(&sp->mi->r4300->cp0.q, SP_INT)) {
            pow2_spyw_tot = 1;
        }
        if ((w & 0x600) == 0x200 || !(st & SP_STATUS_HALT)) pow2_spyw_tot = 0;
    }
    if (sp->rsp_task_locked && (get_event(&sp->mi->r4300->cp0.q, SP_INT))) return;
    if (!((w & 0x3) == 1) && !(w & 0x4) && !sp->rsp_task_locked)
        return;

    if (!(sp->regs[SP_STATUS_REG] & SP_STATUS_HALT))
        do_SP_Task(sp);
}

void init_rsp(struct rsp_core* sp,
              uint32_t* sp_mem,
              struct mi_controller* mi,
              struct rdp_core* dp,
              struct ri_controller* ri)
{
    sp->mem = sp_mem;
    sp->mi = mi;
    sp->dp = dp;
    sp->ri = ri;
    sp->resume_delay = 0;
    sp->gfx_task_delay = 0;
}

void set_rsp_gfx_task_delay(struct rsp_core* sp, uint32_t cycles)
{
    sp->gfx_task_delay = cycles;
}

void set_rsp_resume_delay(struct rsp_core* sp, uint32_t cycles)
{
    sp->resume_delay = cycles;
}

void poweron_rsp(struct rsp_core* sp)
{
    memset(sp->mem, 0, SP_MEM_SIZE);
    memset(sp->regs, 0, SP_REGS_COUNT*sizeof(uint32_t));
    memset(sp->regs2, 0, SP_REGS2_COUNT*sizeof(uint32_t));
    memset(sp->fifo, 0, SP_DMA_FIFO_SIZE*sizeof(struct sp_dma));

    sp->rsp_task_locked = 0;
    sp->mi->r4300->cp0.interrupt_unsafe_state &= ~INTR_UNSAFE_RSP;
    sp->regs[SP_STATUS_REG] = 1;
    sp->regs[SP_RD_LEN_REG] = 0xff8;
    sp->regs[SP_WR_LEN_REG] = 0xff8;
}


void read_rsp_mem(void* opaque, uint32_t address, uint32_t* value)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t addr = rsp_mem_address(address);

    *value = sp->mem[addr];
}

void write_rsp_mem(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t addr = rsp_mem_address(address);

    masked_write(&sp->mem[addr], value, mask);
    if (addr >= 0x1000/4) ++pow2_imem_gen;
}



void read_rsp_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t reg = rsp_reg(address);

    /* SP_STATUS read, waiting for the RSP */
    if (reg == SP_STATUS_REG) { extern unsigned long long pow2_lk3[8]; pow2_lk3[2]++; }

    *value = sp->regs[reg];

    if (reg == SP_SEMAPHORE_REG)
    {
        sp->regs[SP_SEMAPHORE_REG] = 1;
    }
}

void write_rsp_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t reg = rsp_reg(address);

    switch(reg)
    {
    case SP_STATUS_REG:
        update_sp_status(sp, value & mask);
    case SP_DMA_FULL_REG:
    case SP_DMA_BUSY_REG:
        return;
    }

    masked_write(&sp->regs[reg], value, mask);

    switch(reg)
    {
    case SP_RD_LEN_REG:
        fifo_push(sp, SP_DMA_WRITE);
        break;
    case SP_WR_LEN_REG:
        fifo_push(sp, SP_DMA_READ);
        break;
    case SP_SEMAPHORE_REG:
        sp->regs[SP_SEMAPHORE_REG] = 0;
        break;
    }
}


void read_rsp_regs2(void* opaque, uint32_t address, uint32_t* value)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t reg = rsp_reg2(address);

    if (reg < SP_REGS2_COUNT)
        *value = sp->regs2[reg];

    if (reg == SP_PC_REG)
        *value &= 0xffc;
}

void write_rsp_regs2(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t reg = rsp_reg2(address);

    if (reg == SP_PC_REG)
        mask &= 0xffc;

    if (reg < SP_REGS2_COUNT)
        masked_write(&sp->regs2[reg], value, mask);
}

void do_SP_Task(struct rsp_core* sp)
{
    uint32_t save_pc = sp->regs2[SP_PC_REG] & ~0xfff;

    uint32_t sp_delay_time;
    const uint32_t rs_gfx = (sp->mem[0xfc0/4] == 1);
    /* SP tasks: graphics, audio, other */
    { extern unsigned long long pow2_lk3[8]; pow2_lk3[rs_gfx ? 0 : (sp->mem[0xfc0/4] == 2 ? 1 : 6)]++; }
    /* back to the normal step with a graphics task */
    if (rs_gfx) {
        extern int pow2_mt_an;
        extern void pow2_mt_gfx(void);
        if (pow2_mt_an > 0)
            pow2_mt_gfx();
    }
    int glf_async = 0; int glf_dp = 0;
    {   /* wait for the GLideN64 thread before every RSP task except audio, DMEM is copied */
        extern int pow2_glf_einholen(int);
        if (sp->mem[0xfc0/4] != 2) pow2_glf_einholen(rs_gfx ? 2 : 0);
    }

    if (sp->mem[0xfc0/4] == 1)
    {
        {
            extern int pow2_fsd_pending;
            extern void pow2_lw_freigeben(void);
            if (pow2_fsd_pending) {
                pow2_fsd_pending = 0;
                if (gfx.fullSyncDelivered)
                    gfx.fullSyncDelivered();
                pow2_lw_freigeben();
            }
        }
        unprotect_framebuffers(&sp->dp->fb);

        //gfx.processDList();
        sp->regs2[SP_PC_REG] &= 0xfff;
#if defined(PROFILE)
        timed_section_start(TIMED_SECTION_GFX);
#endif
        rsp.doRspCycles(0xffffffff);
#if defined(PROFILE)
        timed_section_end(TIMED_SECTION_GFX);
#endif
        sp->regs2[SP_PC_REG] |= save_pc;
        new_frame();
        /* the task runs in the thread, so predict the DP */
        {
            extern int pow2_glf_unterwegs(void) __attribute__((weak));
            glf_async = pow2_glf_unterwegs && pow2_glf_unterwegs();
        }

        {
            extern int pow2_glf_dp_vorhersagen(void) __attribute__((weak));
            glf_dp = glf_async && (!pow2_glf_dp_vorhersagen || pow2_glf_dp_vorhersagen());
        }
        if ((sp->mi->regs[MI_INTR_REG] & MI_INTR_DP) || glf_dp)
        /* DP delay from the estimated cost of the task. Falls back to the default delay if the
         * microcode is unknown or the list was skipped. */
        {
            extern unsigned pow2_gl_fskosten(void) __attribute__((weak));
            static int fk = -1; static unsigned fk_basis, fk_n, fk_lo_n, fk_hi_n, fk_basis_n;
            if (fk < 0) { fk = pow2_gl_fskosten ? 1 : 0;   fk_basis = sp->dp->full_sync_delay;
                }
            extern int pow2_gpu_satt __attribute__((weak)); extern volatile unsigned pow2_rdplast_q8;
            unsigned dw_satt = &pow2_gpu_satt ? (unsigned)pow2_gpu_satt : 0, dw_q8 = pow2_rdplast_q8;
            /* recording stores the values, playback restores them */
            const int dw_neu = 0;
            {   /* the GPU is busy, use the default delay */
                if (fk && dw_satt) { sp->dp->full_sync_delay = fk_basis; goto gw_weiter; }
            }
            if (fk) {
                unsigned z, v; unsigned long long d;
                /* with the thread use the cost of the previous task */
                {
                    extern unsigned pow2_glf_fk_vor(void) __attribute__((weak));
                    z = (glf_async && pow2_glf_fk_vor) ? pow2_glf_fk_vor() : pow2_gl_fskosten();
                }
                d = (unsigned long long)z * 10 / 100;
                static unsigned long long ema;   /* lower limit: half of the average over ~32 tasks */
                unsigned lo = 20000;
                if (dw_neu) ema = 0;
                if (z) {
                    ema = ema ? ema - (ema >> 5) + (d >> 5) : d;
                    if (ema / 2 > lo)
                        lo = (unsigned)(ema / 2 > 600000 ? 600000 : ema / 2);
                }
                if (!z) {
                    v = fk_basis;
                    fk_basis_n++;
                } else if (d < lo) {
                    v = lo;
                    fk_lo_n++;
                } else if (d > 600000) {
                    v = 600000;
                    fk_hi_n++;
                } else
                    v = (unsigned)d;
                sp->dp->full_sync_delay = v;
                if (++fk_n >= 600) {
                    fk_n = fk_lo_n = fk_hi_n = fk_basis_n = 0; }
            }
gw_weiter:
            {   /* extra delay in VIs. Always start from the base value, never add up. */
                extern volatile unsigned pow2_rdplast_n, pow2_rdplast_m, pow2_rdplast_modus;
                extern unsigned pow2_rdplast_basis;
                extern int pow2_gl_hle_wartet(int) __attribute__((weak));
                static int rl_init, rl_gueltig;
                static unsigned rl_basis, rl_ph;
                static uint32_t rl_termin;
                if (dw_neu) { rl_gueltig = 0; rl_ph = 0; }
                if (!rl_init) { rl_init = 1; rl_basis = sp->dp->full_sync_delay; }
                if (!fk) sp->dp->full_sync_delay = rl_basis;
                /* not earlier than the last one + q8 * VI / 256, so the average period is exact */
                if (pow2_rdplast_modus >= 2) {
                    uint32_t d = sp->dp->full_sync_delay ? sp->dp->full_sync_delay : 4000, vi = g_dev.vi.delay, jetzt;
                    if (!pow2_rdplast_basis) pow2_rdplast_basis = rl_basis ? rl_basis : 4000;
                    cp0_update_count(sp->mi->r4300);
                    jetzt = r4300_cp0_regs(&sp->mi->r4300->cp0)[CP0_COUNT_REG];
                    pow2_rdplast_m++;
                    /* mode 3 accepts every q8 > 0, mode 2 only more than one VI */
                    if (dw_q8 > 256u && vi && rl_gueltig && !(pow2_gl_hle_wartet && pow2_gl_hle_wartet(2))) {
                        uint32_t soll = rl_termin + (uint32_t)(((unsigned long long)dw_q8 * vi) >> 8);
                        int32_t rest = (int32_t)(soll - jetzt);
                        if (rest > (int32_t)d && rest < (int32_t)(8 * vi)) { d = (uint32_t)rest; pow2_rdplast_n++; }
                    }
                    sp->dp->full_sync_delay = d;
                    rl_termin = jetzt + d;
                    rl_gueltig = 1;
                }
                else if (dw_q8 && !(pow2_gl_hle_wartet && pow2_gl_hle_wartet(2))) {
                    unsigned n;
                    rl_ph += dw_q8;
                    n = rl_ph >> 8;
                    rl_ph &= 255;
                    pow2_rdplast_m++;
                    if (n && g_dev.vi.delay) { sp->dp->full_sync_delay += n * g_dev.vi.delay; pow2_rdplast_n++; }
                }
            }
            sp->mi->regs[MI_INTR_REG] &= ~MI_INTR_DP;
            if (sp->dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE) {
                sp->dp->do_on_unfreeze |= DELAY_DP_INT;
            } else {
                rdp_full_sync_done(sp->dp);
            }
            if (glf_dp) {
                extern int pow2_glf_vorhersage;
                extern struct rdp_core *pow2_glf_dp;
                pow2_glf_vorhersage = 1;
                pow2_glf_dp = sp->dp;
                extern void pow2_glfz_uebergabe(struct rdp_core *); pow2_glfz_uebergabe(sp->dp);
            }
        }
        /* only as a safety net */
        if (glf_async && !glf_dp) {
            extern int pow2_glf_vorhersage;
            extern struct rdp_core *pow2_glf_dp;
            pow2_glf_vorhersage = 2;
            pow2_glf_dp = sp->dp;
        }
        sp_delay_time = sp->gfx_task_delay ? sp->gfx_task_delay : 1000;
        {   /* asynchronous: SP done after a part of the estimated cost, sync in the SP event */
            static unsigned sh_n, sh_klemm;
            extern unsigned pow2_glf_fk_uc(void) __attribute__((weak)); extern int pow2_glf_sp_offen;
            if (glf_async) {
                unsigned z = pow2_glf_fk_uc ? pow2_glf_fk_uc() : 0;
                unsigned long long v = z;
                if (v > 600000) { v = 600000; sh_klemm++; }
                if (glf_dp && v > (unsigned long long)sp->dp->full_sync_delay * 3 / 4) {
                    v = (unsigned long long)sp->dp->full_sync_delay * 3 / 4;
                    sh_klemm++;
                }
                if (v > sp_delay_time) sp_delay_time = (uint32_t)v;
                pow2_glf_sp_offen = 1;
                if (++sh_n >= 600) { sh_n = sh_klemm = 0; }
            }
        }

        /* protect the framebuffer at the sync point */
        if (glf_async) { extern struct fb *pow2_glf_schutz; pow2_glf_schutz = &sp->dp->fb; }
        else protect_framebuffers(&sp->dp->fb);
    }
    else if (sp->mem[0xfc0/4] == 2)
    {
        //audio.processAList();
        sp->regs2[SP_PC_REG] &= 0xfff;
#if defined(PROFILE)
        timed_section_start(TIMED_SECTION_AUDIO);
#endif
        rsp.doRspCycles(0xffffffff);
#if defined(PROFILE)
        timed_section_end(TIMED_SECTION_AUDIO);
#endif
        sp->regs2[SP_PC_REG] |= save_pc;

        sp_delay_time = 4000;   /* Cycles until Audio SP interrupt */
    }
    else
    {
        sp->regs2[SP_PC_REG] &= 0xfff;
        rsp.doRspCycles(0xffffffff);
        sp->regs2[SP_PC_REG] |= save_pc;

        sp_delay_time = 0;
    }

    sp->rsp_task_locked = 0;
    sp->mi->r4300->cp0.interrupt_unsafe_state &= ~INTR_UNSAFE_RSP;
    if ((sp->regs[SP_STATUS_REG] & (SP_STATUS_HALT | SP_STATUS_BROKE)) == 0)
    {
        sp->rsp_task_locked = 1;
        sp->mi->r4300->cp0.interrupt_unsafe_state |= INTR_UNSAFE_RSP;
        sp->mi->regs[MI_INTR_REG] |= MI_INTR_SP;
        if (sp->resume_delay != 0)
            sp_delay_time = sp->resume_delay;   /* the task waits for the CPU: the next SP_STATUS write runs it again, no sooner than this (set_rsp_resume_delay) */
        /* ZSortBOSS waits for a signal from the CPU here, so continue soon */
        {
            extern int pow2_gl_hle_wartet(int) __attribute__((weak));
            if (rs_gfx && pow2_gl_hle_wartet && pow2_gl_hle_wartet(1) && sp_delay_time > 1000) {
                sp_delay_time = 1000;
            }
        }
    }
    if (sp->mi->regs[MI_INTR_REG] & MI_INTR_SP)
    {
        cp0_update_count(sp->mi->r4300);
        add_interrupt_event(&sp->mi->r4300->cp0, SP_INT, sp_delay_time);
        sp->mi->regs[MI_INTR_REG] &= ~MI_INTR_SP;
    }

    sp->regs[SP_STATUS_REG] &=
        ~(SP_STATUS_TASKDONE | SP_STATUS_BROKE | SP_STATUS_HALT);
}

void rsp_interrupt_event(void* opaque)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;

    /* the thread has to be done before the game sees TASKDONE */
    {   extern int pow2_glf_sp_offen; extern int pow2_glf_einholen(int);
        /* the RSP finishes before the RDP, like on the console */
        extern int pow2_glf_frei(void) __attribute__((weak));
        if (pow2_glf_sp_offen) {
            pow2_glf_sp_offen = 0;
            if (!(pow2_glf_frei && pow2_glf_frei()))
                pow2_glf_einholen(0);
        }
    }

    /* The RSP plugin returned without HALT or BROKE because the microcode polls SP_STATUS. Continue
     * the task here instead of waiting for the CPU to write SP_STATUS (Pokemon Stadium 2, GB
     * Tower). */
    extern int pow2_gl_hle_wartet(int) __attribute__((weak));
    if (sp->rsp_task_locked && !(sp->regs[SP_STATUS_REG] & (SP_STATUS_HALT | SP_STATUS_BROKE))
        && pow2_gl_hle_wartet && pow2_gl_hle_wartet(1))
    {   /* ZSortBOSS waits for the CPU, don't continue (World Driver Championship would hang) */
    }
    else if (sp->rsp_task_locked && !(sp->regs[SP_STATUS_REG] & (SP_STATUS_HALT | SP_STATUS_BROKE)))
    {
        do_SP_Task(sp);
        return;
    }

    if (!sp->rsp_task_locked)
    {
        sp->regs[SP_STATUS_REG] |=
            SP_STATUS_TASKDONE | SP_STATUS_BROKE | SP_STATUS_HALT;
    }

    if ((sp->regs[SP_STATUS_REG] & SP_STATUS_INTR_BREAK) != 0)
    {
        raise_rcp_interrupt(sp->mi, MI_INTR_SP);
    }
}

void rsp_end_of_dma_event(void* opaque)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    fifo_pop(sp);
}
